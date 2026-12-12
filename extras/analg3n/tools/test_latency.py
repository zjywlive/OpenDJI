"""Offline timing checks with numeric arrays and temporary files only."""
import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import video_latency as latency


class LatencyTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.report = Path(temp.name) / 'result.html'
        self.data = self.report.with_suffix('.json')
        self.t = np.arange(180) / 120
        self.frames = np.zeros((len(self.t), 2, 1, 3), dtype=np.uint8)

    @contextlib.contextmanager
    def video(self, frames, t):
        with patch.object(latency, 'timestamps', return_value=t), \
                patch.object(latency, 'H', frames.shape[1]), patch.object(latency, 'W', frames.shape[2]), \
                patch.object(subprocess, 'Popen') as popen:
            proc = popen.return_value.__enter__.return_value
            proc.stdout = io.BytesIO(frames.tobytes())
            proc.wait.return_value = proc.poll.return_value = 0
            yield proc

    def run_clip(self):
        latency.main([str(self.report), 'full:sample.mp4', '--lens', '0,1,1,2', '--pc-rows', '1'])

    def test_full_signal_matches_sorted_float32_reference(self):
        frames = np.random.default_rng(42).integers(256, size=(19, 12, 27, 3), dtype=np.uint8)
        t = np.arange(len(frames)) / 120
        top = frames[:, 1:3, 2:22].astype(np.float32)
        pc = (top[..., 1] - (top[..., 0] + top[..., 2]) / 2).mean((1, 2))
        roi = frames[:, 3:, 1:26].astype(np.float32).mean(3).reshape(len(t), -1)
        # 225 pixels * 6% = 13.5. Keep 14, in ascending order for float32 reduction.
        lens = np.sort(roi, 1)[:, -14:].mean(1)
        with self.video(frames, t), \
                patch.object(latency, 'norm', wraps=latency.norm) as norm:
            latency.measure('sample.mp4', 'full', (1, 26, 3, 12), 1, (2, 22, 1, 3))
        self.assertEqual(norm.call_count, 2)
        for call, expected in zip(norm.call_args_list, (pc, lens)):
            self.assertEqual(call.args[0].dtype, expected.dtype)
            np.testing.assert_array_equal(call.args[0], expected)

    def test_known_delay(self):
        self.t += 120
        signal = (np.arange(len(self.t)) // 15) % 2
        self.frames[:, 0, 0, 1] = signal * 200
        self.frames[6:, 1, 0, :] = signal[:-6, None] * 200
        with self.video(self.frames, self.t):
            self.run_clip()
        rows = json.loads(self.data.read_text())[0]['rows']
        self.assertEqual(len(rows), 11)
        self.assertAlmostEqual(rows[0]['t'], 14.5 / 120)
        np.testing.assert_allclose([r['mid'] for r in rows], 50)
        self.assertIn('11/11 PC switches matched', self.report.read_text())

    def test_bars_preserves_pattern_when_brightness_is_constant(self):
        frames = np.zeros((len(self.t), 2, 2, 3), dtype=np.uint8)
        signal = (np.arange(len(self.t)) // 15) % 2
        frames[:, 0, :, 1] = signal[:, None] * 200
        frames[6:, 1, 0, :] = signal[:-6, None] * 200
        frames[:, 1, 1, :] = 200 - frames[:, 1, 0, :]
        with self.video(frames, self.t):
            rows, switches, alternative = latency.measure('clip', 'bars', (0, 2, 1, 2), 1)
        self.assertEqual(len(rows), 11)
        self.assertEqual(switches, 11)
        np.testing.assert_allclose([r['mid'] for r in rows], 50)
        self.assertAlmostEqual(alternative, 175)

    def test_bad_measurements_leave_no_files(self):
        for label, t in [('timestamps', self.t[:-1]), ('timestamps', np.zeros_like(self.t)),
                         ('timestamps', self.t[::-1]), ('timestamps', self.t + np.nan),
                         ('PC', self.t)]:
            with self.subTest(label=label), self.video(self.frames, t):
                err = io.StringIO()
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
                    self.run_clip()
                self.assertIn(label, err.getvalue())
                self.assertFalse(self.report.exists())
                self.assertFalse(self.data.exists())

    def test_short_reads_and_bounded_blocks(self):
        class Fragmented(io.BytesIO):
            largest = 0

            def readinto(self, buf):
                self.largest = max(self.largest, len(buf))
                return super().readinto(buf[:7])

        self.frames[:, 1, 0, :] = np.arange(len(self.t))[:, None]
        with self.video(self.frames, self.t) as proc:
            proc.stdout = Fragmented(self.frames.tobytes())
            _, lens, _ = latency.decode('clip', 'full', (0, 1, 1, 2), (0, 1, 0, 1))
            np.testing.assert_array_equal(lens, np.arange(len(self.t)))
            self.assertEqual(proc.stdout.largest, latency.BLOCK_FRAMES * self.frames[0].nbytes)
            self.assertLess(proc.stdout.largest, self.frames.nbytes)

    def test_failed_decode_aborts_report(self):
        for delta in (-1, 1, 0):
            with self.subTest(delta=delta), self.video(self.frames, self.t) as proc:
                proc.stdout = io.BytesIO(bytes(self.frames.nbytes + delta))
                proc.poll.return_value = None if delta else 1
                proc.wait.return_value = proc.returncode = 1
                err = io.StringIO()
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
                    self.run_clip()
                self.assertIn("timestamps" if delta else "non-zero", err.getvalue())
                self.assertEqual(proc.kill.call_count, int(bool(delta)))
                self.assertFalse(self.report.exists())
                self.assertFalse(self.data.exists())

    def test_probe_timestamps_and_slow_motion(self):
        with patch.object(subprocess, 'run') as run:
            run.return_value.stdout = '0.0\nN/A\n'
            with self.assertRaisesRegex(ValueError, 'timestamps'):
                latency.timestamps('clip')
            run.side_effect = [subprocess.CompletedProcess([], 0, '0.0,\n0.1\n'),
                               subprocess.CompletedProcess([], 0, '30/1\n240\n')]
            np.testing.assert_array_equal(latency.timestamps('clip'), [0, 0.0125])

    @unittest.skipUnless(shutil.which('ffmpeg') and shutil.which('ffprobe'), 'requires FFmpeg and ffprobe')
    def test_lossless_clip_both_modes(self):
        path = self.report.with_suffix('.mkv')
        frames = np.random.default_rng(17).integers(256, size=(11, 8, 16, 3), dtype=np.uint8)
        subprocess.run(['ffmpeg', '-v', 'error', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', '16x8',
                        '-r', '25', '-i', '-', '-c:v', 'ffv1', str(path)],
                       env=latency._ffmpeg_env(), input=frames.tobytes(), check=True)
        roi = frames[:, 2:].astype(np.float32).mean(3).reshape(len(frames), -1)
        logs = [path.with_name(name + '.log') for name in ('ffprobe', 'ffmpeg')]
        for log in logs:
            log.write_bytes(b'keep')
        report = f"file={path.with_name('%p.log')}"
        with patch.object(latency, 'W', 16), patch.object(latency, 'H', 8), \
                patch.dict(os.environ, FFREPORT=report):
            for mode in ('full', 'bars'):
                pc, lens, t = latency.decode(path, mode, (0, 16, 2, 8), (0, 16, 0, 2))
                self.assertEqual(os.environ['FFREPORT'], report)
                for log in logs:
                    with self.subTest(mode=mode, log=log.name):
                        self.assertEqual(log.read_bytes(), b'keep')
                np.testing.assert_array_equal(t, np.arange(11) / 25)
                top = frames[:, :2].astype(np.float32)
                expected = (top[..., 1] - (top[..., 0] + top[..., 2]) / 2).mean((1, 2))
                np.testing.assert_array_equal(pc, expected)
                np.testing.assert_array_equal(lens, roi if mode == 'bars' else np.sort(roi, 1)[:, -6:].mean(1))

    def test_partial_measurement(self):
        t = np.arange(60) / 120
        lens = np.where(t < 0.2, 0.0, 0.75)
        rows = latency.pair([(0.15, 1)], [(0.2, 1)], lens, t, False)
        self.assertIsNone(rows[0]['settled'])
        latency.write_reports(self.report, [dict(rows=rows, title='partial', file='sample.mp4',
                                                 npc=2, names=('BLACK', 'WHITE'), alt=None)])
        self.assertIn('n/a', self.report.read_text())
        self.assertIn('"settled": null', self.data.read_text())
        self.assertIsNone(latency.xcorr_lag([(0.15, 1), (0.3, 0)], lens, t, 'full'))

    def test_malformed_region_or_mode(self):
        for args in [['bad:clip'], ['full:clip', '--lens', '1,1,2,4'], ['bars:clip', '--pc-rows', '481']]:
            with self.subTest(args=args), patch.object(latency, 'decode') as decode:
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    latency.main([str(self.report), *args])
                decode.assert_not_called()

    def test_missing_transition_not_counted_twice(self):
        # The first two switches never reached the lens. One rising edge
        # must not be paired to both the first and third PC timestamps.
        t = np.arange(100) / 120
        lens = (t >= 0.36).astype(float)
        pc = [(0.1, 1), (0.2, 0), (0.3, 1)]
        rows = latency.pair(pc, [(0.36, 1)], lens, t, False)
        self.assertEqual([r['t'] for r in rows], [0.3])

    def test_chart_bounds_follow_valid_samples(self):
        clip = dict(title='synthetic', file='sample.mp4', npc=1, names=('A','B'),
                    alt=None, rows=[dict(t=0.1, to=1, onset=-5, mid=201, settled=238)])
        report = latency.html([clip])
        self.assertIn('>240</text>', report)
        self.assertIn('>-20</text>', report)
        self.assertNotIn('253/255', report)

    def test_existing_outputs_preserved(self):
        for existing in self.report, self.data:
            with self.subTest(path=existing):
                existing.write_text('original')
                with self.assertRaises(FileExistsError):
                    latency.write_reports(self.report, [])
                self.assertEqual(existing.read_text(), 'original')
                self.assertEqual(list(self.report.parent.iterdir()), [existing])
                existing.unlink()

    def test_json_cannot_be_both_outputs(self):
        with self.assertRaises(ValueError):
            latency.write_reports(self.data, [])
        self.assertFalse(self.data.exists())


if __name__ == '__main__':
    unittest.main()
