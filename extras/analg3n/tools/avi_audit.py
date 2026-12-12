#!/usr/bin/env python3
"""Check numbered AVI segments from video.c, optionally decoding every frame."""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess


JPEG_CAP = 256 * 1024
MOVI = 236  # idx1 offsets are relative to the 'movi' tag.


def read_at(fd, pos, size):
    data = os.pread(fd, size, pos)
    if len(data) != size:
        raise ValueError('truncated')
    return data


def check_header(fd, size):
    """Match dvr_build_avi_header's single-stream MJPEG layout."""
    h = read_at(fd, 0, 240)

    def u32(pos):
        return struct.unpack_from('<I', h, pos)[0]

    if h[:4] != b'RIFF' or h[8:16] != b'AVI LIST':
        raise ValueError('riff_header')
    if u32(4) + 8 != size:
        raise ValueError('truncated' if u32(4) + 8 > size else 'riff_size')
    frames, fps = u32(48), u32(132)
    if not 1 <= frames <= 36000 or u32(140) != frames:
        raise ValueError('frame_count')
    if not 1 <= fps <= 120 or u32(32) != 1000000 // fps:
        raise ValueError('frame_rate')
    if (h[16:32] != struct.pack('<I8sI', 204, b'hdrlavih', 56)
            or h[36:88] != struct.pack('<9I16x', 2000000, 0, 16, frames, 0, 1, JPEG_CAP, 640, 360)):
        raise ValueError('avih')
    if (h[88:108] != struct.pack('<4sI8sI', b'LIST', 128, b'strlstrh', 56)
            or h[108:164] != struct.pack('<8s12x6I8xHH', b'vidsMJPG', 1, fps, 0, frames,
                                         JPEG_CAP, 0xffffffff, 640, 360)):
        raise ValueError('strh')
    if h[164:212] != struct.pack('<4s4IHH4sI16x', b'strf', 40, 40, 640, 360, 1, 24,
                                 b'MJPG', 640 * 360 * 3):
        raise ValueError('strf')
    if h[212:232] != struct.pack('<4sI12s', b'JUNK', 8, b'AnalG3N LIST') or h[236:] != b'movi':
        raise ValueError('movi_header')
    index = MOVI + u32(232)
    if index < 240 or index + 8 + 16 * frames != size:
        raise ValueError('movi_size')
    if read_at(fd, index, 8) != struct.pack('<4sI', b'idx1', 16 * frames):
        raise ValueError('idx1_header')
    return frames, fps, index


