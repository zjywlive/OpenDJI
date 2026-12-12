"""A failed first canvas read must leave the recording name reusable."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

video = Path(sys.argv[1]).resolve() / 'video'

with tempfile.TemporaryDirectory() as folder:
    canvas = Path(folder) / 'live.shm'
    output = Path(folder) / 'retry.avi'
    command = [video, output, '--canvas', canvas, '--frames', '1']
    pixels = b'\x00\x00\xff\xff' * (640 * 360)
    header = struct.pack('<4sIII20xI24x', b'OSDR', 640, 360, 2, 1)
    busy = struct.pack('<4sIII20xI24x', b'OSDR', 640, 360, 3, 1)
    for invalid in (b'', header + pixels[:-1], busy + pixels, b'BAD!' + header[4:] + pixels):
        canvas.write_bytes(invalid)
        result = subprocess.run(command, capture_output=True, timeout=5)
        assert result.returncode == 1 and result.stderr, result
        assert not output.exists(), 'invalid first frame left an AVI behind'

    canvas.write_bytes(header + pixels)
    subprocess.run(command, check=True, timeout=5)
    data = output.read_bytes()
    assert data[:4] == b'RIFF' and struct.unpack_from('<I', data, 4)[0] + 8 == len(data)
    assert struct.unpack_from('<I', data, 48)[0] == 1
    assert data[-24:-16] == b'idx1' + struct.pack('<I', 16)
    assert subprocess.run(command, capture_output=True, timeout=5).returncode == 1
    assert output.read_bytes() == data
    print('DVR: invalid canvas rejected, retry indexed, existing recording protected')
