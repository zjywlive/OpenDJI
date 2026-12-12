# Changelog

## Unreleased · Short captures and recording consistency

- Replay short PAL captures using the detected line geometry. Preserve the last valid field when a file ends on a standard change.
- Filter receiver reports by capture time and flag mixed frame rates across numbered AVI files.
- Prevent inherited FFmpeg report settings from writing files during mirror recording, preview and latency analysis.

## Unreleased · Automatic video format changes and verification

- Prevent streaming AUTO mode from publishing a field decoded with the previous video standard. Accept partial sync evidence in the Stats history.
- Add optional FFmpeg decoding to the segmented AVI audit and a loopback mirror check to the host test runner.
- Compare the disaster recovery registry with verified archive inventories and capture summaries to identify missing or ambiguous bundles.

## Unreleased · Receiver diagnostics and recording checks

- Review 30 seconds of recent receiver states in Stats or replay saved snapshots in the host preview. Ignore unknown canvas modes when choosing between display sources.
- Check numbered MJPEG AVI files for missing segments and damaged frame indexes. Supply a known final number to detect missing tail segments.
- Compare verified backup manifests by top-level directory. Run offline host checks with `python3 tools/test_host.py`, including 48 synthetic PAL and NTSC recovery cases across two sample rates.

## Unreleased · Receiver history and long recordings

- Record a local status file for a fixed duration and review a timeline that separates source outages, signal loss and canvas stalls.
- Correct vertical placement of the first complete field after an interlaced signal interruption. Test six resume phases for PAL and NTSC.
- Split local MJPEG recordings into independently indexed AVI files with `--segment-frames`. Previously completed segments survive a later write failure.
- Read at most eight RGB frames at a time for video latency analysis. The bars mode still retains a grayscale matrix for the entire clip.

## Unreleased · Offline playback and comparison

- Offline replay reads bounded blocks and keeps the last synchronized field, including when a capture ends mid-field. The 2x2 alias selects MIMO.
- Full-screen display drops superseded frames when both producers update. The display backend checks ARGB and NV12 input strides before acquiring a buffer.
- The receiver report now compares saved route and antenna CSV files. Video latency reports validate timestamps and match each lens transition at most once.
- The backup audit tool compares verified archives by relative path and SHA-256 without extracting them.

## Unreleased · Recovery and recording

- A streaming sequence break of unknown length or a gap across fields now requires a fresh vertical boundary before reporting a complete field.
- Receiver snapshots expose the age of the last successful canvas write. The menu and offline report distinguish output stalls from loss of signal. Saved snapshots can be previewed with the host renderer.
- AVI recording publishes the final file after indexing and closing. The backup tool can pack a prepared report directory, verify its contents and restore it to a new directory.

## Unreleased · Receiver and offline tools

- AP8 can publish synchronized fields before a USB reply finishes. AUTO rotates on sustained sync loss. DIV and MRC now consider modulation quality.
- The analog menu saves the AP8 latency setting and reports field and canvas rates. The centered viewer recovers from replaced or truncated canvas files.
- Standalone video tools stream BBD1 recordings in bounded memory, accelerate BOB scaling and protect AVI and MP4 outputs. The local preview marks stale input.
- The [integration notes](docs/integration.zh-CN.md) cover host tests, offline reports and backup verification.

## Unreleased (Live Analog VTX Decode, Goggles 3 SDR Parity & Public Cleanup)

