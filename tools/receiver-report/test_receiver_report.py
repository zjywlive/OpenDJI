import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import receiver_report as report


class ReportTests(unittest.TestCase):
    def test_window_boundaries_and_history(self):
        with TemporaryDirectory() as temp:
            folder = Path(temp)
            for ms, live in [(9900, 1), (10000, 0), (10500, 1), (11000, 0)]:
                (folder / f"{ms:08d}.status").write_text(
                    f"capture_ms={ms}\nvideo_live={live}\n", encoding="utf-8")
            out = folder / "slice.html"
            subprocess.run([sys.executable, "-B", report.__file__, "--input", str(folder),
                            "--start-ms", "10000", "--end-ms", "11000", "-o", str(out)], check=True)
            html = out.read_text(encoding="utf-8")
            for text in ("2 份快照", "掉线 / 同步恢复<b>0 / 0", "未观测到可判定的状态变化",
                         "10.000 s", "11.000 s", 'x="10.00"', 'x="500.00"', "空白"):
                self.assertIn(text, html)
            for ms in (9900, 11000):
                self.assertNotIn(f"{ms:08d}.status", html)

    def test_window_reads_capture_time_before_parsing_body(self):
        with TemporaryDirectory() as temp:
            folder = Path(temp)
            for index in range(100):
                (folder / f"{index:08d}.status").write_text(
                    f"capture_ms={index * 100}\nvideo_live=1\n", encoding="utf-8")
            with patch.object(report, "parse", wraps=report.parse) as parse:
                samples = report.read_samples(folder, "name", (5000, 5100))
                self.assertEqual(parse.call_count, 1)
            self.assertEqual(samples, [("00000050.status", {"capture_ms": 5000, "video_live": 1})])

    def test_window_legacy_layout_and_order(self):
        with TemporaryDirectory() as temp:
            folder = Path(temp)
            path = folder / "a.status"
            path.write_text("video_live=1\ncapture_ms=40", encoding="utf-8-sig")
            self.assertEqual(report.read_samples(path, "name", (10, 41))[0][1]["capture_ms"], 40)
            for ms in (40, 5):
                (folder / "b.status").write_text(f"capture_ms={ms}\nvideo_live=0")
                with self.assertRaisesRegex(ValueError, "严格递增"):
                    report.read_samples(folder, "name", (10, 41))

    def test_window_issue_only(self):
        samples = [("x.status", {"capture_ms": 500, "source_issue": 1})]
        html = report.render(samples, "测试", (100, 900))
        self.assertIn("区间首条记录异常", html)
        self.assertNotIn("状态源中断", html)
        self.assertIn("状态文件缺失", html)
        self.assertIn("采样区间 [100, 900)", html)
        self.assertIn('x="500.00"', html)
        self.assertIn("掉线 / 同步恢复<b>—", html)

    def test_window_cli_errors_leave_no_report(self):
        with TemporaryDirectory() as temp:
            path = Path(temp) / "analog.status"
            out = path.with_suffix(".html")
            path.write_text("video_live=1", encoding="utf-8")
            base = [sys.executable, "-B", report.__file__, "-o", str(out)]
            source = ["--input", str(path)]
            bounds = ["--start-ms", "10", "--end-ms", "20"]
            for args, reason in [(["--demo"] + bounds, "--input"),
                                 (["--matrix", str(path)] + bounds, "--input"),
                                 (source + bounds[:2], "--end-ms"),
                                 (source + bounds[2:], "--start-ms"),
                                 (source + bounds, "capture_ms"),
                                 (source + ["--start-ms", "-1", "--end-ms", "5"], "区间"),
                                 (source + ["--start-ms", "5", "--end-ms", "5"], "区间")]:
                with self.subTest(args=args):
                    result = subprocess.run(base + args, capture_output=True, text=True)
                    self.assertEqual(result.returncode, 2)
                    self.assertIn(reason, result.stderr)
                    self.assertFalse(out.exists())
            path.write_text("capture_ms=20\nsource_issue=1", encoding="utf-8")
            result = subprocess.run(base + source + bounds, capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("没有记录", result.stderr)
            self.assertFalse(out.exists())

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


class MatrixTests(unittest.TestCase):
    def test_measurements(self):
        base = dict(route="raw", antenna="auto", route_status="raw", ant_mode="auto",
                    match="yes", video_live="1", canvas_age_ms="249", canvas_hz="0")
        for edits, expected in [
                ({}, "画布新鲜"), ({"canvas_age_ms": "-1"}, "待首帧"),
                ({"canvas_age_ms": "250"}, "画布停更"),
                ({"video_live": "", "video_age_ms": "250"}, "失同步"),
                ({"match": "no"}, "错配"), ({"route_status": "host16"}, "错配"),
                ({"ant_mode": "mimo"}, "错配"), ({"ant_mode": "", "match": "no"}, "无法确认"),
                ({"match": ""}, "无法确认"), ({"canvas_age_ms": ""}, "无法确认"),
                ({"video_live": "", "field_hz": "50"}, "无法确认"),
                ({"video_age_ms": "250"}, "无效"), ({"canvas_hz": "4.3"}, "无效"),
                ({"quality1": "101"}, "无效"), ({"canvas_age_ms": "1\nvideo_live=1"}, "无效")]:
            with self.subTest(edits=edits):
                category, reason, data = report.matrix_measurement(dict(base, **edits))
                self.assertIn(expected, category + reason)
                self.assertEqual(bool(data), category == "有效")

    def test_matrix_cli(self):
        with TemporaryDirectory() as temp:
            path = Path(temp) / "<matrix>.csv"
            out = path.with_suffix(".html")
            path.write_text(
                "route,antenna,route_status,ant_mode,ant_mask,ant_word,signal_db,frames,hsync,cvbs,"
                "ant_scan,match,latency,video_live,field_hz,canvas_hz,max_gap_ms,rx_lane,quality0,"
                "quality1,ant_switches,video_age_ms,canvas_age_ms\n"
                "raw,mrc,raw,mrc,,,,,,,,yes,normal,1,50,48,26,2,89,78,3,8,270\n"
                "raw,mrc,raw,mrc,,,,,,,,yes,low,0,20,18,400,2,0,0,0,300,400\n"
                "host16,<script>,raw,mrc,,,,,,,,yes,low,1,111,999,26,2,89,78,3,8,3\n",
                encoding="utf-8-sig")
            command = [sys.executable, "-B", report.__file__, "--matrix", str(path), "-o", str(out)]
            subprocess.run(command, check=True)
            html = out.read_text(encoding="utf-8")
            for text in ("有效<b>2", "同步<b>1", "停更<b>1", "错配<b>1", "&lt;matrix&gt;",
                         "&lt;script&gt;", "<td>48</td><td>50</td>", "有同步 · 画布停更"):
                self.assertIn(text, html)
            for text in ("<script>", "999", "111", "掉线", "恢复", "计数回退"):
                self.assertNotIn(text, html)
            self.assertLess(html.index("host16"), html.index("<td>raw</td><td>mrc</td><td>2"))
            self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)

    def test_legacy_and_structure(self):
        with TemporaryDirectory() as temp:
            path = Path(temp) / "matrix.csv"
            path.write_text("route,antenna,route_status,ant_mode,match,frames,signal_db\n"
                            "raw,mrc,raw,mrc,yes,9876,4567\n", encoding="utf-8")
            html = report.render_matrix(path)
            self.assertIn("无法确认<b>1", html)
            self.assertIn("停更<b>—</b>", html)
            self.assertIn("同步<b>—</b>", html)
            self.assertNotIn("9876", html)
            self.assertNotIn("4567", html)
            for text in ("", "route,antenna\n", "route,antenna,route\na,b,c",
                         "route,antenna\na", "route,antenna\na,b,c", "route,match\na,yes"):
                with self.subTest(text=text), self.assertRaises(ValueError):
                    path.write_text(text, encoding="utf-8")
                    report.render_matrix(path)


if __name__ == "__main__":
    unittest.main()
