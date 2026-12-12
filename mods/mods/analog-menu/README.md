# analog-menu — ODJI Analog settings menu

A DJI/Kestrel-inspired settings interface for switching the goggles between
**DIGITAL** and **ANALOG**, with a channel grid, signal readout, picture and
system tabs, a live stats page and role-based themes. It is a regular
`odji-mods` mod: an aarch64 `.so` loaded by the LD_PRELOAD loader into
`dji_glasses`.

Status: **v0.4.0 framework + GUI, host-tested and live-verified on N3**. The
on-device hook points are the same dmabuf/pre-push path that `overlay-panel`
already proved on the N3. Live runs cover the DIGITAL→ANALOG trial +
15 s revert and OK-keep, touch select/activate, the channel grid, the STATS counters, the
SCREENSHOT dump and stock-input mute via `input-guard`. The analog backend is
wired through `s2_sdr_daemon` (`analog.cmd` / `analog.status`); the
`DEMOD ROUTE` and `ANTENNA` rows drive the multi-route/multi-chain backend.

## What it does

- Composites a full interface into the live 1920×1080 ARGB dmabuf surfaces,
  right before the display push (same technique as `overlay-panel`).
- **Three blades:** `GOGGLE` / `ANALOG` / `AIR`, each with tabs and rows.
- **DIGITAL ↔ ANALOG** mode row with an **armed/link interlock** and a
  **15 s trial**: the change applies, then reverts unless you keep it with OK.
- **Channel grid:** 11 bands × 8 channels, cursor + tune, frequency editor,
  fine tune, AUTO search action, ALL 88 / COMMON 48. Channels found by the
  backend (`scan_mask` in `analog.status`) are underlined.
- **Signal readout:** bars + dB, link/die/temperature strip.
- **AP8 latency** in ANALOG → SIGNAL defaults to NORMAL. LOW lets the AP8
  decoder work on smaller blocks. OK saves `low_latency=1` and sends
  `set-latency low` alone. BACK discards the pending change. The setting
  also persists when using another route, where it has no effect.
  On restart the daemon reads this preference from its IPC directory.
  A command-line `--latency` value overrides that startup preference.
- **Signal details** and **Stats** show synchronized fields per second,
  canvas publications per second, the ages of the last synchronized field
  and successful canvas publication (`FIELD/CANVAS MS`, in that order),
  the longest canvas gap, antenna switches, selected or combined lane,
  and the two 0–100 quality estimates. The rates describe receiver work,
  not display FPS. The AP8 latency value here comes from the daemon.
  LIVE requires `video_live=1` and both `video_age_ms` and `canvas_age_ms`
  below 250 ms after adding the status file age. With fresh fields,
  NO CANVAS means no successful publication yet (`canvas_age_ms=-1`),
  and STALLED means the last publication is at least 250 ms old.
  SYNC indicates signal lock alone or fresh fields with unknown publication
  age, including older snapshots. HOLD indicates a retained picture and
  NO VIDEO means no lock or held picture. Missing metrics appear as dashes.
  Empty, future-dated or expired status files (over two seconds old)
  show NO DATA. Stale telemetry is hidden while the mode interlock retains
  its last known state. Old capture counts never imply successful decoding.
- **30-second history** is visible in the Stats footer while the menu is open.
  Each bar represents one second, with the newest at the right. Tall red
  bars show lost sync after a lock, amber shows a stalled canvas, and
  the theme accent shows fresh fields and canvas. Short bars mean waiting
  for evidence or unavailable data. A thin line means no new observation.
  Within a second, unavailable data takes priority over loss, stall,
  waiting and live video, in that order.
  LOSS and STALL count observed transitions into those states. RESUME
  counts returns directly from either state to fresh video. NO DATA counts
  runs of missing, stale or unusable receiver readings, including an
  unavailable first sample. They break continuity for signal events.
  History uses either `video_live` or `video_age_ms` at the time of writing.
  Malformed or conflicting sync readings count as unavailable. A missing
  canvas age cannot establish a stall. The current video indicator still
  requires evidence of freshness. The offline report covers the full
  recording and lists sync and canvas recoveries separately.
  Reopening the menu or seeing uptime fall clears history. The menu
  samples every 100 ms in Stats and every second on other pages. Repeated
  reads with the same file timestamp do not add signal events. Short
  events between samples may be missed. Nothing is logged to disk.
