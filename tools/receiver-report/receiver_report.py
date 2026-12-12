"""Build a local HTML report from OpenDJI analog.status snapshots or a matrix CSV."""
import argparse
import csv
from collections import Counter
from html import escape
from pathlib import Path
import re
from statistics import median

STALE_MS = 250
UINT = (0, 2**32 - 1)
LIMITS = dict.fromkeys(("uptime_s", "canvas_hz", "field_hz", "synced_fields",
                        "video_published", "ant_switches"), UINT)
LIMITS.update(video_live=(0, 1), video_sticky=(0, 1), video_age_ms=(-1, 2**31 - 1),
              canvas_age_ms=(-1, 2**31 - 1), max_gap_ms=(0, 2**31 - 1),
              quality0=(-1, 100), quality1=(-1, 100), rx_lane=(-1, 2))
STATES = ("有同步 · 画布未知", "失同步 · 有历史画布", "无同步数据", "信息不足",
          "有同步 · 画布停更", "有同步 · 待首帧", "有同步 · 画布新鲜", "失同步 · 画布未知")
COUNTERS = ("uptime_s", "synced_fields", "video_published", "ant_switches")
DASH = "—"


def parse(text):
    fields = []
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        key, sep, value = line.strip().partition("=")
        if not sep or not key:
            raise ValueError(f"第 {n} 行应为 key=value")
        fields.append((key, value))
    return parse_metrics(fields)


def parse_metrics(fields):
    data = {}
    for key, value in fields:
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
        live = int(0 <= age < STALE_MS)
        if data.setdefault("video_live", live) != live:
            raise ValueError("video_live 与 video_age_ms 不一致")
    if "canvas_age_ms" in data:
        sticky = int(data["canvas_age_ms"] >= 0)
        if data.setdefault("video_sticky", sticky) != sticky:
            raise ValueError("video_sticky 与 canvas_age_ms 不一致")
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
        age = data.get("canvas_age_ms")
        if age is None:
            return 0
        if age == -1:
            return 5
        return 4 if age >= STALE_MS else 6
    if data.get("video_live") == 0:
        if data.get("video_sticky") == 1:
            return 1
        if data.get("video_age_ms", -1) >= STALE_MS and "video_sticky" not in data:
            return 7
        if data.get("video_sticky") == 0 or data.get("video_age_ms") == -1:
            return 2
    return 3


def events(samples):
    """Compare adjacent observations only, keeping counter baselines across missing keys."""
    counters = {}
    seen_sync = False
    prev = {}
    for name, data in samples:
        reset = any(data[k] < counters[k] for k in COUNTERS if k in counters and k in data)
        if ((prev.get("video_age_ms", -1) >= 0 and data.get("video_age_ms") == -1)
                or (prev.get("video_sticky") == 1 and data.get("video_sticky") == 0)):
            reset = True
        if reset:
            seen_sync = False
            counters.clear()
            yield name, "计数回退", "按新会话处理，请核对快照顺序"
        else:
            sync = prev.get("video_live"), data.get("video_live")
            if sync == (1, 0):
                yield name, "掉线", "未再观测到有效同步场"
            elif sync == (0, 1) and seen_sync:
                yield name, "同步恢复", "重新观测到同步场"
            before, now = prev.get("canvas_age_ms", -1), data.get("canvas_age_ms", -1)
            if 0 <= before < STALE_MS <= now and sync[1] == 1:
                yield name, "画布停更", f"仍有同步，画布已 {now} 毫秒未更新"
            elif before >= STALE_MS and 0 <= now < STALE_MS:
                yield name, "画布恢复", f"最近一次发布距快照 {now} 毫秒"
        counters.update({k: data[k] for k in COUNTERS if k in data})
        seen_sync = (seen_sync or data.get("video_live") == 1 or data.get("video_age_ms", -1) >= 0
                     or data.get("synced_fields", 0) > 0 or data.get("video_sticky") == 1)
        prev = data


