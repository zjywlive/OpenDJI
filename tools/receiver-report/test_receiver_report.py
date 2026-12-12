import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

import receiver_report as report


class ReportTests(unittest.TestCase):
    def test_states(self):
        for age, sticky, expected in [(249, 1, 0), (250, 1, 1), (-1, 0, 2), (550, 0, 2)]:
            with self.subTest(age=age):
                d = report.parse(f"video_age_ms={age}\nvideo_sticky={sticky}")
                self.assertEqual(report.state(d), expected)
        self.assertEqual(report.state(report.parse("quality0=1")), 3)
        self.assertEqual(report.state(report.parse("video_live=0")), 3)

    def test_canvas_age(self):
        for age, expected in [(-1, 5), (0, 6), (249, 6), (250, 4), (2147483647, 4)]:
            with self.subTest(age=age):
                data = report.parse(f"video_live=1\ncanvas_age_ms={age}")
                self.assertEqual(report.state(data), expected)
        self.assertEqual(report.state(report.parse("video_age_ms=250\ncanvas_age_ms=300")), 1)
        self.assertEqual(report.state(report.parse("canvas_age_ms=300")), 3)
        self.assertEqual(report.state(report.parse("video_age_ms=250")), 7)

    def test_legacy(self):
        samples = [(str(i), report.parse(f"video_live={v}\ncanvas_hz=0"))
                   for i, v in enumerate([0, 1, 0, 0, 1])]
        self.assertEqual([kind for _, kind, _ in report.events(samples)], ["掉线", "同步恢复"])
        html = report.render(samples, "旧快照")
        self.assertIn("有同步但画布停更<b>—</b>", html)
        self.assertIn("缺画布龄 5 份", html)

    def test_reset(self):
        for key in ("uptime_s", "video_published", "synced_fields", "ant_switches"):
            with self.subTest(key=key):
                samples = [("a", {key: 20, "video_live": 1, "canvas_age_ms": 10}),
                           ("b", {"video_live": 1, "canvas_age_ms": 50}),
                           ("c", {key: 0, "video_live": 0, "canvas_age_ms": -1}),
                           ("d", {key: 1, "video_live": 1, "canvas_age_ms": 10})]
                self.assertEqual([kind for _, kind, _ in report.events(samples)], ["计数回退"])

    def test_event_evidence(self):
        samples = [("a", {"uptime_s": 1, "canvas_age_ms": 12, "video_live": 1}),
                   ("<b>&", {"uptime_s": 3601, "canvas_age_ms": 250, "video_live": 1}),
                   ("c", {"uptime_s": 3602, "canvas_age_ms": 1250, "video_live": 1})]
        html = report.render(samples, "<demo>")
        self.assertEqual(html.count("&lt;b&gt;&amp;"), 2)
        self.assertIn("&lt;demo&gt;", html)
        self.assertIn("画布已 250 毫秒未更新", html)
        self.assertNotIn("3600000", html)
        self.assertIn("有同步但画布停更<b>2</b>", html)
        self.assertEqual(len(list(report.events(samples))), 1)
        self.assertFalse(list(report.events(samples[1:])))

    def test_reject_invalid(self):
        for text in ("", "frames=17", "uptime_s=35", "canvas_hz=-1", "rx_lane=3",
                     "quality0=101", "field_hz=2.3", "video_live=3", "video_age_ms=-2",
                     "video_live=1\nvideo_age_ms=250", "quality1=1\nquality1=2",
                     "canvas_age_ms=-2", "canvas_age_ms=2147483648",
                     "canvas_age_ms=-1\nvideo_sticky=1", "canvas_age_ms=0\nvideo_sticky=0",
                     "canvas_hz=1\nbroken", "video_published=4294967296"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                report.parse(text)

    def test_html(self):
        d = report.parse("ant_scan=\nroute=<b>\nvideo_live=1\nrx_lane=2\nquality0=-1\nquality1=0")
        html = report.render([("<script>&.status", d)], "本地快照")
        self.assertIn("&lt;script&gt;&amp;.status", html)
        self.assertNotIn("<script>", html)
        self.assertIn("<td>合并</td>", html)
        self.assertEqual(html.count("<meter"), 1)
        self.assertIn('value="0"', html)
        self.assertNotIn("合成示例", html)

    def test_demo(self):
        samples = report.demo()
        self.assertEqual([report.state(d) for _, d in samples], [2, 6, 6, 4, 1, 1, 6, 6])
        self.assertEqual([kind for _, kind, _ in report.events(samples)],
                         ["画布停更", "掉线", "同步恢复", "画布恢复"])
        html = report.render(samples, "合成示例")
        self.assertIn("画布更新中位数<b>14.5</b>", html)
        self.assertIn("天线切换<b>2</b>", html)
        self.assertIn("最长画布间隔<b>2690</b>", html)

    def test_files(self):
        with TemporaryDirectory() as temp:
            folder = Path(temp)
            with self.assertRaises(ValueError):
                report.read_samples(folder, "name")
            for name, mtime in [("c.status", 1), ("a.status", 2), ("b.status", 1), ("old.txt", 0)]:
                path = folder / name
                path.write_text("canvas_hz=10\n", encoding="utf-8-sig")
                os.utime(path, (mtime, mtime))
            self.assertEqual(report.read_samples(path, "name"), [("old.txt", {"canvas_hz": 10})])
            for order, expected in [("name", "abc"), ("mtime", "bca")]:
                self.assertEqual([n for n, d in report.read_samples(folder, order)],
                                 [f"{letter}.status" for letter in expected])

    def test_cli(self):
        with TemporaryDirectory() as temp:
            path = Path(temp) / "analog.status"
            path.write_text("video_live=1\ncanvas_hz=20", encoding="utf-8")
            out = path.with_suffix(".html")
            command = [sys.executable, "-B", report.__file__, "--input", str(path), "-o", str(out)]
            subprocess.run(command, check=True)
            self.assertIn("本地快照 · 单文件", out.read_text(encoding="utf-8"))
            out.write_text("原有文件", encoding="utf-8")
            self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
            self.assertEqual(out.read_text(encoding="utf-8"), "原有文件")


if __name__ == "__main__":
    unittest.main()
