"""Offline receiver -> canvas -> indexed AVI round-trip, with no device access."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

build = Path(sys.argv[1]).resolve()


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
    canvas = root / 'live.shm'
    for mode in range(4):
        output = root / f'{mode}.avi'
        with raw.open('rb') as f:
            run(build / 'video', output, '--deint', str(mode),
                *(['--publish', canvas] if mode == 0 else ['--4:3']), stdin=f)
        assert validate(output) >= 10
    assert canvas.stat().st_size == 64 + 640 * 360 * 4
    result = root / 'capture.avi'
    run(build / 'video', result, '--canvas', canvas, '--fps', '30', '--frames', '3')
    validate(result, 3)
    before = result.read_bytes()
    assert subprocess.run([build / 'video', result], input=b'', capture_output=True).returncode != 0
    assert result.read_bytes() == before
    bbd = root / 'recording.bbd'
    bbd.write_bytes(struct.pack('<10I', 0x31444242, 0, raw.stat().st_size, *([0]*7)) + raw.read_bytes())
    run(build / 'cvbs_replay', bbd, root, '-n', '1', '-t', stdout=subprocess.DEVNULL)
    assert (root / 'native_000.ppm').read_bytes().startswith(b'P6 ')
    print('video integration: four decoder modes, canvas, AVI index, replay and overwrite protection passed')
