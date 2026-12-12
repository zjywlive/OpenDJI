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
test "$(ADB=echo bash analog_ctl.sh fullscreen on)" = "shell touch /data/local/tmp/odji/video-on"
test "$(ADB=echo ODJI_DIR=/tmp/odji bash analog_ctl.sh bridge off)" = "shell rm -f /tmp/odji/menu-bridge-on"
if ADB=echo ODJI_DIR=/tmp/../invalid bash analog_ctl.sh status >/dev/null 2>&1; then
    echo "traversal accepted" >&2
    exit 1
fi
