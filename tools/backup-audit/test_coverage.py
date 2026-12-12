"""历史包来源归属测试，使用合成清单，不需要联网或真实仓库。"""

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import backup_audit


def sha(data):
    return hashlib.sha256(data).hexdigest()


class CoverageTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.archive = Path(temp.name) / "sample.zip"
        self.scope = Path(temp.name) / "scope.json"
        self.github = dict(id="one_App", repo="one/App", url="https://github.com/one/App.git")
        self.other = dict(id="two_App", repo="two/App", url="https://github.com/two/App.git")
        self.mirror = dict(id="codeberg_one_App", repo="one/App", url="https://codeberg.org/one/App.git")
        self.registry = dict(schema=1, status="scope_only", repositories=[self.github, self.other],
                             alternate_sources=[self.mirror])
        self.record = dict(self.github, bundle="outputs/root/bundles/one_App.bundle",
                           bundle_bytes=3, bundle_sha256=sha(b"git"))
        self.codeberg = dict(source=self.mirror["url"],
                             bundle=dict(path=r"bundles\one_App.bundle", size=2, sha256=sha(b"cb")))
        self.files = {"bundles/one_App.bundle": b"git", "codeberg/bundles/one_App.bundle": b"cb"}

    def run_check(self, records=None, status=0, checksum=None):
        self.scope.write_text(json.dumps(self.registry), encoding="utf-8")
        files = self.files.copy()
        if records is not None:
            files["git-capture-summary.json"] = json.dumps(dict(repositories=records)).encode()
        files["codeberg/codeberg-summary.json"] = json.dumps(self.codeberg).encode()
        entries = [dict(path=p, bytes=len(b), sha256=sha(b)) for p, b in files.items()]
        files["inventory.json"] = json.dumps(dict(schema=1, file_count=len(entries), files=entries,
                                                  total_bytes=sum(map(len, files.values())))).encode()
        files["SHA256SUMS.txt"] = "".join(f"{sha(b)}  {p}\n" for p, b in files.items()).encode()
        with zipfile.ZipFile(self.archive, "w") as output:
            for path, data in files.items():
                output.writestr("root/" + path, data)
        original = self.archive.read_bytes()
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = backup_audit.main(["coverage", str(self.archive), "--bytes", str(len(original)),
                                      "--sha256", checksum or sha(original), "--scope", str(self.scope)])
        self.assertEqual(code, status, stderr.getvalue())
        self.assertEqual(original, self.archive.read_bytes())
        if status:
            self.assertEqual(stdout.getvalue(), "")
            self.assertIn("FAIL", stderr.getvalue())
            return
        self.assertNotIn(str(self.archive.parent), stdout.getvalue())
        return json.loads(stdout.getvalue())

    def test_exact_paths_and_independent_hosts(self):
        self.files.update({"bundles/two_App.bundle.bak": b"git", "two_App/README": b"git",
                           "extra/bundles/two_App.bundle": b"git", "bundles/two_App2.bundle": b"git"})
        report = self.run_check([self.record])
        self.assertEqual(report["counts"], dict(present=2, absent=1, unknown=0))
        self.assertEqual([r["sha256"] for r in report["sources"]], [sha(b"git"), None, sha(b"cb")])
        del self.files["codeberg/bundles/one_App.bundle"]
        self.assertEqual(self.run_check([self.record])["sources"][2]["status"], "absent")

    def test_ambiguous_or_inconsistent_github_record(self):
        for records in (None, [], [self.record, self.record], [self.record, {"repo": "one/App"}],
                        [dict(self.record, url=self.other["url"])],
                        [dict(self.record, repo=self.other["repo"])], [dict(self.record, id="two_App")],
                        [dict(self.record, bundle="outputs/other/bundles/one_App.bundle")],
                        [dict(self.record, bundle_bytes=4)], [dict(self.record, bundle_sha256=sha(b"cb"))]):
            with self.subTest(records=records):
                report = self.run_check(records)
                self.assertEqual(report["counts"], dict(present=1, absent=1, unknown=1))
                self.assertIsNone(report["sources"][0]["sha256"])

    def test_codeberg_source_and_path_are_required(self):
        self.codeberg["source"] = self.github["url"]
        self.assertEqual(self.run_check([self.record])["sources"][2]["status"], "unknown")
        self.codeberg["source"] = self.mirror["url"]
        self.codeberg["bundle"]["path"] = r"other\one_App.bundle"
        self.assertEqual(self.run_check([self.record])["sources"][2]["status"], "unknown")

    def test_invalid_registry_and_archive_produce_no_report(self):
        self.run_check([self.record], checksum="0" * 64, status=1)
        self.registry["repositories"].append(self.github)
        self.run_check([self.record], status=1)
        self.registry["repositories"] = [dict(self.github, url=self.mirror["url"])]
        self.run_check([self.record], status=1)
        self.registry["repositories"] = [dict(self.github, repo="../App")]
        self.run_check([self.record], status=1)

    def test_registry_size_limit_and_symlink(self):
        with patch.object(backup_audit, "MAX_METADATA", 32):
            self.run_check([self.record], status=1)
        original = self.scope.with_name("original.json")
        self.scope.rename(original)
        self.scope.symlink_to(original.name)
        self.run_check([self.record], status=1)

    @unittest.skipUnless(hasattr(os, "mkfifo"), "POSIX only")
    def test_registry_fifo_is_rejected_before_reading(self):
        os.mkfifo(self.scope)
        result = subprocess.run([sys.executable, "-B", backup_audit.__file__, "coverage",
                                 self.archive, "--bytes", "1", "--sha256", "0" * 64,
                                 "--scope", self.scope], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, b"")
        self.assertIn("范围登记表", result.stderr.decode())
