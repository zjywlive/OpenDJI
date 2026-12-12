"""全部样本均在临时目录生成。"""

import contextlib
import hashlib
import io
import json
from pathlib import Path
import stat
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import backup_audit


def sha(data):
    return hashlib.sha256(data).hexdigest()


class BackupAuditTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name).resolve()
        self.archive = self.base / "backup.zip"
        self.target = self.base / "restored"
        self.package()

    def package(self, path="数据/a.txt", mode=stat.S_IFREG, content=b"abc",
                extra=None, bad_sums=False, **overrides):
        entry = dict(path=path, bytes=3, sha256=sha(b"abc"))
        manifest = dict(schema=1, file_count=1, total_bytes=3, files=[entry])
        manifest.update(overrides)
        raw = json.dumps(manifest).encode()
        sums = f"{sha(b'abc')}  {path}\r\n{sha(raw)}  inventory.json\r\n"
        with zipfile.ZipFile(self.archive, "w") as output:
            info = zipfile.ZipInfo("backup/" + path)
            info.external_attr = (mode | 0o755) << 16
            output.writestr(info, content)
            output.writestr("backup/inventory.json", raw)
            output.writestr("backup/SHA256SUMS.txt", "" if bad_sums else sums)
            if extra:
                output.writestr(extra, b"")

    def audit(self, verify=False, size=None, checksum=None):
        data = self.archive.read_bytes()
        args = ["verify" if verify else "restore", str(self.archive)]
        if not verify:
            args.append(str(self.target))
        args.extend(["--bytes", str(size or len(data)), "--sha256", checksum or sha(data)])
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return backup_audit.main(args)

    def test_verify_then_restore(self):
        original = self.archive.read_bytes()
        self.assertEqual(self.audit(verify=True), 0)
        self.assertFalse(self.target.exists())
        self.assertEqual(self.audit(), 0)
        saved = self.target / "数据/a.txt"
        self.assertEqual(saved.read_bytes(), b"abc")
        self.assertEqual(saved.stat().st_mode & 0o111, 0)
        self.assertEqual(self.archive.read_bytes(), original)
        self.assertTrue((self.target / "inventory.json").is_file())
        self.assertTrue((self.target / "SHA256SUMS.txt").is_file())

    def test_external_reference(self):
        self.assertEqual(self.audit(size=1), 1)
        self.assertEqual(self.audit(checksum="0" * 64), 1)
        self.assertFalse(self.target.exists())

    def test_manifest_and_members(self):
        for change in (dict(content=b"ABC"), dict(content=b"abc!"), dict(bad_sums=True),
                       dict(total_bytes=0), dict(file_count=2), dict(schema=2),
                       dict(extra="backup/extra"), dict(extra="backup/数据/A.txt"),
                       dict(extra="backup/数据"), dict(extra="second/file"),
                       dict(mode=stat.S_IFLNK), dict(mode=stat.S_IFIFO)):
            with self.subTest(change=change):
                self.package(**change)
                self.assertEqual(self.audit(), 1)
                self.assertFalse(self.target.exists())

    def test_unsafe_names(self):
        for path in ("../escape", "/tmp/file", "C:/file", "a//b", "a/./b", "a\\b"):
            with self.subTest(path=path):
                self.package(path=path)
                self.assertEqual(self.audit(), 1)
                self.assertFalse(self.target.exists())
                self.assertFalse((self.base / "escape").exists())

    def test_bad_crc_and_truncated_archive(self):
        data = self.archive.read_bytes()
        for damaged in (data.replace(b"abc", b"XYZ", 1), data[:-22]):
            self.archive.write_bytes(damaged)
            self.assertEqual(self.audit(), 1)
            self.assertFalse(self.target.exists())

    def test_existing_or_linked_target(self):
        self.target.mkdir()
        self.assertEqual(self.audit(), 1)
        marker = self.target / "marker"
        marker.write_bytes(b"keep")
        self.assertEqual(self.audit(), 1)
        self.assertEqual(marker.read_bytes(), b"keep")
        link = self.base / "link"
        link.symlink_to(self.target, target_is_directory=True)
        self.target = link
        self.assertEqual(self.audit(), 1)
        self.target = link / "child"
        self.assertEqual(self.audit(), 1)
        self.assertFalse(self.target.exists())

    def test_failed_readback_cleans_up(self):
        with patch.object(backup_audit.shutil, "copyfileobj", return_value=None):
            self.assertEqual(self.audit(), 1)
        self.assertFalse(self.target.exists())


if __name__ == "__main__":
    unittest.main()
