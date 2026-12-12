"""全部样本均在临时目录生成。"""

import contextlib
import hashlib
import io
import json
import os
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

    def test_diff_ignores_package_root_and_manifest_formatting(self):
        old = self.archive.read_bytes()
        second = self.base / "second.zip"
        with zipfile.ZipFile(self.archive) as source, zipfile.ZipFile(second, "w") as target:
            for name in source.namelist():
                content = source.read(name)
                if name.endswith("/SHA256SUMS.txt"):
                    content = content.replace(b"\r\n", b"\n")
                target.writestr(name.replace("backup/", "second/"), content)
        new = second.read_bytes()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(backup_audit.main([
                "diff", str(self.archive), str(second), "--old-bytes", str(len(old)),
                "--old-sha256", sha(old), "--new-bytes", str(len(new)), "--new-sha256", sha(new)]), 0)
        result = json.loads(out.getvalue())
        self.assertEqual(result["counts"], dict(added=0, removed=0, modified=0, unchanged=1))
        self.assertEqual(result["groups"], [
            dict(directory="数据", presence="both", counts=result["counts"])])
        self.assertEqual(result["changes"], [])

    def test_diff_rejects_either_invalid_input_without_output(self):
        valid = self.base / "valid.zip"
        data = self.archive.read_bytes()
        valid.write_bytes(data)
        self.package(content=b"ABC")
        damaged = self.archive.read_bytes()
        for side in ("old", "new"):
            for problem in ("bytes", "sha256", "internal", "truncated"):
                with self.subTest(side=side, problem=problem):
                    bad = {"internal": damaged, "truncated": data[:-22]}.get(problem, data)
                    self.archive.write_bytes(bad)
                    args = ["diff"]
                    for role in ("old", "new"):
                        archive = self.archive if role == side else valid
                        content = archive.read_bytes()
                        size = 1 if role == side and problem == "bytes" else len(content)
                        checksum = "0" * 64 if role == side and problem == "sha256" else sha(content)
                        args.extend([str(archive), f"--{role}-bytes", str(size),
                                     f"--{role}-sha256", checksum])
                    out, err = io.StringIO(), io.StringIO()
                    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                        self.assertEqual(backup_audit.main(args), 1)
                    self.assertEqual(out.getvalue(), "")
                    self.assertTrue(err.getvalue().startswith("FAIL "))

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


class PackTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name).resolve()
        self.source = self.base / "reports"
        self.source.mkdir()
        self.report = self.source / "report.md"
        self.report.write_bytes(b"hello")
        self.archive = self.base / "snapshot.zip"

    def run_cli(self, *args, status=0):
        output = io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            result = backup_audit.main(list(map(str, args)))
        self.assertEqual(result, status, output.getvalue())
        return output.getvalue().strip()

    def test_round_trip(self):
        folder = self.source / "数据"
        folder.mkdir()
        for ext in ("json", "html", "csv", "png", "txt"):
            (folder / ("a." + ext)).write_bytes(ext.encode())
        result = self.run_cli("pack", self.source, self.archive)
        data = self.archive.read_bytes()
        self.assertEqual(result, f"PASS bytes={len(data)} sha256={sha(data)} files=6")
        options = ["--bytes", len(data), "--sha256", sha(data)]
        self.run_cli("verify", self.archive, *options)
        restored = self.base / "restored"
        self.run_cli("restore", self.archive, restored, *options)
        for path in self.source.rglob("*"):
            if path.is_file():
                self.assertEqual((restored / path.relative_to(self.source)).read_bytes(),
                                 path.read_bytes())

    def test_diff_reports_verified_relative_paths(self):
        stable = self.source / "不变.txt"
        stable.write_bytes(b"same")
        removed = self.source / "old.md"
        removed.write_bytes(b"move")
        self.run_cli("pack", self.source, self.archive)
        old = self.archive.read_bytes()
        removed.rename(self.source / "new.md")
        self.report.write_bytes(b"HELLO")
        second = self.base / "second.zip"
        self.run_cli("pack", self.source, second)
        new = second.read_bytes()
        with patch.object(backup_audit, "restore") as restore:
            result = json.loads(self.run_cli(
                "diff", self.archive, second, "--old-bytes", len(old),
                "--old-sha256", sha(old).upper(), "--new-bytes", len(new), "--new-sha256", sha(new)))
            restore.assert_not_called()
        self.assertEqual(result["status"], "PASS")
        self.assertEqual(result["old"], dict(name=self.archive.name, bytes=len(old), sha256=sha(old)))
        self.assertEqual(result["new"], dict(name=second.name, bytes=len(new), sha256=sha(new)))
        self.assertEqual(result["counts"], dict(added=1, removed=1, modified=1, unchanged=1))
        self.assertEqual(result["groups"], [
            dict(directory=".", presence="both", counts=result["counts"])])
        self.assertEqual(result["changes"], [
            dict(path="new.md", change="added", old_sha256=None, new_sha256=sha(b"move")),
            dict(path="old.md", change="removed", old_sha256=sha(b"move"), new_sha256=None),
            dict(path="report.md", change="modified", old_sha256=sha(b"hello"), new_sha256=sha(b"HELLO")),
        ])
        self.assertEqual(self.archive.read_bytes(), old)
        self.assertEqual(second.read_bytes(), new)

    def test_diff_groups_by_first_directory_and_reconciles_counts(self):
        def snapshot(name, files):
            source = self.base / name
            for path, content in files.items():
                target = source / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(content)
            archive = self.base / (name + ".zip")
            self.run_cli("pack", source, archive)
            data = archive.read_bytes()
            return [archive, f"--{name}-bytes", len(data), f"--{name}-sha256", sha(data)]

        old = snapshot("old", {"root.md": b"a", "A/sub/x.md": b"1", "A/y.md": b"2",
                               "B/a.txt": b"x", "旧/a.txt": b"1", "旧/sub/b.txt": b"2"})
        new = snapshot("new", {"A/sub/x.md": b"3", "A/y.md": b"2", "B/b.txt": b"x",
                               "新/sub/c.txt": b"3"})
        result = json.loads(self.run_cli("diff", *old, *new))
        self.assertEqual(result["groups"], [
            dict(directory=".", presence="old_only",
                 counts=dict(added=0, removed=1, modified=0, unchanged=0)),
            dict(directory="A", presence="both",
                 counts=dict(added=0, removed=0, modified=1, unchanged=1)),
            dict(directory="B", presence="both",
                 counts=dict(added=1, removed=1, modified=0, unchanged=0)),
            dict(directory="新", presence="new_only",
                 counts=dict(added=1, removed=0, modified=0, unchanged=0)),
            dict(directory="旧", presence="old_only",
                 counts=dict(added=0, removed=2, modified=0, unchanged=0)),
        ])
        for kind, total in result["counts"].items():
            self.assertEqual(sum(group["counts"][kind] for group in result["groups"]), total)

    def test_rejects_unsafe_sources(self):
        for name in (".env", ".git", "credentials.json", "private.txt", "cookies.csv",
                     "token.txt", "id_rsa.txt", "inventory.json", "SHA256SUMS.txt", "app.exe"):
            with self.subTest(name=name):
                path = self.source / name
                if name == ".git":
                    path.mkdir()
                else:
                    path.write_bytes(b"test")
                self.run_cli("pack", self.source, self.archive, status=1)
                self.assertFalse(self.archive.exists())
                if path.is_dir():
                    path.rmdir()
                else:
                    path.unlink()
        self.report.unlink()
        self.run_cli("pack", self.source, self.archive, status=1)
        self.assertFalse(self.archive.exists())

    def test_sensitive_data_across_blocks(self):
        self.report.write_bytes(b"a" * (1024 * 1024 - 3) + b'"password": "sample"')
        self.run_cli("pack", self.source, self.archive, status=1)
        self.assertFalse(self.archive.exists())

    def test_links_and_special_files(self):
        link = self.base / "alias"
        link.symlink_to(self.source, target_is_directory=True)
        self.run_cli("pack", link, self.archive, status=1)
        (self.source / "sub").mkdir()
        (self.source / "sub/a.md").write_bytes(b"test")
        self.run_cli("pack", link / "sub", self.archive, status=1)
        outside = self.base / "outside.txt"
        outside.write_bytes(b"test")
        item = self.source / "file.txt"
        for make_item in (lambda: item.symlink_to(outside), lambda: item.symlink_to(self.base),
                          lambda: os.link(outside, item), lambda: os.mkfifo(item)):
            make_item()
            self.run_cli("pack", self.source, self.archive, status=1)
            self.assertFalse(self.archive.exists())
            item.unlink()

    def test_output_constraints(self):
        link = self.base / "alias"
        link.symlink_to(self.base, target_is_directory=True)
        for target in (self.source / "new.zip", link / "new.zip"):
            self.run_cli("pack", self.source, target, status=1)
            self.assertFalse(target.exists())
        self.archive.write_bytes(b"keep")
        self.run_cli("pack", self.source, self.archive, status=1)
        self.assertEqual(self.archive.read_bytes(), b"keep")

    def test_output_created_during_pack(self):
        check = backup_audit.check

        def create_other_archive(archive):
            self.archive.write_bytes(b"other")
            return check(archive)

        with patch.object(backup_audit, "check", side_effect=create_other_archive):
            self.run_cli("pack", self.source, self.archive, status=1)
        self.assertEqual(self.archive.read_bytes(), b"other")

    def test_readback_required_before_publication(self):
        with patch.object(backup_audit, "check", side_effect=ValueError("bad ZIP")) as check:
            self.run_cli("pack", self.source, self.archive, status=1)
            check.assert_called_once()
        self.assertEqual(list(self.base.iterdir()), [self.source])


if __name__ == "__main__":
    unittest.main()