def demo():
    keys = ("uptime_s canvas_hz field_hz video_published synced_fields "
            "quality0 quality1 rx_lane ant_switches video_age_ms max_gap_ms video_sticky canvas_age_ms")
    rows = [
        (0, 0, 0, 0, 0, -1, -1, -1, 0, -1, 0, 0, -1),
        (1, 23, 46, 23, 46, 82, 54, 0, 0, 9, 54, 1, 20),
        (2, 25, 50, 48, 96, 85, 61, 0, 0, 5, 54, 1, 12),
        (3, 10, 49, 58, 145, 47, 73, 1, 1, 12, 586, 1, 586),
        (4, 0, 28, 58, 173, 22, 18, 1, 1, 430, 1586, 1, 1586),
        (5, 0, 0, 58, 173, 17, 15, 1, 1, 1430, 2586, 1, 2586),
        (6, 19, 38, 77, 211, 78, 39, 0, 2, 15, 2690, 1, 18),
        (7, 25, 50, 102, 261, 81, 45, 0, 2, 6, 2690, 1, 9),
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
.s6{color:#076456;background:#e0f5ed}.s1,.s4,.s7{color:#933210;background:#ffebd7}
.s0,.s2,.s3,.s5{color:#485b70;background:#e9eef7}
span{padding:4px 8px;border-radius:5px}tr:hover{background:#f3f8f8}
meter{width:42px;margin-right:6px;vertical-align:middle}p{margin:6px 0}footer{margin-top:24px}
@media print{main{padding:0}th,td{padding:4px}table{font-size:10px}.box{overflow:visible}}
"""


def render(samples, source):
    live = sum(d.get("video_live") == 1 for _, d in samples)
    missing = sum("canvas_age_ms" not in d for _, d in samples)
    stalled = sum(state(d) == 4 for _, d in samples)
    changes = list(events(samples))
    counts = Counter(kind for _, kind, _ in changes)
    event_rows = "".join(f"<tr><td>{escape(name)}</td><td>{kind}</td><td>{detail}</td></tr>"
                         for name, kind, detail in changes)
    event_table = ('<div class="box" tabindex="0"><table><thead><tr><th>观测快照</th>'
                   f'<th>事件</th><th>说明</th></tr></thead><tbody>{event_rows}</tbody></table></div>'
                   if changes else "<p>未观测到可判定的状态变化。</p>")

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
             ("有同步但画布停更", stalled if missing < len(samples) else DASH, "份快照"),
             ("掉线 / 同步恢复", f'{counts["掉线"]} / {counts["同步恢复"]}', "次观测变化"),
             ("天线切换", samples[-1][1].get("ant_switches", DASH), "末份会话累计次数")]
    summary = "".join(f"<article>{label}<b>{v}</b><small>{unit}</small></article>"
                      for label, v, unit in cards)
    rows = []
    for name, d in samples:
        s = state(d)
        lane = {0: "0", 1: "1", 2: "合并"}.get(d.get("rx_lane"), DASH)
        age = d.get("video_age_ms", -1)
        canvas = d.get("canvas_age_ms", -1)
        cells = [escape(name), d.get("uptime_s", DASH), f'<span class="s{s}">{STATES[s]}</span>',
                 d.get("canvas_hz", DASH), d.get("field_hz", DASH), age if age >= 0 else DASH,
                 canvas if canvas >= 0 else DASH, score(d.get("quality0", -1)),
                 score(d.get("quality1", -1)), lane,
                 d.get("ant_switches", DASH), d.get("video_published", DASH),
                 d.get("synced_fields", DASH)]
        rows.append("<tr>" + "".join(f"<td>{v}</td>" for v in cells) + "</tr>")
    titles = ("快照", "运行 s", "接收状态", "画布 Hz", "场 / 秒", "场龄 ms", "画布龄 ms", "评分 0",
              "评分 1", "通道", "切换", "画布累计", "场累计")
    heads = "".join(f'<th scope="col">{t}</th>' for t in titles)
    return f"""<!doctype html>
<html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenDJI · 接收质量报告</title><style>{STYLE}</style>
<main><header><small>OpenDJI　/　ANALOG RX</small><h1>接收质量报告</h1>
<mark>{escape(source)}</mark>　{len(samples)} 份快照 · 有同步 {live} 份 · 缺画布龄 {missing} 份</header>
<section>{summary}</section>
<h2>观测事件</h2>
<p>仅比较相邻快照。首份快照不计事件，计数回退时分段。快照间隔无法代表停顿时长。</p>
{event_table}
<h2>逐份记录</h2>
<div class="box" tabindex="0"><table><thead><tr>{heads}</tr></thead><tbody>{''.join(rows)}</tbody></table></div>
<footer><h2>如何解读</h2>
<p>场龄和画布龄分别表示距最近同步场和成功发布的时间。达到 {STALE_MS} 毫秒即过期。有同步且画布过期时标为停更。旧快照缺画布龄，无法判断画布是否停更。快照无法确认屏幕是否卡顿。</p>
<p>画布与同步场分别统计成功发布和同步事件。速率按快照取中位数，启动时可能为零。最长间隔含会话历史。累计值可能随接收重置，切换包括自动轮换和通道切换。</p>
<p>双路评分为 0–100 的短窗调制质量估计，不能换算成信噪比。横线表示缺失或无有效读数。快照数量不代表持续时间，无法据此测得端到端延迟。</p></footer></main></html>
"""


def matrix_measurement(row):
    requested = row["route"], row["antenna"]
    reported = row.get("route_status"), row.get("ant_mode")
    if not all(v.strip() for v in requested):
        return "无效", "缺请求配置", {}
    if not all(v and v.strip() for v in reported):
        return "无法确认", "缺回报配置", {}
    if reported != requested or row.get("match") == "no":
        return "错配", "配置或 match 不符", {}
    if row.get("match") != "yes":
        return "无法确认", "缺有效 match", {}
    if not any(row.get(k) for k in ("video_live", "video_age_ms")) or not row.get("canvas_age_ms"):
        return "无法确认", "缺同步依据或画布龄", {}
    try:
        data = parse_metrics((k, v) for k, v in row.items() if v)
    except ValueError as error:
        return "无效", str(error), {}
    return "有效", STATES[state(data)], data


def render_matrix(path):
    counts = Counter()
    records = []
    with path.open(encoding="utf-8-sig", newline="") as file:
        reader = csv.DictReader(file, strict=True)
        keys = reader.fieldnames or []
        if not {"route", "antenna"} <= set(keys) or len(set(keys)) != len(keys) or any(not k.strip() for k in keys):
            raise ValueError("CSV 表头须包含 route、antenna，列名不得空白或重复")
        for row in reader:
            if None in row or None in row.values():
                raise ValueError(f"CSV 第 {reader.line_num} 行列数与表头不符")
            category, reason, d = matrix_measurement(row)
            counts[category] += 1
            counts["停更"] += state(d) == 4
            counts["同步"] += d.get("video_live") == 1
            status = f'<span class="s{state(d)}">{category} · {escape(reason)}</span>'
            cells = [escape(row.get(k) or DASH) for k in ("route", "antenna")]
            cells.extend([reader.line_num, status])
            cells.extend(escape(row.get(k) or DASH) for k in ("route_status", "ant_mode", "latency"))
            cells.extend(d[k] if d.get(k, -1) >= 0 else DASH
                         for k in ("canvas_hz", "field_hz", "video_age_ms", "canvas_age_ms"))
            records.append((row["route"], row["antenna"], reader.line_num,
                            "<tr>" + "".join(f"<td>{v}</td>" for v in cells) + "</tr>"))
    if not records:
        raise ValueError("CSV 没有试验记录")
    rows = "".join(item[-1] for item in sorted(records))
    if not counts["有效"]:
        counts["同步"] = counts["停更"] = DASH
    cards = "".join(f"<article>{label}<b>{counts[label]}</b><small>行</small></article>"
                    for label in ("有效", "同步", "停更", "无法确认", "错配", "无效"))
    titles = ("请求路由", "请求天线", "CSV 行", "判定", "回报路由", "回报天线", "延迟模式",
              "画布 Hz", "场 / 秒", "场龄 ms", "画布龄 ms")
    heads = "".join(f'<th scope="col">{t}</th>' for t in titles)
    return f"""<!doctype html>
<html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenDJI · 接收试验对比</title><style>{STYLE}</style>
<main><header><small>OpenDJI　/　ANALOG RX</small><h1>接收试验对比</h1>
<mark>{escape(path.name)}</mark>　共 {len(records)} 行 · 按请求路由和天线排列</header>
<section>{cards}</section>
<p>同步仅统计有效行，停更为其中仍有同步、画布龄达到 {STALE_MS} 毫秒的行。每行是独立观测，不跨行推断事件或排名。</p>
<h2>逐行观测</h2>
<div class="box" tabindex="0"><table><thead><tr>{heads}</tr></thead><tbody>{rows}</tbody></table></div>
<footer><h2>判定依据</h2>
<p>有效行要求回报配置与请求一致、match=yes、同步状态和画布龄可判定。缺少依据、配置错配或读数无效的行不展示速率和龄值。</p>
<p>场龄和画布龄分别从最近同步场和画布发布算起。横线表示缺失、尚未观测或未纳入。速率来自各自的统计窗口，不能代替龄值。延迟模式不能证明端到端延迟。</p>
</footer></main></html>
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--demo", action="store_true", help="使用内置合成快照")
    inputs.add_argument("--input", type=Path, help="单个快照或包含 *.status 的目录")
    inputs.add_argument("--matrix", type=Path, help="已保存的 analog_matrix.sh CSV")
    parser.add_argument("--order", choices=("name", "mtime"), default="name")
    parser.add_argument("-o", "--output", type=Path, required=True, help="新建 HTML 文件")
    args = parser.parse_args()
    try:
        if args.matrix:
            report = render_matrix(args.matrix)
        elif args.demo:
            report = render(demo(), "合成示例 · 非设备实测")
        else:
            samples = read_samples(args.input, args.order)
            order = "文件名" if args.order == "name" else "修改时间"
            label = f"本地快照 · 按{order}升序" if args.input.is_dir() else "本地快照 · 单文件"
            report = render(samples, label)
        with args.output.open("x", encoding="utf-8") as file:
            file.write(report)
    except (ValueError, OSError, csv.Error) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
