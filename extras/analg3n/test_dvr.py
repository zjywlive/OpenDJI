"""Offline AVI publication, error handling and graceful interruption."""
from pathlib import Path
import os
import resource
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time

video = Path(sys.argv[1]).resolve() / 'video'
os.environ.pop('FFREPORT', None)  # Keep decoder logs out of user-selected files.


def check_index(path, expected=None):
    data = path.read_bytes()
    assert data[:4] == b'RIFF' and struct.unpack_from('<I', data, 4)[0] + 8 == len(data)
    frames = struct.unpack_from('<I', data, 48)[0]
    assert frames and (expected is None or frames == expected)
    index = 236 + struct.unpack_from('<I', data, 232)[0]
    assert data[index:index+8] == b'idx1' + struct.pack('<I', 16 * frames)
    assert len(data) == index + 8 + 16 * frames
    assert struct.unpack_from('<I', data, 140)[0] == frames
    cursor = 240
    for i in range(frames):
        tag, flags, offset, size = struct.unpack_from('<4sIII', data, index + 8 + i * 16)
        assert tag == b'00dc' and flags == 16 and cursor == 236 + offset
        assert data[cursor:cursor+8] == tag + struct.pack('<I', size)
        cursor += 8 + size + (size & 1)
    assert cursor == index
    if shutil.which('ffmpeg'):
        subprocess.run(['ffmpeg', '-v', 'error', '-xerror', '-i', path, '-f', 'null', '-'],
                       check=True, timeout=10)
    return data


def reject(args, **kwargs):
    result = subprocess.run(args, capture_output=True, timeout=5, **kwargs)
    assert result.returncode == 1 and result.stderr, result
    assert set(root.iterdir()) == {canvas}, list(root.iterdir())


def interrupt(args, conflict=False, empty=False):
    with subprocess.Popen(args, stdin=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
        try:
            deadline = time.monotonic() + 5
            while True:
                assert not output.exists(), 'unfinished AVI already visible'
                pending = set(root.iterdir()) - {canvas}
                if pending and next(iter(pending)).stat().st_size > (0 if empty else 240):
                    break
                assert proc.poll() is None and time.monotonic() < deadline
                time.sleep(0.01)
            if conflict:
                with output.open('xb') as winner:
                    winner.write(b'keep')
            proc.send_signal(signal.SIGINT)
            # Keep stdin open to exercise an interrupted read without EOF.
            assert proc.wait(timeout=5) == int(conflict or empty), proc.stderr.read()
        finally:
            if proc.poll() is None:
                proc.kill()
    assert set(root.iterdir()) == ({canvas} if empty else {canvas, output})
    if conflict:
        assert output.read_bytes() == b'keep'
    elif not empty:
        check_index(output)


def limit_file():
    resource.setrlimit(resource.RLIMIT_FSIZE, (file_limit, file_limit))


def wait_for(proc, condition):
    deadline = time.monotonic() + 5
    while not condition():
        assert proc.poll() is None and time.monotonic() < deadline
        time.sleep(0.005)


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    canvas = root / 'live.shm'
    output = root / 'retry.avi'
    command = [str(video), str(output), '--canvas', str(canvas), '--frames', '1']
    pixels = b'\x00\x00\xff\xff' * (640 * 360)
    header = struct.pack('<4sIII20xI24x', b'OSDR', 640, 360, 2, 1)
    busy = struct.pack('<4sIII20xI24x', b'OSDR', 640, 360, 3, 1)
    for invalid in (b'', header + pixels[:-1], busy + pixels, b'BAD!' + header[4:] + pixels):
        canvas.write_bytes(invalid)
        reject(command)

    canvas.write_bytes(header + pixels)
    for invalid in (b'', b'broken phase', bytes(65536)):
        reject([video, output, '--publish', root / 'preview.shm'], input=invalid)
    interrupt([video, output], empty=True)
    subprocess.run(command, check=True, timeout=5)
    data = check_index(output, 1)
    assert subprocess.run(command, capture_output=True, timeout=5).returncode == 1
    assert output.read_bytes() == data
    output.unlink()

    # Fail both the initial header and the last byte of the final index.
    for file_limit in (100, len(data) - 1):
        reject(command, preexec_fn=limit_file)
    live = [str(video), str(output), '--canvas', str(canvas), '--fps', '10']
    interrupt(live, conflict=True)
    output.unlink()
    interrupt(live)
    output.unlink()
    for bad in ('0', '-1', '1x', '36001', '9' * 30):
        assert subprocess.run([*command, '--segment-frames', bad], capture_output=True,
                              timeout=5).returncode == 2
    reject([video, output, '--segment-frames', '1'], input=b'')
    first, second = [root / f'retry.{n:06}.avi' for n in (1, 2)]
    segmented = [*live, '--segment-frames', '2']
    start = time.monotonic()
    subprocess.run([*segmented, '--frames', '4'], check=True, timeout=5)
    assert time.monotonic() - start >= 0.35, 'cadence reset on rollover'
    assert set(root.iterdir()) == {canvas, first, second}
    assert check_index(first, 2) == check_index(second, 2)
    first.unlink()
    second.write_bytes(b'keep')
    assert subprocess.run([*segmented, '--frames', '5'], capture_output=True, timeout=5).returncode == 1
    assert set(root.iterdir()) == {canvas, first, second} and second.read_bytes() == b'keep'
    check_index(first, 2)
    first.unlink()
    second.unlink()

    # Stop partway through segment two, after its first complete frame.
    with subprocess.Popen([*live, '--segment-frames', '4']) as proc:
        try:
            wait_for(proc, lambda: first.exists() and any(
                f.stat().st_size > 240 for f in root.glob('.video-*')))
            proc.send_signal(signal.SIGINT)
            assert proc.wait(timeout=5) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
    assert set(root.iterdir()) == {canvas, first, second}
    check_index(first, 4)
    assert struct.unpack_from('<I', check_index(second), 48)[0] < 4
    first.unlink()
    second.unlink()

    # A busier second frame exceeds a per-file limit that fits the first exactly.
    file_limit = len(data)
    with subprocess.Popen([video, output, '--canvas', canvas, '--fps', '2',
                           '--segment-frames', '1', '--frames', '2'],
                          preexec_fn=limit_file, stderr=subprocess.PIPE) as proc:
        try:
            wait_for(proc, first.exists)
            canvas.write_bytes(header + bytes(range(256)) * (len(pixels) // 256))
            assert proc.stderr is not None
            assert proc.wait(timeout=5) == 1 and b'AVI' in proc.stderr.read()
        finally:
            if proc.poll() is None:
                proc.kill()
    assert set(root.iterdir()) == {canvas, first}
    check_index(first, 1)
    print('DVR: segmented cadence, interruption, conflict and file limit passed')
    print('DVR: invalid inputs, write failures, retry, atomic publication and SIGINT passed')
