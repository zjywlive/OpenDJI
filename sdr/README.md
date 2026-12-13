# sdr/ — Internal Sparrow2 5.8 GHz SDR Stack (N3 / G3)

100% internal, **receive-only** software-defined radio stack running directly on the DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) and Goggles 3 (`e3t_zv902`, fw `01.00.1400`) Sparrow2 radio die (`2ca3:1020`, Cortex-M7 AP + L1C + `RXDFE`) and E3T Linux ARM64 host CPU. Zero external RF hardware required. Supports Linux and Windows (`libusb-win32` + WSL2) hosts.

See [`../findings/sdr/sparrow2-architecture.md`](../findings/sdr/sparrow2-architecture.md), [`../findings/sdr/rxdfe-and-iq-streaming.md`](../findings/sdr/rxdfe-and-iq-streaming.md), and [`../findings/sdr/analog-fm-cvbs-and-ui.md`](../findings/sdr/analog-fm-cvbs-and-ui.md) for the underlying reverse-engineering details.

---

## Components

| File | Target | Role |
|---|---|---|
| `s2_ap_hook.c` / `s2_ap_hook.ld` | Sparrow2 AP (Cortex-M7) | Volatile ITCM hook (`0x00051000`, builds `s2_ap_hook.bin` for N3 `0900` and `s2_ap_hook_g3.bin` via `-DTARGET_G3_1400` for G3 `1400`): opens `usb0bulk10` (`iface 10`), maps SHARERAM RW (`R12`), hard-blocks `TXDFE`, enforces `bw` in `{4, 5}` with a 35 ms post-lock RFIC settle delay, provides `CMD_TUNE_5G`, `CMD_SCAN_CH`, `CMD_IQ_CAPTURE`, `CMD_IQ_STREAM_I8`, `CMD_IQ_STREAM_RAW` (`25.52 MB/s` live on G3), `CMD_IQ_DEMOD_S8` (on-AP FM-S8), and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`). |
| `s2_sdr_agent.c` / `s2_sdr.ld` | Sparrow2 AP (bare-metal) | Standalone LK-chainable probe agent for raw register & `RXDFE` inspection. |
| `s2_sdr_daemon.c` | E3T Linux (ARM64) | Freestanding `-nostdlib` daemon (`~168 KB`, links `fm_cvbs_demod.c` + `analog_routes.c`): drives `usb0bulk10`, runs the selected `host16`/`host8`/`ap8`/`raw` route and `auto`/`ant2`/`ant3`/`rx0`/`rx1`/`mimo`/`div` antenna mode, renders live decoded NTSC/PAL video into `sdr-canvas.bin` on synchronized fields (or FFT/waterfall/Raceband fallback), runs the 47/67-ch scanner, handles `<100 ms` `DIGITAL ↔ ANALOG` switches, bridges IPC with `analog-menu` & `sdr-view`, and samples the receive cycle on demand (`gate-scan`) with a DMA-pointer stall watchdog (`stall`/`dma_ptr` in `analog.status`, `stall.flag` on an unrecovered stall). |
| `fm_cvbs_demod.c` / `.h`, `test_fm_cvbs.c` | E3T Linux / Host | Freestanding NTSC/PAL FM-CVBS demodulator + synthetic 5.8 GHz FPV VTX host test suite (live-verified on real `5805 MHz` NTSC VTX); also hosts the `host8` int8 and `ap8` phase front-ends. NTSC and PAL chroma (PAL swinging burst), capture-gap staging (`fm_cvbs_reset_line()`), short-dropout repair and VBI blanking. `ODJI_DUMP_CVBS` / `ODJI_DUMP_IQ16` write the NTSC composite / FM I/Q for an external TX; `ODJI_DUMP_PAL_CVBS` / `ODJI_DUMP_PAL_IQ16` write the same for the PAL 625i/50 test image. |
| `fm_s8_ap.h` / `tools/gen_atan_lut.py` | Sparrow2 AP / Host | Clean-room fixed-point FM-S8 discriminator: 256-entry `atan` LUT, `127` codes ≈ π rad; generated table, host accuracy/antisymmetry test. |
| `analog_routes.c` / `.h`, `test_analog_routes.c` | E3T Linux / Host | Antenna/route mapping for **all 24 modes** (AUTO, 4 singles, 6 pairs x MIMO/DIV/COMBINE and ANT2+ANT3 MRC, raw `0xNN`/`div:0xNN` specs), N3/G3 chain scan and pair tables, per-frame diversity selector, sign-aligned combiner, shared pair statistics. |
| `analog_offline.c` | Host PC | Offline decoder for `host16`/`host16raw`/`host8`/`ap8` captures → PPM still or Y4M video. |
| `analog_matrix.sh` | Host PC | Live route × antenna matrix runner: writes `analog.cmd`, reads `analog.status`, and emits a CSV for N3/G3. |
| `analog_ctl.sh` | Host PC | One-line toggle helper: `route`, `antenna`, `scan`, `mode`, `status`, `matrix`. |
| `s2_usb3_ctl.c` | E3T Linux (ARM64) | Static `usbfs` CLI (`ping`, `tune`, `bw`, `scan`, `iq <outfile> [len] [cfg] [ant] [sfc]`, `stream`, `streamraw`, `demods8`, `ant`, `antsurvey`, `hold`, `swap`, `restore`, `bench`, `r32`, `w32`). |
| `s2_ap_bringup.py` | Host PC | Auto-detects N3 (`e3t_zv300`) vs G3 (`e3t_zv902`), boots Sparrow2 to LK, patches Band 4 (`5470.5–5969.5 MHz`), injects the matching hook binary, and restarts `dji.sdrs_agent_service`. |
| `sparrow2_lk_dump.py` | Host PC | Cross-platform helper library + plaintext RAM dumper for Sparrow2 LK (`] `) UART console + fastboot (`e3t_zv300` & `e3t_zv902`). |
| `odji_analog_start.sh` | Host PC | One-command bringup, deployment to `/data/local/tmp/odji/`, daemon launch, `--status`, and `--stop` stock restore. |
| `iq_inspect.py` | Host PC | Offline spectrum / DC / PSD analyzer for captured `RXDFE` binary I/Q dumps. |
| `die-usb/` | E3T Linux (ARM64) | Freestanding `usbfs`-only BootROM (`2ca3:0040`) & LK (`18d1:d00d`) loader (`die_probe.c`) — no `libusb` required. |

---

## Analog routes & antenna toggles

The daemon accepts the following settings. The menu can also change the
route, antenna, standard and AP8 latency during playback.

| Toggle | Values | Effect |
|---|---|---|
| `--route` / `set-route` | `host16`, `host16raw`, `host8`, `ap8`, `raw` | where the FM discriminator runs |
| `--latency` / `set-latency` | `normal`, `low` | AP8 only. The explicit command line takes precedence over the menu setting on startup. |
| `--std` / `set-standard` | `auto`, `ntsc`, `pal` (`0`/`1`/`2`) | force the video standard instead of auto-detecting it; `auto` resumes detection at the next V-sync |
| `--ant` / `set-antenna` | `auto`, `ant2`, `ant3`, `rx0`, `rx1`, `mimo`, `div`, `combine`, `mrc`, `mimo01`..`mimo13`, `div01`..`div13`, `combine01`..`combine13`, `0xNN`, `mask:0xNN`, `div:0xNN`, `combine:0xNN` | which RXDFE chain(s) feed the dump engine, and how a pair is used |
| `--target` | `n3`, `g3` | 2-chain (N3) or 4-chain (G3) AUTO scan |
| `ant-scan` | action | probe the chains and update the AUTO choice |
| `ant-survey` | action | probe every single chain + every pair, write `ant-survey.csv` |

| Route | Path | Host test |
|---|---|---|
| **HOST16** | raw int16 I/Q snapshot → E3T `fm_cvbs_process_i16` | `25.02 dB` PSNR |
| **HOST16RAW** | continuous zero-copy int16 I/Q (`CMD_IQ_STREAM_RAW`) → E3T | same demod, no DMA freeze |
| **HOST8** | int8 I/Q (`CMD_IQ_STREAM_I8`, decim=2) → E3T `fm_cvbs_process_i8` | `23.83 dB` PSNR |
| **AP8** | on-AP FM-S8 phase (`CMD_IQ_DEMOD_S8`) → E3T `fm_cvbs_process_phase_i8` | `24.94 dB` PSNR, 4 KiB split-block identical |
| **RAW** | capture int16 I/Q to `/data/local/tmp/odji/capture_<MHz>MHz.iq` | decode offline with `analog_offline host16` |

AP8 is the lowest-USB route but is CPU/AXI-bandwidth sensitive on the AP: if the
DMA ring laps, the discriminator restarts and the E3T re-locks. Use `host16`
as the safe default and `ap8` when you want to offload the E3T or test the
on-die path. AP8 `signal_db` is derived from phase activity, not a calibrated
RF power measurement; use `ant`/`scan` for RF RMS. Repeated AP8 runs can leave
the volatile hook endpoint unresponsive; re-run `s2_ap_bringup.py` if a fresh
daemon reports `ping failed` after AP8.

### Field timing and video status

AP8 defaults to NORMAL. LOW keeps the same USB request and consumes the
reply in 128 KiB blocks (64 KiB at half rate). Each block contains about
8.53 ms of samples. The decoder publishes each synchronized field as it
finishes. NORMAL publishes at most once after the full reply. Actual
latency depends on buffering, transfer timing and display refresh.

`analog.status` distinguishes synchronized fields (`synced_fields`, `field_hz`)
from successful video writes (`video_published`, `canvas_hz`). A free-running
field with no vertical sync does not qualify. `video_age_ms` is the age
of the last synchronized field, or -1 before the first. `video_live` requires
an age below 250 ms. The last published picture remains available during a
dropout (`video_sticky`). `max_gap_ms` includes the current gap after a
successful publication. `canvas_age_ms` tracks the last successful video
write separately, with -1 before the first publication. A new tune or route
resets the counters. Missing or unreadable temperature data leaves `temp_c`
out of the snapshot.

For the streaming decoder, the first vertical sync after startup or an
unknown or cross-field gap establishes the next field boundary. That partial
field cannot trigger a live callback. A known short gap within the current
field retains row placement. The legacy snapshot path retains its explicit
line reset. TEST21 checks resumption after sparse PAL input, and the AP8
tests verify callback timing after an NTSC sequence break at both rates.

In streaming AUTO mode, a field that changes the detected standard was
decoded using the previous geometry. The decoder uses its boundary for
alignment and waits for the next complete field before publishing. A
matching standard adds no extra wait. TEST23 checks both starting standards,
both field parities and known and unknown gaps at 7.68 and 15.36 MSPS.
These are synthetic checks. Legacy snapshot operations keep their existing
field counting behavior.

Run `sh sdr/test_receiver.sh` from the repository root for the host suite.
`sh sdr/run_quality.sh` emits CSV for 24 deterministic PAL/NTSC scenes.
The [report tool](../tools/receiver-report/README.md) summarizes saved
status files without connecting to a device.

### Choosing a route

| Situation | Route | Antenna |
|---|---|---|
| Default, best picture quality | `host16` | `auto` |
| Continuous raw I/Q, no DMA freeze | `host16raw` | `auto` |
| Weak/fading VTX, two good chains | `host16` | `div` |
| Two phase-coherent chains, +SNR | `host16`/`host16raw` | `combine` |
| Lowest E3T CPU / lowest USB | `ap8` | `div` |
| Lowest USB with E3T discriminator | `host8` | `div` |
| Record now, decode later | `raw` | fixed or `mimo` |
| 2×2 capture for analysis | `raw` | `mimo` |
| G3 RX0+1 pair for analysis | `raw` | `mimo01` |
| G3 mixed pair (`RX0+ANT2`, etc.) | any | `mimo02`/`mimo12`/`div:0x05` |
| G3 extra chains (`RXDFE0/1`) | any | `rx0`/`rx1` |
| Explore every chain and pair | any | `ant-survey` |
| Cross-polarized VTX | fix the VTX antenna first | — |

### Live verification checklist

1. Bring up the hook: `./sdr/s2_ap_bringup.py` (or the full `./sdr/odji_analog_start.sh`).
2. Probe the chains: `adb shell '/data/local/tmp/s2_usb3_ctl ant 0a3b g3'` → prints per-chain RMS and `BEST mask`.
2b. Survey every chain and pair: `adb shell '/data/local/tmp/s2_usb3_ctl antsurvey 0a3b g3'` (or `./sdr/analog_ctl.sh survey 5` with the daemon running) → per-lane RMS, correlation and sign for all singles + pairs.
3. Capture the on-die route: `adb shell '/data/local/tmp/s2_usb3_ctl demods8 0x1e0000 0x04 0 /data/local/tmp/odji/phase.s8'`.
4. Pull and decode: `adb pull /data/local/tmp/odji/phase.s8` then
   `./sdr/analog_offline ap8 phase.s8 out.ppm`.
5. Toggle the daemon: `ODJI_ROUTE=ap8 ODJI_ANT=div ./sdr/odji_analog_start.sh`
   (or live: `./sdr/analog_ctl.sh route ap8; ./sdr/analog_ctl.sh antenna div`)
   and check `analog.status` for `route=`, `ant_mode=`, `ant_mask=`, `ant_rms=`.
6. Compare routes on the same VTX (`host16`, `host8`, `ap8`) and record
   `hsync`, `vsync` and `cvbs` for each.

### Route × antenna matrix

`analog_matrix.sh` automates the live comparison. It assumes the daemon is
already running and writes one CSV row per route/antenna pair:

```sh
./sdr/analog_matrix.sh                    # N3: 4 routes x 7 N3 choices
ODJI_TARGET=g3 ./sdr/analog_matrix.sh     # G3: all 24 choices including MRC
ODJI_ROUTES="host16 host16raw host8 raw ap8" ./sdr/analog_matrix.sh  # +AP8
ODJI_ANT_FULL=1 ./sdr/analog_matrix.sh    # probe G3-only modes on N3 (fallback check)
ODJI_FREQ=5658 ODJI_SECS=6 ./sdr/analog_matrix.sh
```

Each row records `route`, `antenna`, the daemon-reported `route_status`,
`ant_mode`, `ant_mask`, `ant_word`, `signal_db`, `frames`, `hsync`, `cvbs`,
the per-chain `ant_scan` RMS list (`0x04:123;0x08:98`) and a `match` flag that
checks the reported route and antenna. Additional columns include the latency
mode, synchronized field and canvas rates, video freshness, longest gap,
selected lane, both quality estimates, switch count, field age and canvas age.

Live evidence from 2026-12-08:

- [`findings/sdr/analog-matrix-n3.csv`](../findings/sdr/analog-matrix-n3.csv):
  `24/24` N3 cells `match=yes` (`4` routes × `6` real N3 choices).
- [`findings/sdr/analog-matrix-n3-ap8.csv`](../findings/sdr/analog-matrix-n3-ap8.csv):
  `6/6` N3 AP8 cells `match=yes` (`ap8` × `6` real N3 choices).  Together with
  the 24 above this is `30/30` across all five routes.
- [`findings/sdr/analog-matrix-n3-full.csv`](../findings/sdr/analog-matrix-n3-full.csv):
  `23/23` N3 cells `match=yes` (`host16` × all 23 modes; G3-only modes fall
  back to `ant_mask=0x000c`).
- [`findings/sdr/analog-matrix-g3-full.csv`](../findings/sdr/analog-matrix-g3-full.csv):
  `92/92` G3 cells `match=yes` (`host16`/`host16raw`/`host8`/`raw` × 23 modes).
- [`findings/sdr/analog-matrix-g3-ap8-full.csv`](../findings/sdr/analog-matrix-g3-ap8-full.csv):
  `23/23` G3 AP8 cells `match=yes`; **115/115** across all five G3 routes.
- [`findings/sdr/analog-matrix-g3-b8-full.csv`](../findings/sdr/analog-matrix-g3-b8-full.csv):
  **115/115** with a real VTX on B8 (`5866 MHz`); `host8` decoded 23/23 cells,
  `ap8` 23/17, `host16` 15/6, `host16raw` 6/2 (hsync/cvbs).
- [`findings/sdr/antenna-survey-g3.csv`](../findings/sdr/antenna-survey-g3.csv)
  (+ `run1`/`run2`/`run3`): live 4-chain + 6-pair survey at `5785 MHz`.
- [`findings/sdr/antenna-paths-and-combos.md`](../findings/sdr/antenna-paths-and-combos.md):
  complete chain/pair map, lane-mapping measurements, N3 and G3 results.
- The earlier G3 matrices (`analog-matrix-g3.csv`, `analog-matrix-g3-ap8.csv`)
  cover the pre-expansion 9-mode set and remain valid for those cells.
- AP8 is experimental: repeated AP8 runs or a daemon stop can leave the hook
  endpoint unresponsive. Re-run `s2_ap_bringup.py` to recover. (The CLI
  `CLAIMINTERFACE(10)` while the daemon runs is expected: the daemon owns
  interface 10.) Use `host16`/`host16raw` for stable video.

Quick toggles without opening the menu:

```sh
./sdr/analog_ctl.sh route ap8
./sdr/analog_ctl.sh antenna div
./sdr/analog_ctl.sh antenna combine:0x05
./sdr/analog_ctl.sh scan
./sdr/analog_ctl.sh survey 5
./sdr/analog_ctl.sh hold 1
./sdr/analog_ctl.sh status
```

During playback `AUTO` keeps the current chain while fields arrive. After
600 ms without a synchronized field it advances one chain using the next
normal receive window. RAW capture is excluded. A manual scan still probes
the available chains.
`ANT2`/`ANT3` are the N3/G3 2×2 pair; `RX0`/`RX1` are the extra G3 chains.
Every two-chain pair has three roles: `MIMOxx` captures both lanes, `DIVxx`
prefers the cleaner FM lane with a power tie-break and hysteresis, and `COMBINExx`
phase-aligns the two lanes by a 0/180° sign and sums them (equal-gain, not full
calibrated MRC). `xx` is `01` (RX0+RX1), `02` (RX0+ANT2), `03` (RX0+ANT3),
`12` (RX1+ANT2), `13` (RX1+ANT3) or the default `23` (ANT2+ANT3, also called
plain `MIMO`/`DIV`/`COMBINE`). Raw masks (`0x05`, `div:0x05`, `combine:0x0a`)
select any pair directly.
On HOST16 and HOST16RAW, `mrc` combines ANT2 and ANT3 using measured
complex correlation. Weak correlation or a large amplitude imbalance
selects one lane. On AP8 and HOST8, DIV, COMBINE and MRC all use a
short probe to select one lane for the single-lane stream. `ant-survey`
probes every single chain and every pair and writes `ant-survey.csv`.

The goggle antennas are integrated LHCP. Software diversity cannot recover a
cross-polarized link: use a linear or LHCP antenna on the analog VTX for bench
work (RHCP cloverleaf vs LHCP goggles costs 20–30 dB), then let `AUTO`/`DIV`
handle multipath and fading.

Host verification is part of `./build.sh`:

```
analog_routes host test: ALL PASS (24 modes, 6 G3 pairs)
FM-S8 phase LUT: max error 1.070 codes
TEST1 15.36M 25dB ... psnr=25.02dB
TEST4 15.36M AP8 LUT PHASE ... psnr=24.94dB
TEST5  7.68M HOST8 INT8 I/Q ... psnr=23.83dB
TEST6 AP8 SPLIT 4K BLOCKS ... same_fb=1
analog_offline ap8/host16 smoke: OK
```

[Offline replay](OFFLINE.zh-CN.md) reads bounded sample blocks and exports
the last synchronized field as a PPM by default. With a leading `--y4m`,
each accepted field becomes one progressive 640×480 frame at the nominal
PAL (50 fps) or NTSC (60000/1001 fps) rate. Unsynchronized gaps are skipped,
so the video may be shorter than the capture. Mixed-standard video is rejected.
Existing outputs are preserved. The terminal
reports both decoder wraps (`fields`) and synchronized completions (`synced`).
A capture with no synchronized completion exits without creating a picture.
The MRC estimator updates on each 1,048,576-pair window.

Use the [receiver report](../tools/receiver-report/README.md) with `--matrix`
to compare a saved CSV. Each configuration is evaluated independently.
The `2x2` antenna alias selects MIMO. Invalid numeric suffixes are rejected.

Example for each capture format

```sh
./sdr/analog_offline host16 capture_5805MHz.iq ntsc.ppm
./sdr/analog_offline --y4m host16 capture_5805MHz.iq video.y4m
./sdr/analog_offline host16 pal_iq16.bin pal.ppm 15360000 0   # PAL from ODJI_DUMP_PAL_IQ16
./sdr/analog_offline host8  capture.iq8 host8.ppm 7680000
./sdr/analog_offline ap8    capture.s8  ap8.ppm 15360000
```

---

## Build

Requires `arm-none-eabi-gcc` (for Cortex-M7 hooks), `clang` (with `--target=aarch64-linux-gnu` for static E3T binaries), and optionally `gcc` (to run the offline `fm_cvbs_demod` host test):

```sh
./sdr/build.sh
```

To build `die_probe` standalone:

```sh
./sdr/die-usb/build.sh
```

---

## Run & Restore

```sh
# 1. Full volatile bringup + deploy + 47-ch scan + start s2_sdr_daemon
./sdr/odji_analog_start.sh