- **FM-CVBS decoder: capture-gap line placement, relative colour killer, interlace relock, VBI blanking, PAL colour, dropout repair.** A capture window starts mid-field, so lines decoded before its first V-sync have no known row; `fm_cvbs_reset_line()` stages them (352-line ring) and `place_staged()` addresses them backwards from that V-sync, discarding an overflow instead of guessing. The colour killer now compares burst power against the noise measured in the same burst window (`K · 4 · noise / n`) with hysteresis and a bounded chroma gain (`1.0–8.0`), and drops colour lock on H-sync loss. A V-sync that lands in the half-line band re-phases the next H-sync once, keeping 262.5-line interlace aligned; a vertical-interval half-line is drawn black. PAL rotates the swinging burst back to the unswung axis per line and un-inverts V. Short dropouts (≤ 4 rows) are rebuilt from their neighbours at field end; longer holes keep the previous field. Host suite grew to 16 tests (`ALL PASS`): `4 ms` gap `23.21 dB` vs `9.57 dB` unplaced, `35 %` chroma band `24.77 dB`, interlaced `25.02 dB`, PAL 625i `24.04 dB`, windowed+reset `24.93 dB` vs `25.01 dB` whole, dropout repair blend `170,85`/`85,170`. The standard can also be forced by hand: `set-standard 0/1/2` (`--std auto|ntsc|pal`) sets `force_std`, rebuilds the line geometry and chroma LO table immediately, and `auto` resumes detection at the next V-sync. Forced PAL decodes `23.86 dB`, forced NTSC `25.02 dB`; the analog-menu STANDARD row already sends the command. The daemon calls `fm_cvbs_reset_line()` once per capture window. See [`findings/sdr/analog-fm-cvbs-and-ui.md`](findings/sdr/analog-fm-cvbs-and-ui.md).
- **Receive-cycle measurement and capture-stall watchdog in the daemon — cycle reproduced live on G3.** `gate-scan [n]` samples the four RXDFE `+0x18` registers, the active chain's `+0x1c` and the `0x5002005c` DMA pointer once per capture window into `gate-scan.txt`. On our Goggles 3 (`e3t_zv902`, fw `01.00.1400`, build `32055`) the median cycle period is `511 ms` at `5785 MHz` and `519 ms` at `5866 MHz`, with `~0.33` strong-phase duty and all four chains in lockstep on `298/300` samples; no DMA stall in `32 s`. While capturing, the daemon reads the DMA pointer every ~`0.5 s`; three zero reads trigger one `RESTORE_DIGITAL` + re-tune, and an unrecovered stall publishes `stall=1` / `dma_ptr=0` in `analog.status` and writes `stall.flag`.
- **DVR/gallery screen-change hardening in the UI mods.** `mod_sdr_view` used to cache the 1920x1080 dmabuf set once and never re-scan while any surface was present; the DVR player and gallery map and unmap their own 1080p buffers, so the overlay could keep blitting through a pointer that had already been unmapped. It now re-scans `/proc/self/maps` every `2 s` and skips the tick where the set changed. `mod_display_hook` also refuses `odji_display_hook_repush()` when the last pushed buffer's page is no longer mapped (`mincore()`), instead of asking the display engine to re-present a freed frame. Host tests cover the surface-set comparison and the unmapped repush; a live DVR/gallery cycle on hardware is still pending.
- **Radio-side analog limits recorded as an external report.** [`findings/sdr/analog-receive-cycle.md`](findings/sdr/analog-receive-cycle.md) records a third-party `507 ms` receive cycle (dead/weak/strong third), the `0x5002005c` DMA-pointer capture stall, the `0x71216180` gain table and the dead-phase antenna behaviour. Single unit, fw `01.00.1600`, not reproduced here. [`findings/mods-and-ui/ecosystem-comparison.md`](findings/mods-and-ui/ecosystem-comparison.md) gains an analog-receiver fork table; no third-party code is included.
- **Application layer complete (heatmap, compass, motion, black box):** added `apps/ant-compass` (coarse AoA from two-chain phase, configurable baseline and `--invert`), `apps/rf-motion` (passive motion score from signal/H-sync/scan changes), `apps/blackbox-viewer` (host-side ring of raw I/Q snapshots) and shared `apps/odji_app_common.py` (adb transport, status/survey parsing, raw I/Q lane/pair statistics). All four apps are stdlib-only, read the `odji-sensor-v1` files, and ship 37 host tests. Live G3 checks on B8: compass `phase=-62.7°`, `bearing=-20.2°`, `coherence=0.725`; black-box snapshot `rms0=1571`, `rms1=699`; heatmap 4 chains + 6 pairs. The B8 VTX matrix is **115/115** (`findings/sdr/analog-matrix-g3-b8-full.csv`), with `host8` decoding 23/23 cells and `ap8` 23/17.
- **Sticky analog video — no more meter/video flashing:** once the FM-CVBS demod produces a field, `s2_sdr_daemon` keeps publishing the analog video canvas (last frame, `HOLD` in the HUD during a transient unlock) instead of falling back to the spectrum/meters canvas. Channel/search/digital changes reset the state, so a new tune scans until it locks again. The decision is isolated in `sdr/video_state.h` and covered by `sdr/test_video_state.c` (`video_state host test: ALL PASS`); the analog loop sleep drops from 30 ms to 5 ms while video is held. `mod_sdr_view` bumps to `0.2.0` and documents the sticky behaviour.
- **AP8 phase windows 256 KB → 1.5 MB:** small `CMD_IQ_DEMOD_S8` windows left ~150 ms of
  dead time per 8 ms of RF, so the demod lost flywheel lock and the canvas flapped between
  video and the scope view. The daemon now requests 1.5 MB contiguous phase windows (~102 ms
  of RF, inside the AP ring's ~122 ms buffer), so the stateful demod sees near-continuous
  signal. Live-verified on G3 with a B8 VTX at 3 m via ANT3: hsync pinned at 100 across reads.
- **`tools/keep_awake.sh`:** holds the typec `otg_state` so the `dji_sys` idle path cannot
  suspend USB/ADB during a field session; restores the captured state within the poll
  interval and never publishes to the `gui_user_status` bus.

- **Application layer + first app:** added the versioned [`docs/odji-sensor-api.md`](docs/odji-sensor-api.md) contract (`analog.status`, `analog.cmd`, `ant-survey.csv`, draft `ant-stream`/`ant-aoa`/`blackbox`/`motion`) and [`apps/ant-heatmap/`](apps/ant-heatmap/), a stdlib-only terminal heatmap for every RXDFE chain and two-chain pair on N3/G3. It reads the daemon files only (no USB/hook access), supports live adb, saved files, JSON and a watch mode, and ships 14 host tests. Verified live on N3: `ANT3` RMS `648`, pair `0x0c` `629/638`, correlation `+439`; device restored to stock afterwards.
- **Complete antenna path/combination map:** `analog_routes.c/.h` now enumerates all 23 capturable modes — AUTO, the four single chains (`ant2`/`ant3`/`rx0`/`rx1`) and all six two-chain pairs (`01`/`02`/`03`/`12`/`13`/`23`) each as `MIMO`/`DIV`/`COMBINE` — plus raw mask specs (`0xNN`, `mask:`, `div:`, `combine:`). The daemon selects DIV/COMBINE by role for every pair, `capture` honours the selected mask, and a new `ant-survey`/`s2_usb3_ctl antsurvey` probes every chain and pair with per-lane RMS, correlation and sign. Statistics use the last quarter of the capture and retry short captures three times to survive the RF duty cycle and stale single-lane data. Host test: `analog_routes host test: ALL PASS (23 modes, 6 G3 pairs)`. Live N3: `30/30` route x antenna cells across all five routes (including AP8) and `23/23` full-mode cells `match=yes`. Live G3 (`e3t_zv902` fw `1400`): `115/115` cells across all five routes and all 23 modes (`92/92` stable routes + `23/23` AP8), plus a live 4-chain/6-pair survey at `5785 MHz`. The G3 run also fixed `analog.cmd` startup replay (read to EOF), added a warm-up/discard pass to the antenna survey, and uses a smaller `0x000f0000` G3 snapshot to avoid lapping the DMA ring; `analog_matrix.sh` now waits for transient G3 USB re-enumeration. Raw lane mapping, surveys and the complete map are in `findings/sdr/antenna-paths-and-combos.md`.
- **Multi-route analog RX with antenna diversity and combine:** `analog_routes.c/.h` select route and antenna per band, scan candidates and match them against the measured signal; the daemon uses the same table for its 5.8 GHz analog path. `fm_s8_ap.h` adds the FM-S8 phase LUT (max error 1.07 codes). Host tests: `analog_routes` and `FM-S8 AP` both pass; `analog_matrix.sh` measures the route/antenna matrix on hardware and writes the CSVs under `findings/sdr/`.
- **`odji-mods` control plane:** `mods/host/odji_ctl.py` and `odji_tui.py` drive a 21-mod manifest (`mods/manifest.toml`) with risk level, device applicability, dependencies and host helpers; commands cover list/status/doctor/enable/disable/install/uninstall/start/stop/apply/logs/adapters plus persistence install. 19 offline tests run against a fake adb device.
- **Firmware census:** `findings/sdr/sparrow2-firmware-map.md` (core image census, memory map, per-core module inventory, L1C band table, TXDFE register interface, `pwr.bin` decoding, IPC queues) and `findings/sdr/sparrow2-g3-live-surface-scan.md` (live G3 census: on-unit images vs offline corpus, `SDRH` blobs, host SoC and partitions, efuse window behaviour, LK console/fastboot surface).

- **Offline analysis of Goggles 3 Sparrow2 radio firmware containers (TBIE family):**
  - Documented the full `IM*H` v2 scheme end-to-end: per-file `scramble_key_encrypted` unwrap, payload AES-128-CTR (zero nonce, big-endian counter, single cipher across chunks), self-verification via `plain_cksum` + SHA-256 `payload_digest` — G3 `1400` radio set passes 5/5 images / 7 chunks.
  - Key hierarchy as visible in the headers: fourcc family tag, product-generation tag, per-file content key. G3 and N3 builds carry different generation tags for checksum-identical plaintext (controlled comparison on the `scp` image).
  - Plaintext inventory of the G3 `1400` radio firmware (`ap`, `cp`+`CP2`, `dsp`, `l1c`+`L1C2`, `scp`) — including the first Sparrow2 SCP firmware image — enabling G3↔N3 radio diffs and offline analysis of future G3 releases (RX-side, static).
  - Release lineage inventory (`01.00.0029`–`1300`): 236 unique radio images across 7 releases, including per-release radio `bootloader` (LK stage); each vendor image retains up to ~10 radio-firmware generations.
- **Live over-the-air analog FPV video decode on DJI Goggles 3 (`5805 MHz` A4 NTSC):**
  - Integrated `sdr/fm_cvbs_demod.c` into freestanding static ARM64 `sdr/s2_sdr_daemon.c` (`105,768 B`, zero libc/libm), automatically rendering decoded 640×360 NTSC/PAL video into `sdr-canvas.bin` when H-sync locks (falling back to FFT/waterfall otherwise).
  - Calibrated `fm_cvbs_demod.c` for real over-the-air VTX signals (`hsync_locked`/`missed_hsync` PLL acquisition gate, `0.5*(sync_avg + blank_avg)` plateau midpoint slicing, burst color-killer window `0.014..0.16`); host suite passes (`25.02 dB` PSNR @ `242 fps`, `ALL PASS`).
  - Live-verified `CMD_IQ_STREAM_RAW` (`cmd=13`) at **`25.52 MB/s`** (`8 MiB` in `313.5 ms`), added 35 ms post-lock RFIC settle delay in `tune_5g_sync()`, documented G3 4-chain `RXDFE0..3` 5.8 GHz reception, `bw=4` 2-ant ZOH vs 1-ant packing, and O4 idle `~51 ms ON / 60 ms OFF` duty cycle.
- **Goggles 3 (`e3t_zv902`, fw `01.00.1400`, build `32055`) full live Sparrow2 SDR support:**
  - Added `-DTARGET_G3_1400` build (`s2_ap_hook_g3.bin`), G3 AP/L1C symbol & Band 4 (`5470.5–5969.5 MHz`) patches, auto-detection in `sdr/s2_ap_bringup.py` & `sdr/sparrow2_lk_dump.py`, and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`) in `s2_ap_hook.c` / `s2_sdr_daemon.c`.
  - Fixed Windows `libusb-win32` `MI_04` endpoint selection (`tools/root/adb_enable.py`, `tools/duml/duml/transport.py`) and cross-platform `LkConsole` in `sdr/sparrow2_lk_dump.py`.
  - Verified live on G3 from Windows + WSL2: `27.47 MB/s` USB 3.0 bench, `92–163 ms` R1/R4/R8 lock, `15.36`/`30.72 MSPS` `RXDFE2/3` I/Q capture, 47-ch scan, `OSDR` canvas, and `<100 ms` digital restore.
- **Repository cleanup & English standardization:**
  - Promoted the Sparrow2 SDR stack to top-level [`sdr/`](sdr/README.md).
  - Distilled ~225 research notes into 20 authoritative English documents under [`findings/`](findings/README.md).
  - Pruned unused/one-off scripts, precompiled binaries, internal handoff/agent files, and raw flight logs; kept only ADB root, `safe-restore`, `duml`, and the active UI/SDR mod stack.
- **Sparrow2 L1C / RXDFE & FM-CVBS demodulator:**
  - Decoded L1C `bw_code -> MSPS` table (`0x47670`), `RXDFE_DUMP_CTRL` (`0x71202e64`), and `g_link_ctx` (`0x20052a18`).
  - Added zero-copy `CMD_IQ_STREAM_RAW` (`cmd=13`) in `sdr/s2_ap_hook.c`.
  - Added freestanding NTSC/PAL FM-CVBS demodulator (`sdr/fm_cvbs_demod.c`, host-verified up to `24.96 dB` PSNR / `169.1 fps` @ `15.36 MSPS` and `411.0 fps` @ `7.68 MSPS`).

## v0.1.0 (2026-12-06)

- **Sparrow2 radio die opened on retail N3 (`fw 01.00.0900`):**
  - `gpio0` reset → BootROM `2ca3:0040` → `usbfs`-only `die_probe` `brload` → LK `18d1:d00d` (`eagle-fpga`) and `/dev/ttyS1` interactive console.
  - All 6 Sparrow2 firmware images (`lk`, `scp`, `dsp`, `l1c`, `cp`, `ap`) decrypted live to plaintext (`1.77 MB`).
  - Volatile AP hook (`usb0bulk10`, up to `27.37 MB/s`), `15.36/30.72/61.44 MSPS` 2×2 MIMO `RXDFE2/3` I/Q capture, and Band 4 expansion (`5470.5–5969.5 MHz`).
  - `s2_sdr_daemon` 47-channel 5.8 GHz scanner, `<100 ms` `DIGITAL <-> ANALOG` switch, and `mod_sdr_view.so` / `mod_analog_menu.so` v0.3.0 UI bridge.
- **Root & safe-restore tooling:**
  - N3 `fw 0900` `dji_blackbox` `19/31` RCE client, `sys_perf` hook armer, and G3 `fw 1400` session ADB enabler.
  - 9-gate `safe_restore.py` and `rescue_die.py`.
- **MIT `odji-mods` framework:**
  - `libodji_loader.so` (`flock` crash guard, render health) + `analog-menu`, `sdr-view`, `display-hook`, `menu-inject`, `input-guard`.