- **DVR:** source, quality, reception log, record and gallery actions; the
  RECORD row reads `recording` from `analog.status` and shows START/STOP, with
  a `REC` marker in the signal strip while recording.
- **Screenshot:** `GOGGLE → SYSTEM → SCREENSHOT` dumps the composed frame to
  `/data/local/tmp/odji/analog-shot.ppm` (same path as the host trigger).
- **Pending-value editing:** left/right changes the value, OK sends it, BACK
  undoes it.
- **Role-based themes:** `text/data/accent/ground/quiet/border/line`, six
  palettes (DJI Dark, Kestrel, Ember, Ice, Mono, Violet), hot reload. `OK` on
  the `THEME` row opens a picker with every installed theme (active one
  marked); `OK` applies live, `BACK` cancels.
- **SOUNDS:** `OFF` / `UI` / `ALL`, applied live by `mod_sounds.so`; `UI` keeps
  battery, overheat and pairing tones.
- **BACKGROUND / SCREENSAVER:** cycle the pictures in
  `/data/local/tmp/odji/bg` and write `bg.conf` for `mod_background.so`.
- **Settings** persisted as `key=value` in `/data/local/tmp/odji/analog.conf`.
- Never suppresses a frame: the stock UI keeps drawing; `BACK` restores the
  exact pixels that were under the panel.
- **Opt-in touch:** a tap selects, a second tap on the same row/tab/blade/cell
  activates; the footer is a BACK target. Off unless
  `/data/local/tmp/odji/analog-touch` exists.
- **Robustness:** only dmabuf regions of exactly 1920×1080×4 bytes are
  touched (other dmabufs are ignored), the panel can move (MENU SIDE) while
  open without leaving ghosts, `analog.conf` is written atomically (tmp +
  rename), `analog.status` is merged so a mid-write read cannot clear `armed`,
  `analog.cmd` is bounded to 64 KiB, and only backend-relevant rows emit
  `set-*` actions.

## Optional full-screen analog video

The default remains the centered `sdr-view` display. The presence of
`/data/local/tmp/odji/video-on` selects the full-screen compositor adapted
from SlayMedia/OpenDJI (`30a4230`). This requires the matching `sdr-view`
build, which yields drawing to the menu while this flag exists. The separate
`analog-on` flag still controls whether the settings panel is visible.

The worker reopens `sdr-canvas.shm` and `sdr-canvas.bin` every 4 ms. Each
path must change sequence after startup, disappearance or truncation.
A producer restarting at the same sequence must publish another frame.
When both advance together, the worker uses the shared canvas and records
the file sequence without copying its pixels or replaying it on the next poll.
It skips incomplete writes and scales new analog frames from 640×360 to
1920×1080 directly on writable surfaces. It requests a refresh on each new frame, with
a 100 ms heartbeat during short stalls. With the panel closed, refresh requests
stop once the last frame is 250 ms old. The stock UI continues to draw.
Debug mode logs successful refresh requests and new frames per second to
`analog-menu.log` every two seconds. These counters do not measure panel FPS.
The full-screen path has host test coverage only.

## Controls

| Key | Action |
|---|---|
| left/right (on the blade bar) | switch blade (GOGGLE / ANALOG / AIR) |
| left/right (in the rows) | switch tab |
| up/down | move between rows; up from the first row goes to the blade bar |
| center | open/edit a row, apply a value, run an action |
| center (editing) | apply and send (`analog.cmd`) |
| back | undo the edit / step back / close |
| tap (opt-in) | select a blade/tab/row/cell; tap again to activate |
| tap footer (opt-in) | same as back |

Keys are read directly from `/dev/input/event0`, `event2` (G3 D-pad) and `event3` with raw syscalls,
so an input interposer in the same process cannot swallow them. In the live
view (panel hidden) the arrows do nothing — a bumped key never changes a
channel in flight.

### Touch (opt-in)

Touch is **off by default**. Enable it for a session with:

```sh
adb shell touch /data/local/tmp/odji/analog-touch
# disable:
adb shell rm -f /data/local/tmp/odji/analog-touch
```

The mod reads `/dev/input/event1` (non-exclusive), maps the touch axis range to
1920×1080 and hit-tests the same rectangles the renderer draws. A first tap
selects; a second tap on the same target sends OK. This two-step rule means a
stray tap cannot switch mode or tune a channel. While editing, taps on other
rows are ignored so a pending value cannot be lost by accident. The MODS and
THEME pages use the same rule (tap a row to select, tap again to toggle/apply;
tap the footer to go back).

