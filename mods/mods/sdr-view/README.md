# sdr-view — ODJI Live Sparrow2 RF Spectrum / Analog Video Overlay

Companion `odji-mods` module for DJI Goggles N3/G3 that renders the live 640×360
ARGB canvas produced by `sdr/s2_sdr_daemon` directly into the 1920×1080 ARGB
display dmabuf surfaces (2× centered 1280×720 with cyan frame).

After the first synchronized video publication the daemon leaves that
picture in place during short dropouts. The menu shows HOLD when the last
synchronized field is at least 250 ms old. Channel, search and digital changes
reset the state. The viewer polls roughly every 16 ms. Its display rate also
depends on producer cadence, copying and display refresh.

## Canvas recovery

The viewer checks both `sdr-canvas.shm` and `sdr-canvas.bin` on each active poll.
It tracks the file identity, modification time and sequence independently.
An unknown mode is skipped before comparing timestamps so it cannot hide a
valid update from the other file. Digital mode (0) remains a valid update
that suppresses drawing. Analog (1) and scanning (2) draw the overlay.
When both have updates, it chooses the newer timestamp and prefers `.shm` on a
tie. A stopped producer's unchanged file is skipped on subsequent polls.
Timestamps alone cannot establish which producer is live at startup.

Both paths use `pread` so a concurrent truncation causes a short read instead
of a fault in the UI process. Only changed frames incur a full pixel copy.
The daemon can still publish via mmap. The viewer checks the sequence before
and after copying and supports legacy atomic-rename `.bin` files.

## Zero-Collision Coexistence with `analog-menu` & `menu-inject`
- Never calls `odji_display_hook_set_pre_push` (owned exclusively by `mod_analog_menu.so`).
- Automatically pauses whenever `/data/local/tmp/odji/analog-on` is present so the
  ODJI Analog settings menu draws cleanly with zero flicker.
- Monitors `/dev/input/event0` and `event3`: holding **BACK (>1.2 s)** toggles
  `/data/local/tmp/odji/analog-on` directly from the goggles buttons (in addition to
  clicking the native **"ODJI"** sidebar row injected by `mod_menu_inject.so`).

## Build & Host Test
```sh
cd mods/mods/sdr-view
sh test_host.sh
sh build.sh
```
