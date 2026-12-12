"""Offline receiver -> canvas -> indexed AVI round-trip, with no device access."""
import os
from pathlib import Path
import resource
import shutil
import struct
import subprocess
import sys
import tempfile

build = Path(sys.argv[1]).resolve()
os.environ.pop('FFREPORT', None)  # Keep decoder logs out of user-selected files.


def run(*args, **kwargs):
    return subprocess.run(args, check=True, timeout=45, **kwargs)


def validate(path, expected=None):
    data = path.read_bytes()
    assert data[:4] == b'RIFF' and data[8:12] == b'AVI '
    assert struct.unpack_from('<I', data, 4)[0] + 8 == len(data)
    frames = struct.unpack_from('<I', data, 48)[0]
    assert frames >= 1 and (expected is None or frames == expected)
    pos = 236 + struct.unpack_from('<I', data, 232)[0]
    assert data[pos:pos+8] == b'idx1' + struct.pack('<I', frames * 16)
    for i in range(frames):
        tag, flags, offset, size = struct.unpack_from('<4sIII', data, pos + 8 + i * 16)
        start = offset + 236
        assert tag == b'00dc' and flags == 16 and data[start:start+4] == tag
        assert struct.unpack_from('<I', data, start+4)[0] == size
        assert data[start+8:start+10] == b'\xff\xd8' and data[start+6+size:start+8+size] == b'\xff\xd9'
    if shutil.which('ffmpeg'):
        run('ffmpeg', '-v', 'error', '-xerror', '-i', str(path), '-f', 'null', '-')
    return frames


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    raw = root / 'phase.s8'
    run(build / 'test_cvbs', env=dict(os.environ, ODJI_PHASE_FIXTURE=str(raw)))
    # Different spellings of one output must not leave a canvas at the AVI path.
    aliased = root / 'same.avi'
    partial = root / 'partial.shm'
    def restrict_canvas():
        resource.setrlimit(resource.RLIMIT_FSIZE, (32768, 32768))

    for dest, setup in ((str(root) + '/./same.avi', None), (partial, restrict_canvas)):
        with raw.open('rb') as source:
            error = subprocess.run([build / 'video', aliased, '--publish', dest],
                                   stdin=source, capture_output=True, timeout=10, preexec_fn=setup)
        assert error.returncode == 1 and error.stderr
        assert not aliased.exists() and not partial.exists(), 'failed setup left a canvas behind'
    alias = root / 'alias'
    alias.symlink_to(root, target_is_directory=True)
    for name in ('same.000001.avi', 'same.000002.avi', 'same.1000000.avi', 'same.avi'):
        with raw.open('rb') as source:
            error = subprocess.run([build / 'video', aliased, '--segment-frames', '1',
                                    '--frames', '2', '--publish', alias / name],
                                   stdin=source, capture_output=True, timeout=10)
        assert error.returncode == 1 and error.stderr, name
        assert not list(root.glob('same*.avi')), 'canvas collides with the segment series'
        assert not list(root.glob('.video-*'))
    # A matching basename in a separate directory is not a collision.
    other = root / 'other'
    other.mkdir()
    with raw.open('rb') as source:
        run(build / 'video', root / 'short.avi', '--segment-frames', '1', '--frames', '2',
            '--publish', other / 'short.000002.avi', stdin=source)
    assert validate(root / 'short.000002.avi') == 1
    canvas = root / 'live.shm'
    for mode in range(4):
        output = root / f'{mode}.avi'
        with raw.open('rb') as f:
            run(build / 'video', output, '--deint', str(mode),
                *(['--publish', canvas] if mode == 0 else ['--4:3']), stdin=f)
        assert validate(output) >= 10
    assert canvas.stat().st_size == 64 + 640 * 360 * 4
    # Compare complete MJPEG chunks across boundaries to the uninterrupted decode.
    with raw.open('rb') as f:
        run(build / 'video', root / 'split.avi', '--segment-frames', '3', '--frames', '8',
            '--publish', root / 'split.shm', stdin=f)
    parts = sorted(root.glob('split*.avi'))
    assert len(parts) == 3
    assert [validate(part) for part in parts] == [3, 3, 2]
    chunks = b''.join(part.read_bytes()[240:-(8 + n * 16)] for part, n in zip(parts, (3, 3, 2)))
    original = (root / '0.avi').read_bytes()
    assert chunks == original[240:240+len(chunks)]
    assert (root / 'split.shm').stat().st_size == canvas.stat().st_size
    result = root / 'capture.avi'
    run(build / 'video', result, '--canvas', canvas, '--fps', '30', '--frames', '3')
    validate(result, 3)
    before = result.read_bytes()
    assert subprocess.run([build / 'video', result], input=b'', capture_output=True).returncode != 0
    assert result.read_bytes() == before
    replay = build / 'cvbs_replay'
    bbd = root / 'recording.bbd'
    samples = bytearray(raw.read_bytes())
    # Straddle 16 KiB boundaries below and at the marker threshold, then
    # span two whole chunks. Use an offset ring and a metadata record.
    for start, count in [(33*16384-90, 255), (40*16384-1, 256),
                         (58*16384-9, 38000), (len(samples)-256, 256)]:
        samples[start:start+count] = (b'\x80\x7f' * count)[:count]
    header = struct.pack('<IIQQI12x24x', 0x31444242, 0, len(samples), 123456789, 1)
    bbd.write_bytes(header + samples)
    for playback in ('serial', 'threaded'):
        dest = root / playback
        dest.mkdir()
        stats = run(replay, bbd, dest, '-s', '1', '-n', '2', '-D',
                    *(['-t'] if playback == 'threaded' else []), capture_output=True).stdout
        assert b'marker gaps: 3\n' in stats, stats
        assert b'deadline closes: 2' in stats and b'== 13 fields' in stats, stats
        assert sorted(p.name for p in dest.iterdir()) == [
            'field_001_p1.ppm', 'field_002_p0.ppm', 'native_001.ppm', 'native_002.ppm']
        for image in dest.iterdir():
            data = image.read_bytes()
            assert data.startswith(b'P6 ') and data == (root / 'serial' / image.name).read_bytes()

    def reject(*args):
        result = subprocess.run([replay, bbd, root, *args], capture_output=True, timeout=10)
        assert result.returncode == 1 and result.stderr, (args, result)

    protected = root / 'native_000.ppm'
    protected.write_bytes(b'keep')
    reject('-t', '-n', '1')
    assert protected.read_bytes() == b'keep' and not list(root.glob('field_*.ppm'))
    for args in [('-d', '4'), ('-n', '-1'), ('-s', '2x'), ('-S', '201'), ('-s',), ('-x',)]:
        reject(*args)
    dense = (b'\x7f' * 256 + b'\0') * 4200
    bbd.write_bytes(struct.pack('<IIQQ16x', 0x31444242, 0, len(dense), 0) + dense)
    assert b'marker gaps: 4200\n' in run(replay, bbd, root, '-n', '0', capture_output=True).stdout
    for malformed in [b'BBD1', header + samples[:-1],
                      struct.pack('<IIQQ16x', 0x31444242, 0, 1, 2**64-1) + b'x']:
        bbd.write_bytes(malformed)
        reject('-n', '0')
    print('video integration: four decoder modes, canvas, AVI index, replay and overwrite protection passed')