`analog-menu` creates `/data/local/tmp/odji/overlay-on` while the panel is
open. With `input-guard` preloaded (the installer preloads it) the stock EW
key/touch path returns early, so taps and keys drive only the panel. Without
it the stock UI sees the same events; disable touch if that is a problem.
Verified on N3: `event1` reports `x 0..1919 y 0..1079`, a tap on
`CHANNEL PAGE` selects it and a second tap opens the channel grid.

## Blades and tabs

| Blade | Tabs |
|---|---|
| **GOGGLE** | DISPLAY (theme, menu side, brightness, screen backlight, sounds, background, screensaver, debug), DVR (source, quality, reception log, record, gallery), SYSTEM (start-up, about, backend, stats, diagnostic capture, screenshot) |
| **ANALOG** | CHANNEL (mode, band, channel, frequency, fine tune, auto search, search bands, standard), PICTURE (brightness, contrast, saturation, aspect, mirror, flip, 3 presets, reset), SIGNAL (antenna, demod route, AP8 latency, gain, banner, signal readout, without signal, signal details), SYSTEM (back to digital, start-up, diagnostic capture) |
| **AIR** | VIDEO (mode, bitrate, anti-flicker, rotate — read-only), RADIO (bind, channel page, TX power, max MCS — TX power/MCS read-only), INFO (model, SW, link) |

Rows that need the backend are read-only or graceful placeholders until the
SDR/air backend lands. Tabs with more than eight rows (ANALOG → PICTURE) show
a scrollbar on the right edge so the hidden rows are discoverable.

## Files and flags

| Path | Meaning |
|---|---|
| `/data/local/tmp/odji/analog-on` | show the panel (touch to open, remove to close) |
| `/data/local/tmp/odji/overlay-on` | auto: panel open → `input-guard` mutes stock input |
| `/data/local/tmp/odji/analog-touch` | opt-in touch input (remove to disable) |
| `/data/local/tmp/odji/analog.conf` | persisted settings (`key=value`) |
| `/data/local/tmp/odji/sounds.mode` | `off` / `ui` / `all` for `mod_sounds.so` |
| `/data/local/tmp/odji/bg.conf` | home/idle picture paths for `mod_background.so` |
| `/data/local/tmp/odji/bg/*.jpg` | selectable home (`*.jpg`) and idle (`idle*.jpg`) pictures |
| `/data/local/tmp/odji/analog.cmd` | appended backend actions |
| `/data/local/tmp/odji/analog.status` | backend status (`link`, `armed`, `signal_db`, `temp_c`, `die`, `air_model`, `recording`, …) |
| `/data/local/tmp/odji/analog-shot` | touch to dump the next composed frame |
| `/data/local/tmp/odji/analog-shot.ppm` | one-shot 1920×1080 P6 frame (panel + stock UI) |
| `/data/local/tmp/odji/analog-menu.log` | mod log |
| `/data/local/tmp/odji/themes/<name>/theme.json` | theme |
| `/data/local/tmp/odji/themes/<name>/bg.ppm` | optional background (P6 PPM) |

## Theme format

```json
{
  "name": "Kestrel",
  "text":   "#E8F7FF",
  "data":   "#7DE3FF",
  "accent": "#B6FF3B",
  "ground": "#0A1A24",
  "quiet":  "#7C93A3",
  "border": "#2FD3C8",
  "line":   "#1E3440",
  "bg_alpha": 232,
  "panel": { "x": 300, "y": 90, "w": 1320, "h": 900 },
  "font_scale": 2,
  "background_image": "bg.ppm"
}
```

- **Roles, not tints:** `text` is type, `data` is measured values, `accent` is
  live/selected state, `ground` is the panel, `quiet` is help/labels.
- **Geometry is clamped:** `w` 320..1920, `h` 200..1080, and `x`/`y` keep the
  panel fully inside the 1920×1080 frame. `MENU SIDE` then pins it to a 60 px
  margin on the chosen side, so a modded theme can never blit out of frame.
- Legacy keys (`bg`, `dim`, `accent2`) are accepted for older themes.
- `background_image` is a P6 PPM relative to the theme directory.
- `theme.json` hot-reloads on mtime change; the `THEME` row opens the picker
  for all installed themes.
- `mods/host/analog_theme.py --check` validates colours, panel, PPM and
  reports contrast warnings against the ground.

