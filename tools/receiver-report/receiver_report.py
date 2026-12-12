"""Build a local HTML report from OpenDJI analog.status snapshots."""
import argparse
from collections import Counter
from html import escape
from pathlib import Path
import re
from statistics import median

UINT = (0, 2**32 - 1)
LIMITS = dict.fromkeys(("uptime_s", "canvas_hz", "field_hz", "synced_fields",
                        "video_published", "ant_switches"), UINT)
LIMITS.update(video_live=(0, 1), video_sticky=(0, 1), video_age_ms=(-1, 2**31 - 1),
              max_gap_ms=(0, 2**31 - 1), quality0=(-1, 100), quality1=(-1, 100),
              rx_lane=(-1, 2))
STATES = ("有同步", "疑似冻结", "无同步数据", "信息不足")
DASH = "—"


def parse(text):
    data = {}
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        key, sep, value = line.strip().partition("=")
        if not sep or not key:
            raise ValueError(f"第 {n} 行应为 key=value")
        if key not in LIMITS:
            continue
        if key in data:
            raise ValueError(f"重复字段 {key}")
        lo, hi = LIMITS[key]
        if not re.fullmatch(r"-?[0-9]{1,10}", value) or not lo <= int(value) <= hi:
            raise ValueError(f"{key} 应为 {lo} 到 {hi} 的整数")
        data[key] = int(value)
    if not data.keys() - {"uptime_s"}:
        raise ValueError("没有可识别的接收指标，请检查快照版本")
    age = data.get("video_age_ms")
    if age is not None:
        live = int(0 <= age < 250)
        if data.setdefault("video_live", live) != live:
            raise ValueError("video_live 与 video_age_ms 不一致")
    return data


def read_samples(path, order):
    if path.is_dir():
        files = sorted(p for p in path.glob("*.status") if p.is_file())
        if order == "mtime":
            files.sort(key=lambda p: p.stat().st_mtime_ns)
        if not files:
            raise ValueError("目录中没有 *.status 文件")
    elif path.is_file():
        files = [path]
    else:
        raise ValueError(f"找不到可读快照或目录 {path}")
    samples = []
    for file in files:
        try:
            samples.append((file.name, parse(file.read_text(encoding="utf-8-sig"))))
        except ValueError as error:
            raise ValueError(f"{file.name} · {error}") from error
    return samples


def state(data):
    if data.get("video_live") == 1:
        return 0
    if data.get("video_live") == 0:
        if data.get("video_sticky") == 1:
            return 1
        if data.get("video_sticky") == 0 or data.get("video_age_ms") == -1:
            return 2
    return 3


def demo():
    keys = ("uptime_s canvas_hz field_hz video_published synced_fields "
            "quality0 quality1 rx_lane ant_switches video_age_ms max_gap_ms video_sticky")
    rows = [
        (0, 0, 0, 0, 0, -1, -1, -1, 0, -1, 0, 0),
        (1, 23, 46, 23, 46, 82, 54, 0, 0, 9, 54, 1),
        (2, 25, 50, 48, 96, 85, 61, 0, 0, 5, 54, 1),
        (3, 24, 49, 72, 145, 47, 73, 1, 1, 12, 65, 1),
        (4, 14, 28, 86, 173, 22, 18, 1, 1, 430, 451, 1),
        (5, 0, 0, 86, 173, 17, 15, 1, 1, 1430, 1451, 1),
        (6, 19, 38, 105, 211, 78, 39, 0, 2, 15, 1690, 1),
        (7, 25, 50, 130, 261, 81, 45, 0, 2, 6, 1690, 1),
    ]
    return [(f"示例-{i:02}.status", parse("\n".join(f"{k}={v}" for k, v in zip(keys.split(), row))))
            for i, row in enumerate(rows, 1)]


STYLE = """
*{box-sizing:border-box}body{margin:0;background:#f4f6f8;color:#172b38;
font:15px/1.65 system-ui,sans-serif;font-variant-numeric:tabular-nums}
main{max-width:1180px;padding:32px 4%;margin:auto}
header{border-top:4px solid #11675f;padding-top:16px}
small,p,th{color:#506372}h1{font-size:30px;margin:6px 0}h2{font-size:18px;margin:26px 0 10px}
mark{display:inline-block;background:#ffebbb;color:#7a420b;padding:3px 10px;border-radius:5px}
section{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px;margin:20px 0}
article,.box{background:white;border:1px solid #dbe3e7;border-radius:10px}
article{padding:14px}b{display:block;font-size:25px;line-height:1.35}
.box{overflow:auto}table{border-collapse:collapse;width:100%;white-space:nowrap;font-size:14px}
th,td{padding:10px 12px;border-bottom:1px solid #edf0f3;text-align:right}
th{font-weight:500;background:#e9eff2}td:first-child,th:first-child{text-align:left}
.s0{color:#076456;background:#e0f5ed}.s1{color:#933210;background:#ffebd7}
.s2,.s3{color:#485b70;background:#e9eef7}
span{padding:4px 8px;border-radius:5px}tr:hover{background:#f3f8f8}
meter{width:42px;margin-right:6px;vertical-align:middle}p{margin:6px 0}footer{margin-top:24px}
@media print{main{padding:0}th,td{padding:4px}table{font-size:10px}.box{overflow:visible}}
"""