# 1b. When both N3 and G3 are connected, select the bringup target explicitly
ODJI_PRODUCT=e3t_zv300 python3 ./sdr/s2_ap_bringup.py
ODJI_PRODUCT=e3t_zv902 python3 ./sdr/s2_ap_bringup.py

# 2. Check live USB 3.0 + daemon + scan telemetry
./sdr/odji_analog_start.sh --status

# 3. Direct s2_usb3_ctl commands over adb
adb shell '/data/local/tmp/s2_usb3_ctl ping'
adb shell '/data/local/tmp/s2_usb3_ctl tune 0a3c'      # 5806.5 MHz (Raceband R5)
adb shell '/data/local/tmp/s2_usb3_ctl bw 4'             # 10 MHz BW (15.36 MSPS)
adb shell '/data/local/tmp/s2_usb3_ctl scan 0a3c'
adb shell '/data/local/tmp/s2_usb3_ctl ant 0a3b g3'      # probe RXDFE0..3, pick strongest
adb shell '/data/local/tmp/s2_usb3_ctl demods8 0x40000 0x04 0 /data/local/tmp/odji/phase.s8'
adb shell '/data/local/tmp/s2_usb3_ctl streamraw 0x800000 0x04 0 1 /data/local/tmp/odji/iq.bin'

# Route / antenna toggles on the daemon
ODJI_ROUTE=ap8 ODJI_ANT=div ./sdr/odji_analog_start.sh
ODJI_ROUTE=host8 ODJI_ANT=auto ./sdr/odji_analog_start.sh

# 4. Restore 100% stock Sparrow2 (or simply power-cycle the goggles)
./sdr/odji_analog_start.sh --stop
```
