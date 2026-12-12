"""按指定时长记录本机 analog.status 的变化，并生成离线接收时间线。"""
import argparse
import os
from pathlib import Path
import stat
import time

import receiver_report as report

MAX_BYTES = 65536
MAX_POLLS = 36000
SOURCE_TIMEOUT_NS = 2_000_000_000


def observe(path, now_ns):
    """Sample a regular file. A new inode on the next poll is normal."""
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError("状态源必须是普通文件")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        before = os.fstat(fd)
        if not stat.S_ISREG(before.st_mode) or before.st_size > MAX_BYTES:
            raise ValueError("状态源类型或大小无效")
        raw = stream.read(MAX_BYTES + 1)
        after = os.fstat(fd)
    if (len(raw) != before.st_size or after.st_size != before.st_size
            or before.st_mtime_ns != after.st_mtime_ns):
        raise ValueError("读取时文件有变化")
    data = report.parse(raw.decode("utf-8-sig"))
    if "capture_ms" in data or "source_issue" in data:
        raise ValueError("请指定原始状态文件")
    age = now_ns - after.st_mtime_ns
    if age < -SOURCE_TIMEOUT_NS:
        raise ValueError("文件修改时间超前")
    if age > SOURCE_TIMEOUT_NS:
        data = {"source_issue": 3}
    return data, (after.st_dev, after.st_ino, after.st_mtime_ns, after.st_ctime_ns)


def record(source, dest, seconds, interval_ms, *, clock=time.monotonic_ns,
           wall=time.time_ns, sleep=time.sleep):
    """Run in the foreground. Skip missed ticks, with no catch-up bursts."""
    if not hasattr(os, "O_NOFOLLOW") or not hasattr(os, "O_NONBLOCK"):
        raise ValueError("本机记录需要支持 O_NOFOLLOW 和 O_NONBLOCK 的系统")
    if not 50 <= interval_ms <= 2000 or not 1 <= seconds <= 86400:
        raise ValueError("时长须为 1 到 86400 秒，间隔须为 50 到 2000 毫秒")
    if seconds * 1000 > interval_ms * MAX_POLLS:
        raise ValueError("单次最多轮询 36000 次，请缩短时长或增大间隔")
    if os.path.realpath(source) == os.path.realpath(dest):
        raise ValueError("输入路径和输出目录不能相同")
    dest.mkdir(mode=0o700)
    start = clock()
    end = start + seconds * 1_000_000_000
    step = interval_ms * 1_000_000
    due = start
    previous = None
    last_version = None
    changed_at = start
    while True:
        now = clock()
        if now >= end:
            break
        if now < due:
            sleep((min(due, end) - now) / 1e9)
            continue
        elapsed = (now - start) // 1_000_000
        try:
            data, version = observe(source, wall())
            if version != last_version:
                last_version, changed_at = version, now
            elif now - changed_at > SOURCE_TIMEOUT_NS:
                # A backwards wall-clock adjustment must not keep an old
                # snapshot fresh in the absence of further file updates.
                data = {"source_issue": 3}
        except FileNotFoundError:
            data = {"source_issue": 1}
        except (ValueError, OSError):
            data = {"source_issue": 2}
        if data != previous:
            # Persist only the report's validated numeric fields. Never copy
            # names, free text or unknown fields from the source.
            with (dest / f"{elapsed:08d}.status").open("x", encoding="utf-8") as f:
                f.write(f"capture_ms={elapsed}\n")
                for key, value in data.items():
                    f.write(f"{key}={value}\n")
            previous = data
        due = start + ((clock() - start) // step + 1) * step


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("source", type=Path, help="本机持续更新的状态文件")
    ap.add_argument("dest", type=Path, help="新的记录目录")
    ap.add_argument("--seconds", type=int, required=True)
    ap.add_argument("--interval-ms", type=int, default=200)
    args = ap.parse_args()
    try:
        record(args.source, args.dest, args.seconds, args.interval_ms)
        samples = report.read_samples(args.dest, "name")
        path = args.dest / "report.html"
        with path.open("x", encoding="utf-8") as f:
            f.write(report.render(samples, "本机定时采样"))
        count = sum("source_issue" not in data for _, data in samples)
        print(f"已保存 {count} 份有效快照，报告位于 {path}")
        if not count:
            ap.exit(1, "没有读到有效状态，请检查文件路径及更新时间。\n")
    except (OSError, ValueError) as exc:
        ap.error(str(exc))


if __name__ == "__main__":
    main()
