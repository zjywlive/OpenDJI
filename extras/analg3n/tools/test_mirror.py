"""Local OSDR, MJPEG and MP4 checks. No hardware required."""
import argparse
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time
import unittest
import threading
from unittest import mock
from urllib.request import urlopen

from PIL import Image

import g3_mirror as mirror


class MirrorTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.path = self.root / "canvas.shm"
        self.mp4 = self.root / "output.mp4"
        args = argparse.Namespace(debug=False, half=False, fps=30, quality=85,
                                  burn_debug=False, audio=None, web_port=0, canvas=self.path)
        self.ctrl = mirror.MirrorController(args, shutil.which("ffmpeg"), None, None)
        self.addCleanup(self.ctrl.shutdown)

    def write_frame(self, seq):
        header = struct.pack("<16I", 0x5244534F, 640, 360, seq, 1, 0, 0, 0, 0, 1, *([0]*6))
        self.path.write_bytes(header + b"\x00\x00\xff\xff" * (640 * 360))

    def test_canvas_protocol(self):
        self.write_frame(3)
        self.assertIsNone(mirror.read_canvas(self.path))
        self.write_frame(4)
        self.assertEqual(mirror.read_canvas(self.path)[0], 4)
        self.path.write_bytes(self.path.read_bytes()[:-1])
        self.assertIsNone(mirror.read_canvas(self.path))

    def test_preview_timeout(self):
        self.ctrl.on_frame(b"frame", 640, 360)
        rev, jpg = self.ctrl.wait_next_preview(0)
        self.assertEqual(jpg, b"frame")
        self.assertEqual(self.ctrl.wait_next_preview(rev, 0.01), (rev, None))

    def test_read_error_and_recovery(self):
        self.path.mkdir()
        self.ctrl.client = mirror.CanvasClient(self.path, self.ctrl)
        self.ctrl.client.start()
        rev, _ = self.ctrl.wait_next_preview(0, 3)
        self.assertIn("IsADirectoryError", self.ctrl.get_status_dict()["status_msg"])
        self.path.rmdir()
        self.write_frame(2)
        self.ctrl.wait_next_preview(rev, 2)
        self.assertEqual(self.ctrl.get_status_dict()["status_msg"], "LIVE")

    def test_encoder_close_covered_by_worker_deadline(self):
        # A buffered close may block on a full pipe even after the last write.
        proc = mock.Mock(returncode=1)
        proc.communicate.return_value = (None, b"failed")
        closed = []
        stream = proc.stdin
        stream.close.side_effect = lambda: closed.append(threading.current_thread())
        rec = mirror.Mp4Recorder("unused", self.mp4, 30)
        with mock.patch.object(subprocess, "Popen", return_value=proc):
            rec.start()
            self.assertFalse(rec.stop()[0])
        self.assertEqual(closed, [rec._thread])
        self.assertIsNone(proc.stdin)

    @unittest.skipUnless(shutil.which("ffmpeg"), "requires ffmpeg")
    def test_recording_ignores_inherited_ffreport(self):
        existing = self.root / "existing.mp4"
        existing.write_bytes(b"keep")
        out = io.BytesIO()
        Image.new("RGB", (640, 360)).save(out, format="JPEG")
        rec = mirror.Mp4Recorder("ffmpeg", self.mp4, 30)
        with mock.patch.dict(os.environ, FFREPORT=f"file={existing}"):
            rec.start(out.getvalue())
            time.sleep(0.15)
            ok, _, msg = rec.stop()
            self.assertEqual(os.environ["FFREPORT"], f"file={existing}")
        self.assertTrue(ok, msg)
        self.assertEqual(existing.read_bytes(), b"keep")

    @unittest.skipUnless(shutil.which("ffmpeg"), "requires ffmpeg")
    def test_missing_audio_track_preserves_video(self):
        rec = mirror.Mp4Recorder("ffmpeg", self.mp4, 30)
        out = io.BytesIO()
        Image.new("RGB", (640, 360)).save(out, format="JPEG")
        # A nominally successful encoder can output a container without audio.
        rec.start(out.getvalue())
        try:
            rec._tmp_audio = rec._tmp_dir / "empty.m4a"
            rec._aproc = subprocess.Popen([
                "ffmpeg", "-v", "error", "-f", "lavfi", "-i", "anullsrc",
                "-t", "0", str(rec._tmp_audio)
            ], stdin=subprocess.DEVNULL, env=mirror._ffmpeg_env())
            self.assertEqual(rec._aproc.wait(timeout=5), 0)
            time.sleep(0.15)
        finally:
            ok, _, msg = rec.stop()
        self.assertFalse(ok)
        self.assertIn("preserved", msg)
        self.assertFalse(self.mp4.exists())
        self.assertGreater(rec._tmp_video.stat().st_size, 0)

    def test_canvas_stall_and_recovery(self):
        self.write_frame(2)
        port = self.ctrl.start_web_server()
        base = f"http://127.0.0.1:{port}"
        self.ctrl.client = mirror.CanvasClient(self.path, self.ctrl)
        self.ctrl.client.start()
        with urlopen(base + "/stream.mjpg", timeout=4) as stream:
            def pixel():
                self.assertEqual(stream.readline(), b"--frame\r\n")
                self.assertIn(b"image/jpeg", stream.readline())
                size = int(stream.readline().split(b":")[1])
                self.assertEqual(stream.readline(), b"\r\n")
                jpg = stream.read(size)
                self.assertEqual(stream.read(2), b"\r\n")
                return Image.open(io.BytesIO(jpg)).getpixel((0, 0))[0]

            self.assertGreater(pixel(), 240)
            self.assertTrue(self.ctrl.get_status_dict()["connected"])
            self.assertLess(pixel(), 80)
            with urlopen(base + "/api/status", timeout=2) as response:
                st = json.load(response)
            self.assertFalse(st["connected"])
            self.assertEqual(st["total_frames"], 1)
            self.assertEqual(st["stream_fps"], 0)
            self.assertIsNone(self.ctrl._latest_raw)
            self.path.unlink()
            time.sleep(0.1)
            self.write_frame(2)
            time.sleep(0.1)
            self.assertFalse(self.ctrl.get_status_dict()["connected"])
            self.write_frame(4)
            self.assertGreater(pixel(), 240)
            st = self.ctrl.get_status_dict()
            self.assertTrue(st["connected"])
            self.assertEqual(st["total_frames"], 2)

    @unittest.skipUnless(shutil.which("ffmpeg"), "requires ffmpeg")
    def test_output_collision_and_empty_recording(self):
        rec = mirror.Mp4Recorder("ffmpeg", self.mp4, 30)
        out = io.BytesIO()
        Image.new("RGB", (640, 360)).save(out, format="JPEG")
        rec.start(out.getvalue())
        time.sleep(0.15)
        self.mp4.write_bytes(b"keep")
        ok, _, msg = rec.stop()
        self.assertFalse(ok)
        self.assertIn("preserved files", msg)
        self.assertEqual(self.mp4.read_bytes(), b"keep")
        with self.assertRaises(FileExistsError):
            rec.start()
        self.mp4.unlink()
        rec.start()
        self.assertFalse(rec.stop()[0])
        self.assertFalse(self.mp4.exists())

    @unittest.skipUnless(shutil.which("ffmpeg"), "requires ffmpeg")
    def test_recorded_loss_slate(self):
        self.write_frame(2)
        self.ctrl.client = mirror.CanvasClient(self.path, self.ctrl)
        self.ctrl.client.start()
        rev, jpg = self.ctrl.wait_next_preview(0, 2)
        self.assertTrue(jpg)
        self.ctrl.start_record(self.mp4)
        rev, slate = self.ctrl.wait_next_preview(rev, 4)
        self.assertTrue(slate)
        time.sleep(0.2)
        self.write_frame(4)
        self.ctrl.wait_next_preview(rev, 2)
        time.sleep(0.2)
        self.assertIn("Saved MP4", self.ctrl.stop_record())
        pixels = subprocess.check_output([
            "ffmpeg", "-v", "error", "-xerror", "-i", str(self.mp4),
            "-vf", "scale=1:1", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"
        ], timeout=10, env=mirror._ffmpeg_env())
        self.assertGreater(pixels[0], 200)
        self.assertLess(min(pixels[::3]), 80)
        self.assertGreater(pixels[-3], 200)


if __name__ == "__main__":
    unittest.main()
