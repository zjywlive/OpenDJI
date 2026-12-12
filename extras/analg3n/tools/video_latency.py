#!/usr/bin/env python3
"""Glass-to-glass latency from a phone slow-mo clip of the PC test screen + goggle eyepiece.

PC reference: header border colour (green = state A / WHITE, magenta = state B / BLACK), read from the
top of the frame. Goggles: the eyepiece region, either its brightness (full-screen flash test) or its
first principal component (bars test, where the bars swap but the overall brightness doesn't).

  python3 tools/video_latency.py out.html full:~/Downloads/a.mp4 bars:~/Downloads/b.mp4

Region knobs are in 270x480 (portrait, downscaled) pixels and fit the 2026-12-11 recordings; re-aim
them if the phone is held differently (--lens x0,x1,y0,y1  --pc-rows N).
"""
import argparse, json, os, subprocess, sys
from pathlib import Path
from html import escape
from fractions import Fraction
import numpy as np

W, H = 270, 480

BLOCK_FRAMES = 8


def _ffmpeg_env():
    # Even read-only probes can overwrite the file named by FFREPORT.
    env = os.environ.copy()
    env.pop('FFREPORT', None)
    return env


def timestamps(path):
    env = _ffmpeg_env()
    pts = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries', 'frame=pts_time',
                          '-of', 'csv=p=0', path], env=env, capture_output=True, text=True, check=True).stdout
    try:
        t = np.array([float(l.strip(',')) for l in pts.split() if l.strip(',')])
    except ValueError as exc:
        raise ValueError("invalid frame timestamps") from exc
    # slow-motion clips play back slower than they were shot (Samsung: com.android.capture.fps=240 in a 30 fps
    # stream): scale the timestamps back to real time
    tags = subprocess.run(['ffprobe', '-v', 'error', '-show_entries', 'format_tags=com.android.capture.fps:stream=r_frame_rate',
                           '-select_streams', 'v:0', '-of', 'default=nw=1:nk=1', path],
                          env=env, capture_output=True, text=True, check=True).stdout.split()
    try:
        play = float(Fraction(next((x for x in tags if '/' in x), '0')))
    except ZeroDivisionError:  # unknown frame rate reported as 0/0
        play = 0.0
    cap = next((float(x) for x in tags if '/' not in x), 0.0)
    if cap > play > 0:
        print(f"slow motion: shot at {cap:.0f} fps, plays at {play:.0f} fps -> timestamps x{play / cap:.4f}", file=sys.stderr)
        t = t * (play / cap)
    return t


def read_signals(stream, count, mode, lens_box, pc_box):
    px0, px1, py0, py1 = pc_box
    x0, x1, y0, y1 = lens_box
    pixels = (x1 - x0) * (y1 - y0)
    pc = np.empty(count, np.float32)
    lens = np.empty(count if mode == 'full' else (count, pixels), np.float32)
    block = np.empty((min(count, BLOCK_FRAMES), H, W, 3), np.uint8)
    for start in range(0, count, BLOCK_FRAMES):
        v = block[:count - start]
        pending = memoryview(v).cast('B')
        while pending:
            n = stream.readinto(pending)
            if not n:
                raise ValueError("incomplete RGB frame or fewer frames than timestamps")
            pending = pending[n:]
        dest = slice(start, start + len(v))
        top = v[:, py0:py1, px0:px1].astype(np.float32)
        pc[dest] = (top[..., 1] - (top[..., 0] + top[..., 2]) / 2).mean((1, 2))
        roi = v[:, y0:y1, x0:x1].astype(np.float32).mean(3).reshape(len(v), -1)
        if mode == 'full':
            # Keep ceil(6%) and the original ascending float32 summation order.
            first = -pixels * 6 // 100
            roi.partition(first, axis=1)
            brightest = roi[:, first:]
            brightest.sort(axis=1)
            lens[dest] = brightest.mean(1)
        else:
            lens[dest] = roi
    if stream.read(1):
        raise ValueError("extra RGB data beyond frame timestamps")
    return pc, lens


