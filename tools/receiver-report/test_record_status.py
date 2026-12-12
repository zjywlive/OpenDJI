"""Receiver recording tests using a synthetic clock and temporary local files."""
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

import receiver_report as report
import record_status as recorder


class RecordingTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.source = self.base / "analog.status"
        self.dest = self.base / "session"
        self.now = 0
        self.wall = 1700000000000000000

    def publish(self, fields):
        temp = self.base / "update"
        temp.write_text(fields, encoding="utf-8")
        stamp = self.wall + self.now
        os.utime(temp, ns=(stamp, stamp))
        temp.replace(self.source)

    def session(self, changes, seconds=1, interval=100):
        def sleep(delay):
            self.now += round(delay * 1e9)
            ms = self.now // 1000000
            if ms in changes:
                if changes[ms] is None:
                    self.source.unlink()
                else:
                    self.publish(changes[ms])
        recorder.record(self.source, self.dest, seconds, interval,
                        clock=lambda: self.now, wall=lambda: self.wall + self.now, sleep=sleep)
        return report.read_samples(self.dest, "name")

    def test_duplicate_gap_recovery_and_restart(self):
        live = "video_age_ms=6\ncanvas_age_ms=7\nsynced_fields=20\nextra=ignored\n"
        self.publish(live)
        samples = self.session({100: live, 200: None, 500: live, 600: "broken",
                                700: "video_age_ms=300\ncanvas_age_ms=301\nsynced_fields=21",
                                800: "video_age_ms=0\ncanvas_age_ms=1\nsynced_fields=1"})
        self.assertEqual([v["capture_ms"] for _, v in samples], [0, 200, 500, 600, 700, 800])
        self.assertEqual([kind for _, kind, _ in report.events(samples)],
                         ["状态源中断", "状态源恢复", "状态源中断", "状态源恢复", "计数回退"])
        self.assertNotIn("ignored", "".join(p.read_text() for p in self.dest.glob("*.status")))
        self.assertEqual(self.now, 1000000000)
        html = report.render(samples, "记录")
        for literal in ("采样时间线", "4 份快照", "状态文件缺失", "读数无效", "0.800 s"):
            self.assertIn(literal, html)
        self.assertNotIn("重新观测到同步场", html)
        self.assertEqual(html.count("0.200 s<br><small>00000200.status</small>"), 2)

    def test_partial_sync_history(self):
        # Same observations as test_history in test_analog_menu.c.
        self.publish("video_live=0")
        samples = self.session({100: "video_live=1\ncanvas_age_ms=12",
                                200: "video_age_ms=249\ncanvas_age_ms=250",
                                300: "video_live=1\ncanvas_age_ms=10",
                                400: "video_live=0",
                                500: "video_age_ms=0\ncanvas_age_ms=1",
                                600: "video_live=1",
                                700: "video_age_ms=1\ncanvas_age_ms=251"})
        self.assertEqual([kind for _, kind, _ in report.events(samples)],
                         ["画布停更", "画布恢复", "掉线", "同步恢复"])

    def test_unchanged_file_goes_stale(self):
        data = "video_age_ms=15\ncanvas_age_ms=10"
        self.publish(data)
        samples = self.session({2500: data}, seconds=3)
        self.assertEqual([v["capture_ms"] for _, v in samples], [0, 2100, 2500])
        self.assertEqual([kind for _, kind, _ in report.events(samples)], ["状态源中断", "状态源恢复"])
        self.assertIn("状态文件停更", report.render(samples, "记录"))

    def test_missing_for_entire_recording(self):
        samples = self.session({})
        self.assertEqual(len(samples), 1)
        self.assertIn("0 份快照", report.render(samples, "记录"))
        self.assertNotIn("有同步但画布停更<b>0", report.render(samples, "记录"))
        self.assertNotIn("掉线 / 同步恢复<b>0 / 0", report.render(samples, "记录"))

    def test_first_lock_after_source_restart(self):
        live = "video_age_ms=15\ncanvas_age_ms=10"
        self.publish(live)
        samples = self.session({100: None, 200: "video_age_ms=-1\ncanvas_age_ms=-1", 300: live})
        self.assertEqual([kind for _, kind, _ in report.events(samples)], ["状态源中断", "状态源恢复"])

    def test_future_and_frozen_wall_clock(self):
        self.publish("video_live=1")
        with self.assertRaises(ValueError):
            recorder.observe(self.source, self.wall - 3600 * 10**9)
        def sleep(delay):
            self.now += round(delay * 1e9)
        recorder.record(self.source, self.dest, 3, 100, clock=lambda: self.now,
                        wall=lambda: self.wall, sleep=sleep)
        samples = report.read_samples(self.dest, "name")
        self.assertEqual([v["capture_ms"] for _, v in samples], [0, 2100])
        self.assertEqual(samples[-1][1]["source_issue"], 3)

    def test_no_overwrite_or_unbounded_run(self):
        saved = self.base / "existing"
        saved.mkdir()
        with self.assertRaises(ValueError):
            recorder.record(self.base / "existing" / ".." / "session", self.dest, 1, 100)
        for seconds, ms in ((0, 100), (1, 0), (10, -1), (100000, 50)):
            with self.assertRaises(ValueError):
                recorder.record(self.source, self.dest, seconds, ms)
            self.assertFalse(self.dest.exists())
        with self.assertRaises(FileExistsError):
            recorder.record(self.source, saved, 1, 100)
        self.assertEqual(list(saved.iterdir()), [])

    def test_non_regular_and_bad_inputs(self):
        path = self.base / "other"
        path.write_text("video_live=1")
        self.source.symlink_to(path)
        with self.assertRaises(ValueError):
            recorder.observe(self.source, self.wall)
        self.source.unlink()
        os.mkfifo(self.source)
        with self.assertRaises(ValueError):
            recorder.observe(self.source, self.wall)
        self.source.unlink()
        for data in ("video_live=1\n" + " " * 65536, "capture_ms=7", "source_issue=1",
                     "video_live=1\nsource_issue=2", "capture_ms=-1\nvideo_live=1"):
            self.publish(data)
            with self.assertRaises(ValueError):
                recorder.observe(self.source, self.wall)

    def test_cli_requires_duration_and_new_destination(self):
        self.source.write_text("video_age_ms=0\ncanvas_age_ms=0")
        args = [sys.executable, "-B", recorder.__file__, str(self.source), str(self.dest)]
        self.assertEqual(subprocess.run(args, capture_output=True).returncode, 2)
        subprocess.run(args + ["--seconds", "1", "--interval-ms", "250"],
                       check=True, capture_output=True, timeout=5)
        self.assertEqual(len(list(self.dest.glob("*.status"))), 1)
        self.assertTrue((self.dest / "report.html").is_file())
        self.assertNotEqual(subprocess.run(args + ["--seconds", "1"], capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
