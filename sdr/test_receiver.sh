#!/bin/sh
# Host-only integration checks. No USB, ADB, or target executables.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/odji-rx.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cc_test() {
    name=$1
    shift
    "${CC:-cc}" -O2 -Wall -Wextra "$@" -lm -o "$tmp/$name"
    "$tmp/$name"
}
cc_test routes analog_routes.c test_analog_routes.c
cc_test policy test_receiver_policy.c
cc_test video_state test_video_state.c
cc_test fm_s8 test_fm_s8_ap.c
sh run_quality.sh > "$tmp/quality.csv"
"${CC:-cc}" -O3 -Wall -Wextra -DODJI_FM_CVBS_TEST fm_cvbs_demod.c test_fm_cvbs.c -lm -o "$tmp/cvbs"
ODJI_DUMP_IQ16="$tmp/ntsc.iq" ODJI_DUMP_PHASE="$tmp/ntsc.s8" "$tmp/cvbs"
"${CC:-cc}" -O2 -Wall -Wextra test_rx_pipeline.c fm_cvbs_demod.c analog_routes.c -lm -o "$tmp/pipeline"
"$tmp/pipeline" "$tmp/ntsc.iq" < "$tmp/ntsc.s8"
cc_test vop -DODJI_VOP_HOST_TEST dji_vop_display.c test_dji_vop_display.c
cc_test front fm_fe_m7.c test_fm_fe_m7.c
cc_test trb m7usb/trb.c m7usb/test_trb.c
cc_test urb m7usb/urbq.c m7usb/trb.c m7usb/test_urbq.c
cc_test shm test_canvas_shm_race.c
cc_test iq test_iq_wrap.c
cc_test view -I../mods ../mods/mods/sdr-view/test_sdr_view.c
cc_test menu -I../mods ../mods/mods/analog-menu/test_analog_menu.c
cc_test bridge -rdynamic -fvisibility=hidden -pthread ../mods/loader/test_menu_bridge.c ../mods/loader/menu_bridge.c -ldl
python3 -B s2_profile_preflight.py --selftest
python3 -B test_profiles.py
# A stub ADB prints its arguments. Never contact a connected device.
test "$(ADB=echo bash analog_ctl.sh latency low)" = "shell cat >> /data/local/tmp/odji/analog.cmd
latency -> low"
if ADB=echo bash analog_ctl.sh latency invalid >/dev/null 2>&1; then
    echo "invalid latency accepted" >&2
    exit 1
fi
test "$(ADB=echo bash analog_ctl.sh fullscreen on)" = "shell touch /data/local/tmp/odji/video-on"
test "$(ADB=echo ODJI_DIR=/tmp/odji bash analog_ctl.sh bridge off)" = "shell rm -f /tmp/odji/menu-bridge-on"
if ADB=echo ODJI_DIR=/tmp/../invalid bash analog_ctl.sh status >/dev/null 2>&1; then
    echo "traversal accepted" >&2
    exit 1
fi
# Read a complete matrix row from a fake local backend, including the new
# columns. Override all wait and result settings so the test is deterministic.
cat > "$tmp/status-stub" <<'STUB'
#!/bin/sh
case "$2" in
    "cat "*) printf '%s\n' route=host16 ant_mode=mrc latency=normal video_live=1 field_hz=50 canvas_hz=48 max_gap_ms=26 rx_lane=2 quality0=89 quality1=78 ant_switches=3 ;;
esac
STUB
chmod +x "$tmp/status-stub"
ADB="$tmp/status-stub" ODJI_DIR=/tmp/odji ODJI_ANTS=mrc ODJI_ROUTES=host16 \
  ODJI_MATCH_TRIES=1 ODJI_SECS=0 ODJI_MATRIX_OUT="$tmp/matrix.csv" \
  bash analog_matrix.sh >/dev/null
python3 -B - "$tmp/matrix.csv" <<'PY'
import csv
import sys
with open(sys.argv[1], newline="") as src:
    row, = csv.DictReader(src)
assert len(row) == 21 and row['match'] == 'yes' and row['antenna'] == 'mrc'
assert row['canvas_hz'] == '48' and row['rx_lane'] == '2' and row['ant_switches'] == '3'
print("receiver matrix CSV: PASS")
PY