def decode(path, mode, lens_box, pc_box):
    t = timestamps(path)
    if len(t) < 2 or not np.isfinite(t).all() or not (np.diff(t) > 0).all():
        raise ValueError("need at least two frames with finite, increasing timestamps")
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-i', path, '-map', '0:v:0',
           '-vf', f'scale={W}:{H}', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-fps_mode', 'passthrough', '-']
    with subprocess.Popen(cmd, env=_ffmpeg_env(), stdout=subprocess.PIPE) as proc:
        try:
            pc, lens = read_signals(proc.stdout, len(t), mode, lens_box, pc_box)
            if proc.wait():
                raise subprocess.CalledProcessError(proc.returncode, cmd)
        finally:
            if proc.poll() is None:
                proc.kill()  # Popen.__exit__ closes the pipe and reaps the child.
    return pc, lens, t

def norm(s, w=40):
    # rolling 3/97 percentile over +-w frames (~0.33 s at 120 fps, several switches): camera auto-exposure drifts a lot
    from numpy.lib.stride_tricks import sliding_window_view as sw
    win = sw(np.pad(s, w, mode='edge'), 2 * w + 1)
    lo, hi = np.percentile(win, 3, axis=1), np.percentile(win, 97, axis=1)
    return (s - lo) / np.maximum(hi - lo, 1e-9)

def edges(s, t, lo=0.3, hi=0.7):
    """Hysteresis state changes -> [(time of 0.5 crossing, new state)]."""
    st, out = None, []
    for i, x in enumerate(s):
        new = 1 if x > hi else 0 if x < lo else st
        if st is not None and new != st:
            j = i
            while j > 0 and (s[j - 1] > 0.5) == (new == 1): j -= 1
            a, b = s[j - 1], s[j]
            out.append((t[j - 1] + ((0.5 - a) / (b - a) if b != a else 0) * (t[j] - t[j - 1]), new))
        st = new
    return out

def crossing(s, t, tc, new, f, reach=15):
    """Time the old->new swing passes fraction f, searched outward from tc; nan if not within reach frames."""
    y = s if new == 1 else 1 - s
    j = int(np.searchsorted(t, tc)); k = min(j, len(y) - 1)
    lo, hi = max(j - reach, 1), min(j + reach, len(y) - 1)
    if y[k] >= f:
        while k > lo and y[k - 1] >= f: k -= 1
    else:
        while k < hi and y[k] < f: k += 1
    if k in (lo, hi): return np.nan
    a, b = y[k - 1], y[k]
    return t[k - 1] + ((f - a) / (b - a) if b != a else 0) * (t[k] - t[k - 1])

def measure(path, mode, lens_box, pc_rows, pc_box=None):
    pc, lens, t = decode(os.path.expanduser(path), mode, lens_box, pc_box or (0, W, 0, pc_rows))
    t = t - t[0]
    if mode == 'bars':  # brightness barely changes, the pattern does -> 1st principal component
        X = lens.astype(np.float64); X -= X.mean(0)
        with np.errstate(all="ignore"):  # macOS Accelerate matmul raises spurious FP warnings
            lens = X @ np.linalg.svd(X, full_matrices=False)[2][0]
    w = min(len(t), max(1, round(0.33 / np.median(np.diff(t)))))  # +/-0.33 s, bounded by clip length
    pce, ls = edges(norm(pc, w), t), norm(lens, w)
    if len(pce) < 2:
        raise ValueError("too few PC switches, check the reference region and clip length")
    le = edges(ls, t)
    if not le:
        raise ValueError("no lens switches, check the lens region")
    corr = xcorr_lag(pce, ls, t, mode)
    lag = 'unavailable' if corr is None else '%.0f ms, corr %+.2f' % corr
    print(f"{mode:4} cross-correlation: lag {lag}"
          f" (PC toggles every {np.median(np.diff([e for e, _ in pce])) * 1e3:.0f} ms)", file=sys.stderr)
    if mode == 'full':
        return pair(pce, le, ls, t, False), len(pce), None
    # bars: which lens pattern is which PC state is unknown (PCA sign is arbitrary): try both, keep the
    # lower one (with a 125 ms toggle the other is ~125 ms later; check it against the full-screen test)
    a, b = pair(pce, le, ls, t, False), pair(pce, le, ls, t, True)
    if not a or not b:
        return a or b, len(pce), None
    ma, mb = (stats(r['mid'] for r in x)['med'] for x in (a, b))
    return (a, len(pce), mb) if ma < mb else (b, len(pce), ma)

