"""Offline timing checks with numeric arrays and temporary reports only."""
import contextlib
import io
import json
from pathlib import Path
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

    def run_clip(self):
        with patch.object(latency, 'decode', return_value=(self.frames, self.t)):
            latency.main([str(self.report), 'full:sample.mp4', '--lens', '0,1,1,2', '--pc-rows', '1'])

    def test_known_delay(self):
        self.t += 120
        signal = (np.arange(len(self.t)) // 15) % 2
        self.frames[:, 0, 0, 1] = signal * 200
        self.frames[6:, 1, 0, :] = signal[:-6, None] * 200
        self.run_clip()
        rows = json.loads(self.data.read_text())[0]['rows']
        self.assertEqual(len(rows), 11)
        self.assertAlmostEqual(rows[0]['t'], 14.5 / 120)
        np.testing.assert_allclose([r['mid'] for r in rows], 50)
        self.assertIn('11/11 PC switches matched', self.report.read_text())

    def test_bad_measurements_leave_no_files(self):
        for label, t in [('timestamps', self.t[:-1]), ('timestamps', np.zeros_like(self.t)),
                         ('timestamps', self.t[::-1]), ('timestamps', self.t + np.nan),
                         ('PC', self.t)]:
            with self.subTest(label=label), patch.object(latency, 'decode', return_value=(self.frames, t)):
                err = io.StringIO()
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
                    latency.main([str(self.report), 'full:sample.mp4', '--lens', '0,1,1,2', '--pc-rows', '1'])
                self.assertIn(label, err.getvalue())
                self.assertFalse(self.report.exists())
                self.assertFalse(self.data.exists())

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
