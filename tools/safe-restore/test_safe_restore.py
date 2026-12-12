"""Offline backup tests. All inputs are temporary files or in-memory pipes."""
import contextlib
import hashlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

import safe_restore as sr


class BackupTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.device = Path(tmp.name) / "source"
        self.device.mkdir()
        self.out = Path(tmp.name) / "backup"
        self.out.mkdir()
        self.src = self.device / "vendor.img"
        self.img = self.out / "vendor.img"
        self.manifest = self.out / "manifest.json"
        self.args = SimpleNamespace(map=self.device, adb=None, full=False, with_data=False,
                                    partitions=["vendor"], out=self.out, backup=self.out, live=True)
        self.src.write_bytes(b"data")
        self.img.write_bytes(b"old!")
        self.manifest.write_text(json.dumps({"partitions": {"vendor": {
            "size": 4, "sha256": hashlib.sha256(b"old!").hexdigest()}}}))
        self.before = self.manifest.read_bytes()
        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
        stack.enter_context(patch.object(sr.subprocess, "run", side_effect=AssertionError("not offline")))
        self.popen = stack.enter_context(patch.object(sr.subprocess, "Popen",
                                                    side_effect=AssertionError("not offline")))

    def assert_preserved(self):
        self.assertEqual(self.img.read_bytes(), b"old!")
        self.assertEqual(self.manifest.read_bytes(), self.before)
        self.assertEqual(set(self.out.iterdir()), {self.img, self.manifest})

    def test_full_output_with_failed_process_is_not_success(self):
        proc = Mock(stdout=io.BytesIO(b"data"))
        proc.wait.return_value = 1
        self.popen.side_effect = None
        self.popen.return_value = proc
        with self.assertRaises(RuntimeError):
            list(sr.Map(["fake"], None).read_stream("vendor"))
        self.assertTrue(proc.stdout.closed)
        proc.wait.assert_called_once()
        command = self.popen.call_args.args[0][-1]
        self.assertIn("bs=4096", command)
        self.assertIn("2>/dev/null", command)

    def test_matching_bad_reads_are_rejected(self):
        for data in (b"", b"da", b"data+diagnostics"):
            with self.subTest(data=data), patch.object(sr.Map, "read_stream", return_value=[data]):
                self.assertEqual(sr.cmd_backup(self.args), 1)
                self.assert_preserved()

    def test_bad_second_read_preserves_backup(self):
        for second in ([b"oops"], [b"da"], RuntimeError("read failed")):
            with self.subTest(second=second), patch.object(sr.Map, "read_stream",
                                                         side_effect=[[b"data"], second]):
                self.assertEqual(sr.cmd_backup(self.args), 1)
                self.assert_preserved()

    def test_empty_partition_and_empty_manifest_fail(self):
        self.src.write_bytes(b"")
        self.assertEqual(sr.cmd_backup(self.args), 1)
        self.assert_preserved()
        self.manifest.write_text('{"partitions": {}}')
        self.assertEqual(sr.cmd_verify(self.args), 1)

    def test_corrupt_staged_image_preserves_backup(self):
        with patch.object(sr, "hash_image", return_value=("bad", 4)):
            self.assertEqual(sr.cmd_backup(self.args), 1)
        self.assert_preserved()

    def test_live_verify_checks_actual_size(self):
        self.src.write_bytes(b"old!extra")
        with patch.object(sr.Map, "read_stream", return_value=[b"old!"]):
            self.assertEqual(sr.cmd_verify(self.args), 1)

    def test_requested_missing_partition_fails(self):
        self.src.unlink()
        self.assertEqual(sr.cmd_backup(self.args), 1)
        self.assert_preserved()

    def test_live_verify_read_error_fails(self):
        with patch.object(sr.Map, "read_stream", side_effect=RuntimeError("lost connection")):
            self.assertEqual(sr.cmd_verify(self.args), 1)

    def test_stream_multiple_chunks_and_verify(self):
        data = b"a" * (2 << 20) + b"end"
        self.src.write_bytes(data)
        with patch.object(Path, "read_bytes", side_effect=AssertionError("whole-file read")):
            self.assertEqual(sr.cmd_backup(self.args), 0)
            self.assertEqual(sr.cmd_verify(self.args), 0)
        self.assertEqual(self.img.read_bytes(), data)
        self.assertEqual(sr.load_manifest(self.out)["partitions"]["vendor"],
                         {"sha256": hashlib.sha256(data).hexdigest(), "size": len(data)})


if __name__ == "__main__":
    unittest.main()