def render(samples, source):
    states = Counter(state(d) for _, d in samples)

    def midpoint(key):
        values = [d[key] for _, d in samples if key in d]
        return f"{median(values):g}" if values else DASH

    def score(value):
        if value < 0:
            return DASH
        return f'<meter min="0" max="100" value="{value}"></meter>{value}'

    gap = max((d["max_gap_ms"] for _, d in samples if "max_gap_ms" in d), default=DASH)
    cards = [("画布更新中位数", midpoint("canvas_hz"), "Hz"),
             ("同步场中位数", midpoint("field_hz"), "场 / 秒"),
             ("最长画布间隔", gap, "毫秒 · 会话记录"),
             ("疑似冻结", states[1], "份快照"),
             ("无同步数据", states[2], "份快照"),
             ("天线切换", samples[-1][1].get("ant_switches", DASH), "末份会话累计次数")]
    summary = "".join(f"<article>{label}<b>{v}</b><small>{unit}</small></article>"
                      for label, v, unit in cards)
    rows = []
    for name, d in samples:
        s = state(d)
        lane = {0: "0", 1: "1", 2: "合并"}.get(d.get("rx_lane"), DASH)
        age = d.get("video_age_ms", -1)
        cells = [escape(name), d.get("uptime_s", DASH), f'<span class="s{s}">{STATES[s]}</span>',
                 d.get("canvas_hz", DASH), d.get("field_hz", DASH), age if age >= 0 else DASH,
                 score(d.get("quality0", -1)), score(d.get("quality1", -1)), lane,
                 d.get("ant_switches", DASH), d.get("video_published", DASH),
                 d.get("synced_fields", DASH)]
        rows.append("<tr>" + "".join(f"<td>{v}</td>" for v in cells) + "</tr>")
    titles = ("快照", "运行 s", "接收状态", "画布 Hz", "场 / 秒", "场龄 ms", "评分 0",
              "评分 1", "通道", "切换", "画布累计", "场累计")
    heads = "".join(f'<th scope="col">{t}</th>' for t in titles)
    return f"""<!doctype html>
<html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenDJI · 接收质量报告</title><style>{STYLE}</style>
<main><header><small>OpenDJI　/　ANALOG RX</small><h1>接收质量报告</h1>
<mark>{escape(source)}</mark>　{len(samples)} 份快照 · 有同步 {states[0]} 份 · 信息不足 {states[3]} 份</header>
<section>{summary}</section>
<h2>逐份记录</h2>
<div class="box" tabindex="0"><table><thead><tr>{heads}</tr></thead><tbody>{''.join(rows)}</tbody></table></div>
<footer><h2>如何解读</h2>
<p>场龄指最近同步场距快照的时间。小于 250 毫秒为有同步。失同步且曾发布画布时标为疑似冻结，未发布时标为无同步数据。快照无法确认屏幕是否卡顿。</p>
<p>画布与同步场分别统计成功发布和同步事件。速率按快照取中位数，启动时可能为零。最长间隔含会话历史。累计值可能随接收重置，切换包括自动轮换和通道切换。</p>
<p>双路评分为 0–100 的短窗调制质量估计，不能换算成信噪比。横线表示缺失或无有效读数。快照数量不代表持续时间，无法据此测得端到端延迟。</p></footer></main></html>
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--demo", action="store_true", help="使用内置合成快照")
    inputs.add_argument("--input", type=Path, help="单个快照或包含 *.status 的目录")
    parser.add_argument("--order", choices=("name", "mtime"), default="name")
    parser.add_argument("-o", "--output", type=Path, required=True, help="新建 HTML 文件")
    args = parser.parse_args()
    try:
        if args.demo:
            samples, label = demo(), "合成示例 · 非设备实测"
        else:
            samples = read_samples(args.input, args.order)
            order = "文件名" if args.order == "name" else "修改时间"
            label = f"本地快照 · 按{order}升序" if args.input.is_dir() else "本地快照 · 单文件"
        report = render(samples, label)
        with args.output.open("x", encoding="utf-8") as file:
            file.write(report)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
