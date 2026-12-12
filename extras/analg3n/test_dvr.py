"""Offline AVI publication, error handling and graceful interruption."""
from pathlib import Path
import resource
import signal
import struct
import subprocess
import sys
import tempfile
import time

video = Path(sys.argv[1]).resolve() / 'video'


def check_index(path, expected=None):
    data = path.read_bytes()
    assert data[:4] == b'RIFF' and struct.unpack_from('<I', data, 4)[0] + 8 == len(data)
    frames = struct.unpack_from('<I', data, 48)[0]
    assert frames and (expected is None or frames == expected)
    index = 236 + struct.unpack_from('<I', data, 232)[0]
    assert data[index:index+8] == b'idx1' + struct.pack('<I', 16 * frames)
    assert len(data) == index + 8 + 16 * frames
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


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    canvas = root / 'live.shm'
    output = root / 'retry.avi'
    command = [video, output, '--canvas', canvas, '--frames', '1']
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
    live = [video, output, '--canvas', canvas, '--fps', '10']
    interrupt(live, conflict=True)
    output.unlink()
    interrupt(live)
    print('DVR: invalid inputs, write failures, retry, atomic publication and SIGINT passed')