def xcorr_lag(pce, ls, t, mode):
    """Lag (ms) at which the eyepiece best matches the PC state, and that correlation. Robust when the
    PC toggles faster than the latency (pairing each edge with the next lens edge then picks the wrong
    switch); the random toggle intervals make the peak unique. Bars: the lens sign is unknown, so the
    best |corr| below one toggle period wins (the other sign sits one period later)."""
    st = np.zeros_like(t)
    for te, s in pce: st[t >= te] = s
    ok = (t > pce[0][0] + 0.01) & (t < t[-1] - 0.3)
    if not ok.any() or np.ptp(st[ok]) == 0:
        return None
    a = st[ok] - st[ok].mean()
    lags = np.arange(0.0, 0.3, 0.001)
    if mode == 'bars':
        period = np.median(np.diff([e for e, _ in pce]))
        lags = lags[lags < period]
    r = np.full(len(lags), np.nan)
    for i, lag in enumerate(lags):
        y = np.interp(t[ok] + lag, t, ls)
        y -= y.mean()
        denom = np.sqrt(np.dot(a, a) * np.dot(y, y))
        if denom:
            r[i] = np.dot(a, y) / denom
    if not np.isfinite(r).any():
        return None
    i = np.nanargmax(r if mode == 'full' else np.abs(r))
    return lags[i] * 1e3, float(r[i])

def pair(pce, le, ls, t, flip):
    # A dropped edge must not cause a later lens transition to be reused.
    # Consume both sequences in time order, preferring the latest compatible
    # reference. A cyclic pattern can still have more than one plausible lag.
    rows = []
    first = end = 0
    for tl, sl in le:
        while end < len(pce) and pce[end][0] < tl:
            end += 1
        idx = end - 1
        while idx >= first and pce[idx][1] != (sl ^ int(flip)):
            idx -= 1
        if idx < first or tl - pce[idx][0] >= 0.3:
            continue
        tp, sp = pce[idx]
        first = idx + 1
        on, mid, done = (crossing(ls, t, tl, sl, f) for f in (0.2, 0.5, 0.8))
        if np.isfinite(mid) and 0 < mid - tp < 0.3:
            rows.append(dict(t=tp, to=int(sp), onset=(on - tp) * 1e3 if np.isfinite(on) else None,
                             mid=(mid - tp) * 1e3, settled=(done - tp) * 1e3 if np.isfinite(done) else None))
    return rows

def stats(xs):
    xs = np.array([x for x in xs if x is not None and np.isfinite(x)])
    if not len(xs):
        return dict(n=0, med=None, lo=None, hi=None)
    return dict(n=len(xs), med=float(np.median(xs)), lo=float(xs.min()), hi=float(xs.max()))

def display(ms):
    return 'n/a' if ms is None else f'{ms:.0f}'

