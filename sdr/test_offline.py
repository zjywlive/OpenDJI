"""Host-only regression checks using the NTSC and PAL dumps from test_fm_cvbs."""
import os
from pathlib import Path
import resource
import signal
import subprocess
import sys
import tempfile


def limit_output():
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024))


def main(binary, iq_path, phase_path, pal_path=None):
    with tempfile.TemporaryDirectory(prefix="odji-offline-") as tmp:
        root = Path(tmp)
        out = root / "frame.ppm"

        def run(route, src, *options, code=0, dest=out, limit=False, height=240):
            result = subprocess.run(
                [binary, route, src, dest, *options], text=True, capture_output=True,
                preexec_fn=limit_output if limit else None, timeout=15,
            )
            assert result.returncode == code, (result.args, result)
            if code:
                assert "wrote " not in result.stdout and result.stderr, result
                if dest == out:
                    assert not out.exists(), result
                return
            frame = out.read_bytes()
            out.unlink()
            header = f"P6\n640 {height}\n255\n".encode()
            assert frame.startswith(header) and len(frame) == len(header) + 640 * height * 3
            assert len(set(frame[len(header):])) > 32
            stats = dict(p.split("=") for p in result.stdout.splitlines()[0].split())
            assert stats["route"] == route and stats["rate"] == "15360000"
            assert stats["color"] == "1" and stats["out"] == f"640x{height}"
            return frame, stats

        iq = iq_path.read_bytes()
        assert len(iq) == phase_path.stat().st_size * 8
        frame, stats = run("host16", iq_path)
        assert stats["fields"] == "2" and stats["vsync"] == "3"
        if pal_path:
            _, pal = run("host16", pal_path, height=288)
            assert pal["synced"] == "3"
        # Move the active lane to word 1. Byte slices preserve native endian.
        shifted = root / "shifted.iq"
        shifted.write_bytes(bytes(4) + iq[:-4])
        assert run("host16", shifted, "15360000", "1") == (frame, stats)
        assert run("host16raw", shifted, "15360000", "1")[0] == frame
        high = 1 if sys.byteorder == "little" else 0
        iq8 = bytearray(len(iq) // 4)
        iq8[::2], iq8[1::2] = iq[high::8], iq[high+2::8]
        packed = root / "packed.iq8"
        packed.write_bytes(iq8)
        for route, src in (("ap8", phase_path), ("host8", packed)):
            _, observed = run(route, src, "15360000")
            assert observed["fields"] == "2" and observed["vsync"] == "3"
        # An incomplete trailing field must not replace the last valid one.
        tailed = root / "tailed.s8"
        phase = phase_path.read_bytes()
        tailed.write_bytes(phase[:560000])
        reference, first_stats = run("ap8", tailed)
        assert first_stats["synced"] == "2"
        tailed.write_bytes(phase[:560000] + bytes(130000))
        assert run("ap8", tailed)[0] == reference

        # Both windows have one active lane, switched exactly on the MRC boundary.
        # Re-estimating the weights must reproduce a single-lane recording.
        long = root / "long.iq"
        long.write_bytes(iq * 2)
        expected = run("host16", long, "15360000", "mrc")
        assert expected[1]["fields"] == "5" and expected[1]["vsync"] == "6"
        boundary = 1048576 * 8
        with long.open("r+b") as stream:
            stream.seek(boundary)
            stream.write(bytes(4) + (iq * 2)[boundary:-4])
        assert run("host16", long, "15360000", "mrc") == expected

        for rate in ("", "0", "-1", " 15360000", "15360000x", "32000001",
                     "4294967296", "99999999999999999999999"):
            run("host16", iq_path, rate, code=2)
        for route in ("raw", "unknown", "0x", "9" * 80):
            run(route, iq_path, code=2)
        for route, args in (("host16", ["2"]), ("host16", ["0", "1"]),
                            ("host8", ["1"]), ("ap8", ["mrc"])):
            run(route, iq_path, "15360000", *args, code=2)
        fifo = root / "pipe"
        os.mkfifo(fifo)
        run("ap8", fifo, code=1)
        bad = root / "bad"
        run("host16", bad, code=1)
        for route, width in (("host16", 8), ("host8", 2), ("ap8", 1)):
            bad.write_bytes(bytes(width * 100))
            run(route, bad, code=1)
            bad.write_bytes(bytes(width * 600000))
            run(route, bad, code=1)
        bad.write_bytes(b"")
        run("ap8", bad, code=1)
        for route, width in (("host16", 8), ("host8", 2)):
            bad.write_bytes(bytes(65536 * width + width - 1))
            run(route, bad, code=1)
        original = packed.read_bytes()
        alias = root / "alias"
        alias.symlink_to(packed)
        hard = root / "hard"
        os.link(packed, hard)
        existing = root / "existing"
        existing.write_bytes(b"keep")
        dangling = root / "dangling"
        dangling.symlink_to(out)
        for dest in (packed, alias, hard, existing, dangling):
            run("host8", packed, "15360000", dest=dest, code=1)
        assert packed.read_bytes() == alias.read_bytes() == hard.read_bytes() == original
        assert alias.is_symlink() and dangling.is_symlink() and not out.exists()
        assert existing.read_bytes() == b"keep"
        before = set(root.iterdir())
        run("ap8", phase_path, code=1, limit=True)
        assert set(root.iterdir()) == before
        print("Offline replay, MRC windows and output safety: PASS")


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