def decode_segment(ffmpeg, fd, frames):
    # Structural reads use pread, so the same descriptor is still at byte 0.
    # Never re-open a segment by name or allow the demuxer to open other inputs.
    cmd = [ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-err_detect', 'explode',
           '-max_pixels', str(640 * 360), '-protocol_whitelist', 'pipe',
           '-threads', '1', '-c:v', 'mjpeg', '-f', 'avi', '-i', 'pipe:0',
           '-map', '0:v:0', '-fps_mode', 'passthrough', '-progress', 'pipe:1',
           '-nostats', '-f', 'null', '-']
    # FFREPORT can write a log to an arbitrary inherited filename, even
    # if all media output is discarded.
    env = os.environ.copy()
    env.pop('FFREPORT', None)
    try:
        proc = subprocess.run(cmd, stdin=fd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env,
                              timeout=max(30, frames // 20))
    except subprocess.TimeoutExpired as exc:
        raise ValueError('decode_timeout') from exc
    except OSError as exc:
        raise ValueError('ffmpeg_launch_failed') from exc
    if proc.returncode:
        raise ValueError('decode_failed')
    # FFmpeg may exit successfully even when a damaged packet was skipped.
    final = dict(line.split(b'=', 1) for line in proc.stdout.splitlines() if b'=' in line)
    if final.get(b'progress') != b'end':
        raise ValueError('decode_incomplete')
    if final.get(b'frame', b'').strip() != str(frames).encode('ascii'):
        raise ValueError('decode_frame_count')


def check_segment(directory, name, result, ffmpeg=None):
    if ffmpeg:
        result['structure_ok'] = False
    if not stat.S_ISREG(os.stat(name, dir_fd=directory, follow_symlinks=False).st_mode):
        raise ValueError('not_regular')
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise ValueError('not_regular')
        result['bytes'] = info.st_size
        frames, fps, index = check_header(fd, info.st_size)
        cursor = 240
        for i in range(frames):
            result['error_frame'] = i + 1
            tag, flags, offset, length = struct.unpack('<4sIII', read_at(fd, index + 8 + 16*i, 16))
            end = cursor + 8 + length
            if (tag != b'00dc' or flags != 16 or offset != cursor - MOVI
                    or not 4 <= length <= JPEG_CAP or end + (length & 1) > index):
                raise ValueError('idx1_entry')
            if read_at(fd, cursor, 8) != struct.pack('<4sI', tag, length):
                raise ValueError('frame_header')
            if read_at(fd, cursor + 8, 2) != b'\xff\xd8' or read_at(fd, end - 2, 2) != b'\xff\xd9':
                raise ValueError('jpeg_marker')
            if length & 1 and read_at(fd, end, 1) != b'\0':
                raise ValueError('frame_padding')
            cursor = end + (length & 1)
        del result['error_frame']
        if cursor != index:
            raise ValueError('frame_extent')
        result['fps'] = fps
        if ffmpeg:
            result['structure_ok'] = True
            decode_segment(ffmpeg, fd, frames)
            after = os.fstat(fd)
            if (after.st_size, after.st_mtime_ns, after.st_ctime_ns) != (
                    info.st_size, info.st_mtime_ns, info.st_ctime_ns):
                raise ValueError('segment_changed')
            result['decoded_frames'] = frames
        result['frames'] = frames
    finally:
        os.close(fd)


@contextmanager
def open_directory(path):
    # O_NOFOLLOW applies to the final component only, so open each in turn.
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    fd = os.open(path.anchor or '.', flags)
    try:
        for part in path.parts[bool(path.anchor):]:
            child = os.open(part, flags, dir_fd=fd)
            os.close(fd)
            fd = child
        yield fd
    finally:
        os.close(fd)


def audit(base, expected_segments=None, *, decode=False):
    if expected_segments is not None and not 1 <= expected_segments < 2**64:
        raise ValueError('invalid_expected_segments')
    parent, leaf = os.path.split(base)
    stem = leaf.removesuffix('.avi')
    if not stem or leaf in ('.', '..'):
        raise ValueError('invalid_base')
    ffmpeg = shutil.which('ffmpeg') if decode else None
    if decode and not ffmpeg:
        raise ValueError('ffmpeg_unavailable')
    prefix = stem + '.'
    segments, invalid, missing = [], [], []
    with open_directory(Path(parent)) as directory:
        candidates = []
        with os.scandir(directory) as entries:
            for entry in entries:
                name = entry.name
                if not name.startswith(prefix) or not name.endswith('.avi') or name == stem + '.avi':
                    continue
                field = name[len(prefix):-4]
                if '.' in field:  # A different dotted recording prefix.
                    continue
                n = int(field) if field.isascii() and field.isdecimal() and len(field) <= 20 else 0
                if not 1 <= n < 2**64 or field != f'{n:06d}':
                    invalid.append(name)
                else:
                    candidates.append((n, name))
        expected = 1
        for n, name in sorted(candidates):
            if n > expected:
                missing.append([expected, n - 1])
            expected = n + 1
            result = {'name': name, 'number': n}
            try:
                check_segment(directory, name, result, ffmpeg)
            except ValueError as exc:
                result['error'] = str(exc)
            except OSError as exc:
                result.update(error='read_error', errno=exc.errno)
            segments.append(result)
    unexpected = []
    if expected_segments is not None:
        if expected <= expected_segments:
            missing.append([expected, expected_segments])
        unexpected = [n for n, _ in candidates if n > expected_segments]
        missing = [[a, min(b, expected_segments)] for a, b in missing if a <= expected_segments]
    # video.c fixes the rate at recording start. Segment lengths may vary.
    rates = {s['fps'] for s in segments if 'fps' in s and s.get('error') != 'segment_changed'}
    ok = (len(rates) == 1 and not (invalid or missing or unexpected)
          and all('error' not in s for s in segments))
    report = dict(ok=ok, segments=segments, invalid_names=sorted(invalid), missing_ranges=missing,
                  valid_frames=sum(s.get('frames', 0) for s in segments))
    if expected_segments is not None:
        report.update(expected_segments=expected_segments, unexpected_segments=sorted(unexpected))
    if decode:
        report['decode'] = True
    if not segments:
        report['error'] = 'no_segments'
    elif len(rates) > 1:
        report.update(error='mixed_frame_rates', frame_rates=sorted(rates))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', help='recording prefix, e.g. clip or clip.avi')
    parser.add_argument('--expected-segments', type=int, help='known final segment number')
    parser.add_argument('--decode', action='store_true', help='also verify decoded frame counts with FFmpeg')
    args = parser.parse_args()
    try:
        report = audit(args.base, args.expected_segments, decode=args.decode)
    except (ValueError, OSError) as exc:
        print(json.dumps({'ok': False, 'error': str(exc)}))
        return 2
    print(json.dumps(report))
    return 0 if report['ok'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
