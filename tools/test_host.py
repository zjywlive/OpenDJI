"""Run selected offline host checks from any working directory."""
from importlib.util import find_spec
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory(prefix="odji host ") as tmp:
        env = dict(os.environ, TMPDIR=tmp, PYTHONDONTWRITEBYTECODE="1")
        # Some existing tests rely on Python assertions.
        env.pop("PYTHONOPTIMIZE", None)
        checks = [
            ("receiver", ["sh", "sdr/test_receiver.sh"]),
            ("video", ["make", "-C", "extras/analg3n", f"OUT={tmp}/build", "test"]),
        ]
        for suite in ("receiver-report", "backup-audit", "safe-restore"):
            checks.append((suite, [sys.executable, "-m", "unittest", "discover", "-s", f"tools/{suite}"]))
        checks.append(("restore selftest", [sys.executable, "tools/safe-restore/safe_restore.py", "selftest"]))

        if not shutil.which("ffmpeg"):
            print("SKIP AVI decoding (missing ffmpeg)")
        if find_spec("numpy") is None:
            print("SKIP latency (missing NumPy)")
        else:
            if not (shutil.which("ffmpeg") and shutil.which("ffprobe")):
                print("SKIP latency video integration (requires ffmpeg and ffprobe)")
            checks.append(("latency", [sys.executable, "extras/analg3n/tools/test_latency.py"]))

        failed = []
        for name, command in checks:
            print(f"RUN {name}", flush=True)
            try:
                subprocess.run(command, cwd=ROOT, env=env, check=True)
            except (OSError, subprocess.CalledProcessError) as error:
                failed.append(name)
                print(f"FAIL {name} ({error})", flush=True)
            else:
                print(f"PASS {name}", flush=True)
        print(f"{len(checks) - len(failed)}/{len(checks)} suites passed")
        return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main())