### Create a theme

```sh
python3 mods/host/analog_theme.py --new "My Theme" --base kestrel
# -> mods/mods/analog-menu/themes/my-theme/{theme.json,bg.ppm}
python3 mods/host/analog_theme.py --check mods/mods/analog-menu/themes/my-theme/theme.json
python3 mods/host/analog_theme.py --install mods/mods/analog-menu/themes/my-theme
```

`--base` can be any installed palette and `--out DIR` scaffolds elsewhere.
`--convert photo.png bg.ppm` turns a picture into the P6 background.

## Previews

Rendered locally from the same C code by `test_analog_menu --render` via
`./previews.sh` (covers all 6 color themes plus channel, stats, pending, right,
no-link, goggle, and air pages).

For a live panel frame from the goggles:

```sh
adb shell 'touch /data/local/tmp/odji/analog-shot'
adb pull /data/local/tmp/odji/analog-shot.ppm
```

The mod dumps its offscreen canvas right after drawing the panel, so the PPM
is always the current panel and cannot tear (the stock UI can draw into the
live dmabuf concurrently). The area outside the panel is black; the theme
ground and background image are included.

## Build and test

```sh
cd mods/mods/analog-menu && ./test_host.sh      # logic + render test
cd mods && make test-analog                     # host test + theme checks
cd mods && make check-host                      # syntax (host gcc)
cd mods/mods/analog-menu && ./build.sh          # aarch64/bionic (.so)
./install.sh [MODS_DIR]                         # push .so + themes
./previews.sh [OUT_DIR]                         # render every theme/page
```

## Backend integration

A host daemon (or a future die-side bridge) polls `analog.cmd` and performs the
real switch, then writes `analog.status`. Actions:

| `analog.cmd` line | Backend action |
|---|---|
| `set-mode analog band R ch 3 freq 5732` | enable the internal SDR analog path |
| `set-mode digital` | restore the stock digital path |
| `set-standard 0/1/2` | AUTO / NTSC / PAL |
| `set-antenna 0..23` | AUTO, fixed chains, two-chain MIMO/DIV/COMBINE modes, MRC |
| `set-route 0..4` | HOST16 / HOST8 / AP8 / RAW / HOST16R |
| `set-latency normal` / `set-latency low` | AP8 decoder timing |
| `set-gain 0..10` | AUTO or fixed gain |
| `search all` / `search common` | run the channel scan, fill `scan_mask` |
| `record-toggle` | start/stop recording |
| `open-gallery` | open the recording gallery |
| `save-preset N` / `load-preset N` | picture presets |
| `capture` | save 1 s of raw SDR data + state |
| `bind` | bind the air unit |

The GUI is deliberately backend-agnostic; it never touches RF itself.

## Safety

- Own hardware only; receive-only.
- Mode switch is refused while `armed=1` in `analog.status`.
- A mode change is a **15 s trial**: keep with OK or it reverts.
- No frame suppression; `BACK` restores the panel area pixel-exactly.
- `SCREEN` writes `/sys/class/backlight/aw99703-bl/brightness`, mapped
  `0..100%` to `300..1453` (`100` = stock). It never writes `0`, and the row
  shows `READ ONLY` when the node is not writable in the current domain.
  The stock UI can re-brighten on a UI restart; use `field_daemon.py --dim`
  when the dim must survive a boot/restart.
- MIT, original code. The 5×7 font and the surface-blit technique are ours
  (same as `overlay-panel`). UX patterns (blades, pending, trial, role-based
  themes) are inspired by fpvOS/Kestrel and AnalogAscention (both GPL-3.0) —
  ideas only, no code copied.

### Preview a saved status file

Run the host renderer from this directory. The last argument replaces the
demo data with the snapshot as recorded. File age on the host does not
affect the preview. A missing temperature is shown as a dash.

```sh
cc -O2 -I../.. test_analog_menu.c -lm -o test_analog_menu
./test_analog_menu --render snapshot.ppm themes/ice/theme.json 1 2 1 2 sample.status
```

To replay a sequence from the [local recorder](../../../tools/receiver-report/README.md),
pass snapshots in strictly increasing `capture_ms` order. File timestamps on
the host are ignored. The footer shows the last 30 one-second bins ending
at the last observation. A single older snapshot may omit `capture_ms`.

```sh
./test_analog_menu --render history.ppm themes/ice/theme.json 1 2 1 2 ./session-01/*.status
```