def html(clips):
    A, B = '#2a78d6', '#e0762b'
    pw, ph, ml, mt = 820, 260, 56, 30
    out = []
    for c in clips:
        rows, tmax = c['rows'], max(r['t'] for r in c['rows']) + 0.2
        values = [r[k] for r in rows for k in ('onset', 'mid', 'settled') if r[k] is not None]
        ymin = min(0, int(np.floor(min(values) / 20)) * 20)
        ymax = max(120, int(np.ceil(max(values) / 20)) * 20)
        tick = max(20, ((ymax - ymin + 319) // 320) * 20)
        ymin = (ymin // tick) * tick
        ymax = ((ymax + tick - 1) // tick) * tick
        X = lambda s: ml + s / tmax * pw
        Y = lambda ms: mt + ph - (ms - ymin) / (ymax - ymin) * ph
        g = [f'<svg viewBox="0 0 {pw + ml + 20} {ph + mt + 44}" role="img" aria-label="{c["title"]}">']
        for ms in range(ymin, ymax + 1, tick):
            g.append(f'<line x1="{ml}" x2="{ml + pw}" y1="{Y(ms)}" y2="{Y(ms)}" class="grid"/>'
                     f'<text x="{ml - 8}" y="{Y(ms) + 4}" class="tick" text-anchor="end">{ms}</text>')
        for s in range(0, int(tmax) + 1, 1 + int(tmax) // 20):
            g.append(f'<text x="{X(s)}" y="{mt + ph + 18}" class="tick" text-anchor="middle">{s}s</text>')
        g.append(f'<text x="{ml + pw / 2}" y="{mt + ph + 38}" class="tick" text-anchor="middle">time in recording</text>'
                 f'<text x="14" y="{mt + ph / 2}" class="tick" transform="rotate(-90 14 {mt + ph / 2})" text-anchor="middle">latency (ms)</text>')
        for to, col in ((1, A), (0, B)):
            m = stats(r['mid'] for r in rows if r['to'] == to)['med']
            if m is None:
                continue
            g.append(f'<line x1="{ml}" x2="{ml + pw}" y1="{Y(m)}" y2="{Y(m)}" stroke="{col}" stroke-dasharray="4 4" stroke-width="1.5"/>'
                     f'<text x="{ml + pw + 4}" y="{Y(m) + 4}" fill="{col}" class="tick">{m:.0f}</text>')
        for r in rows:
            col = A if r['to'] else B
            lo = r['onset'] if r['onset'] is not None else r['mid']
            hi = r['settled'] if r['settled'] is not None else r['mid']
            tip = f"t={r['t']:.2f}s  to {c['names'][r['to']]}: onset {display(r['onset'])} / 50% {r['mid']:.0f} / settled {display(r['settled'])} ms"
            g.append(f'<g><title>{tip}</title><line x1="{X(r["t"])}" x2="{X(r["t"])}" y1="{Y(lo)}" y2="{Y(hi)}" stroke="{col}" stroke-width="3" stroke-linecap="round" opacity=".45"/>'
                     f'<circle cx="{X(r["t"])}" cy="{Y(r["mid"])}" r="4" fill="{col}" stroke="var(--bg)" stroke-width="1.5"/></g>')
        g.append('</svg>')
        trs = ''.join(
            f'<tr><td><span class="sw" style="background:{col}"></span>{lab}</td>' +
            ''.join(f'<td>{s["med"]:.0f} <small>({s["lo"]:.0f}–{s["hi"]:.0f})</small></td>' if s['n'] else '<td>n/a</td>' for s in
                    (stats(r[q] for r in sel) for q in ('onset', 'mid', 'settled'))) + f'<td>{len(sel)}</td></tr>'
            for lab, col, sel in ((f'to {c["names"][1]}', A, [r for r in rows if r['to'] == 1]),
                                  (f'to {c["names"][0]}', B, [r for r in rows if r['to'] == 0]),
                                  ('all', 'transparent', rows)))
        out.append(f'<section><h2>{c["title"]}</h2><p class="sub">{escape(c["file"])} · {len(rows)}/{c["npc"]} PC switches matched'
                   + (f' · the alternative bar pairing has a {c["alt"]:.0f} ms median. Check the polarity against an independent reference.' if c['alt'] else '') + '</p>'
                   + ''.join(g) + f'<table><tr><th></th><th>onset (20%)</th><th>50%</th><th>settled (80%)</th><th>n</th></tr>{trs}</table></section>')
    return f'''<!DOCTYPE html><html><head><meta charset="utf-8"><title>Goggle latency: PC switch to goggle display</title><style>
:root{{--bg:#fff;--fg:#1d1d1f;--mut:#6e6e73;--grid:#e5e5ea}}
@media(prefers-color-scheme:dark){{:root{{--bg:#1c1c1e;--fg:#f2f2f7;--mut:#98989f;--grid:#3a3a3c}}}}
body{{background:var(--bg);color:var(--fg);font:14px/1.45 -apple-system,system-ui,sans-serif;max-width:920px;margin:24px auto;padding:0 16px}}
h1{{font-size:20px;margin:0 0 4px}} h2{{font-size:16px;margin:28px 0 2px}} .sub,small,.note{{color:var(--mut)}}
svg{{width:100%;height:auto}} .grid{{stroke:var(--grid)}} .tick{{fill:var(--mut);font-size:11px}}
table{{border-collapse:collapse;margin-top:6px;font-variant-numeric:tabular-nums}} td,th{{padding:3px 12px 3px 0;text-align:left}}
th{{color:var(--mut);font-weight:500}} .sw{{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:6px}}
</style></head><body><h1>PC screen switch → goggle display latency</h1>
<p class="note">Each dot marks a matched 50% transition. The bar covers the measured 20% to 80% crossings when available.
Dashed lines show the median for each direction. Frame timestamps include slow-motion correction when capture metadata permits.
Each observed transition is used at most once. Missing frames or repeating patterns can still make matching ambiguous.
Display refresh, camera exposure and rolling shutter may affect the measured delay.</p>{"".join(out)}</body></html>'''

def write_reports(path, clips):
    path = Path(path)
    if path.suffix.lower() == '.json':
        raise ValueError("the report and its JSON sidecar need different names")
    data = path.with_suffix('.json')
    report = html(clips)
    payload = json.dumps(clips, indent=1, allow_nan=False)
    created = []
    try:
        for dest, content in ((path, report), (data, payload)):
            with dest.open('x', encoding='utf-8') as f:
                created.append(dest)
                f.write(content)
    except BaseException:
        for dest in created:
            dest.unlink(missing_ok=True)
        raise

def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('out', help='new HTML report and matching .json file, both must be unused')
    ap.add_argument('clips', nargs='+', help='mode:path, mode = full or bars')
    ap.add_argument('--lens', default=None, help='x0,x1,y0,y1 in 270x480 px')
    ap.add_argument('--pc-rows', type=int, default=110)
    ap.add_argument('--pc-box', default=None, help='x0,x1,y0,y1 in 270x480 px: the header border, instead of --pc-rows')
    a = ap.parse_args(argv)
    clips = []
    for spec in a.clips:
        mode, _, path = spec.partition(':')
        if mode not in ('full', 'bars') or not path:
            ap.error("expected full:path or bars:path")
        try:
            box = tuple(map(int, a.lens.split(','))) if a.lens else ((0, 130, 220, 370) if mode == 'full' else (72, 120, 261, 309))
            pc_box = tuple(map(int, a.pc_box.split(','))) if a.pc_box else (0, W, 0, a.pc_rows)
            for x0, x1, y0, y1 in (box, pc_box):
                if not (0 <= x0 < x1 <= W and 0 <= y0 < y1 <= H):
                    raise ValueError("regions must be non-empty and inside the 270x480 frame")
            rows, npc, alt = measure(path, mode, box, a.pc_rows, pc_box)
            if not rows:
                raise ValueError("no valid matching lens transitions")
        except (ValueError, OSError, subprocess.CalledProcessError) as exc:
            ap.error(f"{path}: {exc}")
        names = ('BLACK', 'WHITE') if mode == 'full' else ('bars B', 'bars A')
        clips.append(dict(rows=rows, npc=npc, alt=alt, names=names, file=os.path.basename(path),
                          title='Full-screen white/black switch' if mode == 'full' else 'Black/white bars swap'))
        for to in (1, 0):
            s = {q: stats(r[q] for r in rows if r['to'] == to) for q in ('onset', 'mid', 'settled')}
            print(f"{mode:4} to {names[to]:6} n={s['mid']['n']:2}  onset {display(s['onset']['med'])}  50% {display(s['mid']['med'])}"
                  f"  settled {display(s['settled']['med'])} ms", file=sys.stderr)
    try:
        write_reports(a.out, clips)
    except (OSError, ValueError) as exc:
        ap.error(str(exc))

if __name__ == '__main__':
    main()
