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


def main(binary, iq_path, phase_path, pal_path=None, pal_phase=None):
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
            pal_iq = pal_path.read_bytes()
            short = root / "short-pal.iq"
            # End just after the second vertical pulse. On the first pass
            # AUTO can only discover PAL, having drawn 240 NTSC rows.
            one_pal = pal_iq[:(307200 + 1024) * 8]
            short.write_bytes(one_pal)
            high = 1 if sys.byteorder == "little" else 0
            slim = root / "short-pal.iq8"
            data = bytearray(len(one_pal) // 4)
            data[::2], data[1::2] = one_pal[high::8], one_pal[high+2::8]
            slim.write_bytes(data)
            cases = [("host16", short, []), ("host16raw", short, ["mrc"]), ("host8", slim, [])]
            if pal_phase:
                phase_short = root / "short-pal.s8"
                phase_short.write_bytes(pal_phase.read_bytes()[:len(one_pal) // 8])
                cases.append(("ap8", phase_short, []))
            for route, src, args in cases:
                image, single = run(route, src, "15360000", *args, height=288)
                assert single["synced"] == "1" and single["vsync"] == "2"
                if route == "host16":
                    first_pal = image
                # The synthetic checkerboard in the last 48 rows must be
                # visible. Merely reporting a 288-line PPM is insufficient.
                row = image.split(b"\n", 3)[3][254*640*3:255*640*3]
                patch = row[480*3:608*3:3]
                assert max(patch) - min(patch) > 120, (route, "missing PAL patch")
            short.write_bytes(pal_iq[:307200 * 8])
            run("host16", short, code=1)
            # The envelope can produce an apparent sync edge at sample zero
            # when we start in active video. It must not make a partial field
            # look like NTSC or hide the following complete PAL field.
            for start in (50000, 300000):
                short.write_bytes(one_pal[8*start:])
                run("host16", short, code=1)
                short.write_bytes(pal_iq[8*start:8*(614400+1024)])
                recovered, _ = run("host16", short, height=288)
                assert len(set(recovered[-48*640*3:])) > 32
            # The last usable field is independent of an unsynchronized
            # trailer and survives a second change of standard.
            for tail in (bytes(8*613377), bytes(8*1500000)):
                short.write_bytes(one_pal + tail)
                assert run("host16", short, height=288)[0] == first_pal
            short.write_bytes(pal_iq[:307200*8] + iq[:257280*8])
            assert run("host16", short, height=288)[1]["synced"] == "1"
            pal_frame, pal = run("host16", pal_path, height=288)
            assert pal["synced"] == "2" and pal["vsync"] == "4"
            # A final transition field is still laid out for the previous
            # standard. Keep the last good image until the next full field.
            switch = root / "switch.iq"
            switch.write_bytes(iq[:2*256256*8] + one_pal)
            assert run("host16", switch)[0] == frame
            switch.write_bytes(iq[:2*256256*8] + pal_iq[:(2*307200+1024)*8])
            assert run("host16", switch, height=288)[1]["synced"] == "3"
            switch.write_bytes(pal_iq[:3*307200*8] + iq[:(256256+1024)*8])
            assert run("host16", switch, height=288)[0] == pal_frame
            switch.write_bytes(pal_iq[:3*307200*8] + iq[:(2*256256+1024)*8])
            assert run("host16", switch)[1]["synced"] == "3"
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
