"""Host-only Y4M regression using the synthetic dumps from test_fm_cvbs."""
from pathlib import Path
import resource
import signal
import subprocess
import sys
import tempfile


def limit_output():
    # Allow the entire first frame, but force a short write in the second.
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    resource.setrlimit(resource.RLIMIT_FSIZE, (462000, 462000))


def check_pixels(frame, ppm):
    _, dims, _, rgb = ppm.split(b"\n", 3)
    height = int(dims.split()[1])

    def pixel(x, y):
        row = min(height - 1, max(0, (y + 0.5) * height / 480 - 0.5))
        i = (int(row) * 640 + x) * 3
        j = i + 640 * 3 if int(row) + 1 < height else i
        return [rgb[i+k] + (rgb[j+k] - rgb[i+k]) * (row % 1) for k in range(3)]

    # Limited-range BT.601, with centered chroma over each sampled 2x2 block.
    n = 640 * 480
    for y in range(0, 480, 10):
        for x in range(0, 640, 14):
            cb = cr = 128
            for v in (y, y+1):
                for u in (x, x+1):
                    r, g, b = pixel(u, v)
                    luma = .299*r + .587*g + .114*b
                    cb += 56 * (b - luma) / (255 * 1.772)
                    cr += 56 * (r - luma) / (255 * 1.402)
                    assert abs(frame[v*640+u] - (16 + 219*luma/255)) <= 2, (u, v)
            i = n + (y//2)*320 + x//2
            assert abs(frame[i] - cb) <= 2 and abs(frame[i+n//4] - cr) <= 2, (x, y)


def main(binary, iq_path, phase_path, pal_path, pal_phase):
    with tempfile.TemporaryDirectory(prefix="odji-y4m-") as tmp:
        root = Path(tmp)
        out = root / "video.y4m"
        short = root / "prefix"

        def run(route, src, *args, ppm=False, error=None, limit=False):
            dest = root / "reference.ppm" if ppm else out
            before = set(root.iterdir())
            options = [] if ppm else ["--y4m"]
            result = subprocess.run(
                [binary, *options, route, src, dest, *args], text=True, capture_output=True,
                preexec_fn=limit_output if limit else None, timeout=15,
            )
            if error:
                assert result.returncode == 1 and error in result.stderr, result
                assert "wrote " not in result.stdout and set(root.iterdir()) == before, result
                return
            assert result.returncode == 0, result
            data = dest.read_bytes()
            dest.unlink()
            assert set(root.iterdir()) == before
            return data, result.stdout

        def video(route, src, fps, count, *args):
            data, stdout = run(route, src, *args)
            stats = dict(p.split("=") for p in stdout.splitlines()[0].split())
            assert stats["frames"] == stats["synced"] == str(count), stats
            assert stats["fps"] == fps and stats["out"] == "640x480", stats
            header = f"YUV4MPEG2 W640 H480 F{fps} Ip A1:1 C420jpeg\n".encode()
            size = 6 + 640 * 480 * 3 // 2
            assert data.startswith(header) and len(data) == len(header) + count * size
            frames = []
            for i in range(len(header), len(data), size):
                assert data[i:i+6] == b"FRAME\n"
                frames.append(data[i+6:i+size])
            return frames

        # AUTO discovers PAL at the first transition. Use the next boundary
        # for the first exported PAL field, and test a short retry separately.
        for route, src, length, fps in (("host16", iq_path, 257280*8, "60000:1001"),
                                        ("ap8", pal_phase, 615424, "50:1")):
            short.write_bytes(src.read_bytes()[:length])
            first, last = video(route, src, fps, 2)
            assert first != last and video(route, short, fps, 1) == [first]
            check_pixels(first, run(route, short, ppm=True)[0])
            check_pixels(last, run(route, src, ppm=True)[0])

        pal = pal_path.read_bytes()
        one_pal = pal[:308224*8]
        short.write_bytes(one_pal)
        retry = video("host16", short, "50:1", 1)
        check_pixels(retry[0], run("host16", short, ppm=True)[0])
        mrc = ("15360000", "mrc")
        combined = video("host16raw", short, "50:1", 1, *mrc)
        check_pixels(combined[0], run("host16raw", short, *mrc, ppm=True)[0])
        short.write_bytes(one_pal + bytes(1500000*8))
        assert video("host16", short, "50:1", 1) == retry
        short.write_bytes(pal[:307200*8])
        run("host16", short, error="no complete synchronized field")

        iq = iq_path.read_bytes()
        high = int(sys.byteorder == "little")
        packed = bytearray(len(iq) // 4)
        packed[::2], packed[1::2] = iq[high::8], iq[high+2::8]
        short.write_bytes(packed)
        frames = video("host8", short, "60000:1001", 2, "15360000")
        check_pixels(frames[-1], run("host8", short, "15360000", ppm=True)[0])
        for mixed in (iq[:2*256256*8] + pal[:615424*8], pal[:3*307200*8] + iq[:513536*8]):
            short.write_bytes(mixed)
            run("host16", short, error="mixed PAL and NTSC")
        run("host16", iq_path, error="cannot write", limit=True)
        out.write_bytes(b"keep")
        run("ap8", phase_path, error="output exists")
        assert out.read_bytes() == b"keep"
        print("Y4M format, frame order and output safety: PASS")


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
