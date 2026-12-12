"""Exercise the audit CLI using temporary segments from the local DVR writer."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import avi_audit


class AuditTest(unittest.TestCase):
    video = Path(__file__).resolve().parents[1] / 'build' / 'video'

    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            canvas = root / 'live.shm'
            canvas.write_bytes(struct.pack('<4sIII20xI24x', b'OSDR', 640, 360, 2, 1)
                               + b'\0\0\xff\xff' * (640 * 360))
            subprocess.run([cls.video, root / 'clip.avi', '--canvas', canvas, '--fps', '60',
                            '--frames', '3', '--segment-frames', '2'], check=True, timeout=5)
            cls.first = (root / 'clip.000001.avi').read_bytes()
            cls.second = (root / 'clip.000002.avi').read_bytes()
            subprocess.run([cls.video, root / 'other.avi', '--canvas', canvas, '--fps', '50',
                            '--frames', '1', '--segment-frames', '2'], check=True, timeout=5)
            cls.other_rate = (root / 'other.000001.avi').read_bytes()

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.base = self.root / 'test [1].movie'
        self.one = self.root / 'test [1].movie.000001.avi'
        self.two = self.root / 'test [1].movie.000002.avi'

    def cli(self, code, base=None, expected=None, decode=False):
        extra = [] if expected is None else ['--expected-segments', str(expected)]
        if decode:
            extra.append('--decode')
        proc = subprocess.run([sys.executable, '-B', avi_audit.__file__, base or self.base, *extra],
                              capture_output=True, timeout=5)
        self.assertEqual(proc.returncode, code, proc)
        report = json.loads(proc.stdout)
        self.assertIs(report['ok'], code == 0)
        return report

    def test_real_segments(self):
        self.two.write_bytes(self.second)
        self.one.write_bytes(self.first)
        for suffix in ('.avi', '.other.000001.avi', '.000003.avi.part'):
            Path(str(self.base) + suffix).write_bytes(b'ignore')
        before = {p.name: p.read_bytes() for p in self.root.iterdir()}
        report = self.cli(0)
        self.assertEqual(self.cli(0, str(self.base) + '.avi'), report)
        self.assertEqual(report['valid_frames'], 3)
        self.assertEqual([(s['number'], s['frames'], s['fps']) for s in report['segments']],
                         [(1, 2, 60), (2, 1, 60)])
        self.assertEqual(before, {p.name: p.read_bytes() for p in self.root.iterdir()})

    def test_mixed_frame_rates(self):
        self.one.write_bytes(self.first)
        self.two.write_bytes(self.other_rate)
        report = self.cli(1, expected=2)
        self.assertEqual(report['error'], 'mixed_frame_rates')
        self.assertEqual(report['frame_rates'], [50, 60])
        self.assertEqual([s['fps'] for s in report['segments']], [60, 50])
        self.assertEqual(report['valid_frames'], 3)
        self.assertTrue(all('error' not in s for s in report['segments']))

    def test_mixed_rates_with_damaged_first_segment(self):
        self.one.write_bytes(self.first[:-1])
        self.two.write_bytes(self.other_rate)
        self.assertNotIn('error', self.cli(1))
        Path(f'{self.base}.000004.avi').write_bytes(self.first)
        report = self.cli(1)
        self.assertEqual(report['error'], 'mixed_frame_rates')
        self.assertEqual(report['segments'][0]['error'], 'truncated')
        self.assertEqual(report['missing_ranges'], [[3, 3]])

    @unittest.skipUnless(shutil.which('ffmpeg'), 'FFmpeg is optional')
    def test_mixed_rates_still_decode_every_segment(self):
        self.one.write_bytes(self.other_rate)
        self.two.write_bytes(self.first)
        report = self.cli(1, decode=True)
        self.assertEqual(report['error'], 'mixed_frame_rates')
        self.assertEqual([s['decoded_frames'] for s in report['segments']], [1, 2])
        self.assertEqual(report['valid_frames'], 3)

    def test_decode_error_does_not_hide_mixed_rates(self):
        self.one.write_bytes(self.first)
        self.two.write_bytes(self.other_rate)
        with patch('shutil.which', return_value='ffmpeg'), patch.object(
                avi_audit, 'decode_segment', side_effect=[ValueError('decode_failed'), None]):
            report = avi_audit.audit(self.base, decode=True)
        self.assertEqual(report['error'], 'mixed_frame_rates')
        self.assertEqual(report['segments'][0]['error'], 'decode_failed')
        self.assertEqual(report['segments'][1]['decoded_frames'], 1)
        self.assertEqual(report['valid_frames'], 1)

    def test_names_and_gaps(self):
        self.assertEqual(self.cli(1)['error'], 'no_segments')
        self.two.write_bytes(self.second)
        for n in (4, 1000000, 2**64 - 1):
            Path(f'{self.base}.{n:06d}.avi').write_bytes(self.second)
        bad = ['000000', '2', '0000002', '-1', 'x', '０１２３４５', str(2**64), '9' * 100]
        for field in bad:
            Path(f'{self.base}.{field}.avi').touch()
        report = self.cli(1)
        self.assertEqual(report['missing_ranges'], [[1, 1], [3, 3], [5, 999999],
                                                    [1000001, 2**64 - 2]])
        self.assertEqual(report['invalid_names'], sorted(f'{self.base.name}.{n}.avi' for n in bad))

    def test_known_end_of_recording(self):
        self.assertEqual(self.cli(1, expected=2)['missing_ranges'], [[1, 2]])
        self.one.write_bytes(self.first)
        self.assertTrue(self.cli(0)['ok'])
        self.assertEqual(self.cli(1, expected=3)['missing_ranges'], [[2, 3]])
        self.two.write_bytes(self.second)
        self.assertEqual(self.cli(0, expected=2)['valid_frames'], 3)
        self.assertEqual(self.cli(1, expected=1)['unexpected_segments'], [2])
        for n in (0, -1, 2**64):
            self.assertEqual(self.cli(2, expected=n)['error'], 'invalid_expected_segments')

    def test_corrupt_segment_does_not_hide_next(self):
        self.two.write_bytes(self.second)
        self.one.write_bytes(self.first[:-1])
        report = self.cli(1)
        self.assertEqual(report['segments'][0]['error'], 'truncated')
        self.assertEqual(report['valid_frames'], 1)
        self.assertEqual(self.one.read_bytes(), self.first[:-1])

    def test_header_frames_and_index(self):
        data = self.first
        index = len(data) - 40
        end = 248 + struct.unpack_from('<I', data, 244)[0]
        for offset, error in [(0, 'riff_header'), (44, 'avih'), (64, 'avih'), (112, 'strh'),
                              (132, 'frame_rate'), (140, 'frame_count'), (188, 'strf'),
                              (232, 'movi_size'), (236, 'movi_header'), (240, 'frame_header'),
                              (244, 'frame_header'), (248, 'jpeg_marker'), (end-1, 'jpeg_marker'),
                              (index, 'idx1_header'), (index+4, 'idx1_header'),
                              (index+8, 'idx1_entry'), (index+12, 'idx1_entry'),
                              (index+32, 'idx1_entry'), (index+39, 'idx1_entry')]:
            with self.subTest(offset=offset):
                damaged = bytearray(data)
                damaged[offset] ^= 1
                self.one.write_bytes(damaged)
                segment = avi_audit.audit(self.base)['segments'][0]
                self.assertEqual(segment['error'], error)
                if offset >= index + 32:
                    self.assertEqual(segment['error_frame'], 2)
        for data in (b'', self.first[:239], self.first[:end], self.first[:-1], self.first + b'x'):
            self.one.write_bytes(data)
            self.assertFalse(avi_audit.audit(self.base)['ok'])

    def test_odd_padding_and_bounded_reads(self):
        # Replace a single frame with an odd-sized payload and update its sizes.
        header = bytearray(self.second[:240])
        chunk = struct.pack('<4sI', b'00dc', 5) + b'\xff\xd8x\xff\xd9\0'
        index = struct.pack('<4sI4sIII', b'idx1', 16, b'00dc', 16, 4, 5)
        struct.pack_into('<I', header, 4, 232 + len(chunk) + len(index))
        struct.pack_into('<I', header, 232, 4 + len(chunk))
        self.one.write_bytes(header + chunk + index)
        self.two.write_bytes(self.first)
        with patch.object(os, 'pread', wraps=os.pread) as read:
            self.assertTrue(avi_audit.audit(self.base)['ok'])
            self.assertLessEqual(max(call.args[1] for call in read.call_args_list), 240)
        self.one.write_bytes(header + chunk[:-1] + b'x' + index)
        self.assertEqual(self.cli(1)['segments'][0]['error'], 'frame_padding')

    def test_non_regular_paths(self):
        self.one.symlink_to(self.two.name)
        self.two.write_bytes(self.second)
        os.mkfifo(f'{self.base}.000003.avi')
        report = self.cli(1)
        self.assertEqual([s.get('error') for s in report['segments']], ['not_regular', None, 'not_regular'])
        (self.root / 'alias').symlink_to(self.root)
        self.cli(2, self.root / 'alias' / self.base.name)
        self.cli(2, self.root / 'missing' / self.base.name)

    @unittest.skipUnless(shutil.which('ffmpeg'), 'FFmpeg is optional')
    def test_decode_internal_corruption_and_continue(self):
        self.one.write_bytes(self.first)
        self.two.write_bytes(self.second)
        report = self.cli(0, decode=True)
        self.assertEqual([s['decoded_frames'] for s in report['segments']], [2, 1])
        data = bytearray(self.first)
        # Leave the second frame's markers, padding, size and index intact.
        start = 236 + struct.unpack_from('<I', data, len(data) - 8)[0]
        size = struct.unpack_from('<I', data, start + 4)[0]
        data[start + 10:start + 6 + size] = bytes(size - 4)
        self.one.write_bytes(data)
        self.assertEqual(self.cli(0)['valid_frames'], 3)
        checked = self.cli(1, decode=True)
        bad, good = checked['segments']
        self.assertTrue(bad['structure_ok'])
        self.assertEqual(bad['error'], 'decode_failed')
        self.assertEqual(good['decoded_frames'], 1)
        self.assertEqual(checked['valid_frames'], 1)
        self.assertEqual(self.one.read_bytes(), data)

    def test_decoder_unavailable_and_default_mode(self):
        self.one.write_bytes(self.first)
        with patch.dict(os.environ, PATH=str(self.root)):
            self.assertEqual(self.cli(2, decode=True)['error'], 'ffmpeg_unavailable')
            self.assertNotIn('structure_ok', self.cli(0)['segments'][0])

    @unittest.skipUnless(shutil.which('ffmpeg'), 'FFmpeg is optional')
    def test_decode_does_not_write_inherited_report(self):
        self.one.write_bytes(self.first)
        log = self.root / 'ffmpeg.log'
        with patch.dict(os.environ, FFREPORT=f'file={log}'):
            self.assertEqual(self.cli(0, decode=True)['valid_frames'], 2)
        self.assertFalse(log.exists())
        self.assertEqual(self.one.read_bytes(), self.first)

    def test_file_changed_during_decode(self):
        self.one.write_bytes(self.first)
        def replace_frames(*args, **kw):
            self.one.write_bytes(self.second)
            return subprocess.CompletedProcess([], 0, b'frame=2\nprogress=end\n')
        with patch('shutil.which', return_value='ffmpeg'), patch('subprocess.run', side_effect=replace_frames):
            result = avi_audit.audit(self.base, decode=True)
        self.assertFalse(result['ok'])
        self.assertEqual(result['segments'][0]['error'], 'segment_changed')

    def test_decode_must_match_index(self):
        self.one.write_bytes(self.first)
        self.two.write_bytes(self.second[:120])
        runs = (subprocess.CompletedProcess([], 0, b'frame=1\nprogress=end\n'),
                subprocess.CompletedProcess([], 0, b'frame=2\nprogress=continue\n'),
                subprocess.TimeoutExpired('ffmpeg', 60))
        with patch('shutil.which', return_value='ffmpeg'), patch('subprocess.run', side_effect=runs) as run:
            for error in ('decode_frame_count', 'decode_incomplete', 'decode_timeout'):
                result = avi_audit.audit(self.base, decode=True)
                self.assertFalse(result['ok'])
                self.assertEqual(result['segments'][0]['error'], error)
                self.assertEqual(result['segments'][1]['error'], 'truncated')
                self.assertFalse(result['segments'][1]['structure_ok'])
                self.assertEqual(result['valid_frames'], 0)
            self.assertEqual(run.call_count, 3, 'skip malformed structures')


if __name__ == '__main__':
    if len(sys.argv) > 1 and not sys.argv[1].startswith('-'):
        AuditTest.video = Path(sys.argv.pop(1)).resolve() / 'video'
    unittest.main()
