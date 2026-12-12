#!/usr/bin/env bash
# analog_matrix.sh — run the route x antenna matrix against a live daemon.
#
# Prerequisites: the Sparrow2 hook is up and `s2_sdr_daemon --daemon` is
# running (see odji_analog_start.sh).  This script only writes analog.cmd and
# reads analog.status; it does not touch the hook or stock firmware.
#
# Usage:
#   ./sdr/analog_matrix.sh                 # N3, all 7 N3 antenna choices
#   ODJI_TARGET=g3 ./sdr/analog_matrix.sh  # G3, all 24 choices (4 singles + 6 pairs x 3 roles + auto + mrc)
#   ODJI_ANT_FULL=1 ./sdr/analog_matrix.sh # also probe G3-only modes on N3 (fallback check)
#   ODJI_FREQ=5658 ODJI_SECS=6 ./sdr/analog_matrix.sh
#   ODJI_DIR=/data/local/odji ./sdr/analog_matrix.sh
#
# Output: CSV (default /tmp/odji-analog-matrix.csv) + a printed table.

set -euo pipefail

ADB="${ADB:-adb}"
TARGET="${ODJI_TARGET:-n3}"
FREQ="${ODJI_FREQ:-5805}"
SECS="${ODJI_SECS:-4}"
TRIES="${ODJI_MATCH_TRIES:-20}"
OUT="${ODJI_MATRIX_OUT:-/tmp/odji-analog-matrix.csv}"
DIR="${ODJI_DIR:-/data/local/tmp/odji}"
[[ "$DIR" =~ ^/[a-zA-Z0-9_./-]+$ && "/$DIR/" != */../* ]] || { echo "Invalid ODJI_DIR" >&2; exit 2; }

# AP8 last: it is the most CPU/AXI-sensitive route and can reset the AP.
ROUTES="${ODJI_ROUTES:-host16 host16raw host8 raw}"
# Every capturable antenna choice.  xx = 01/02/03/12/13/23 are the six chain
# pairs; MIMO captures both lanes, DIV prefers cleaner FM. MRC is available for ANT2+ANT3.
ALL_ANTS="auto ant2 ant3 rx0 rx1 mimo div mimo01 combine div01 combine01 \
mimo02 div02 combine02 mimo03 div03 combine03 \
mimo12 div12 combine12 mimo13 div13 combine13 mrc"
if [ "$TARGET" = "g3" ] || [ "${ODJI_ANT_FULL:-0}" = "1" ]; then
    ANTS="${ODJI_ANTS:-$ALL_ANTS}"
else
    # N3 has only ANT2/ANT3, so these are all real N3 combinations.
    ANTS="${ODJI_ANTS:-auto ant2 ant3 mimo div combine mrc}"
fi

case "$FREQ" in *[!0-9]*) echo "ERROR: ODJI_FREQ must be numeric MHz" >&2; exit 2;; esac
case "$SECS" in *[!0-9]*) echo "ERROR: ODJI_SECS must be numeric seconds" >&2; exit 2;; esac
case "$TRIES" in *[!0-9]*) echo "ERROR: ODJI_MATCH_TRIES must be numeric" >&2; exit 2;; esac

ADB_WAIT="${ODJI_ADB_WAIT:-30}"

# G3 occasionally re-enumerates its USB device while a pair mode is active.
# Keep the matrix alive across that transient instead of failing the whole run.
adb_sh() {
    local i=0 out
    while [ "$i" -lt "$ADB_WAIT" ]; do
        if out="$("$ADB" shell "$@" 2>/dev/null)"; then
            printf '%s\n' "$out"
            return 0
        fi
        i=$((i + 1))
        sleep 1
    done
    return 1
}

if ! adb_sh "ps -A 2>/dev/null | grep -q '[s]2_sdr_daemon'"; then
    echo "ERROR: s2_sdr_daemon is not running; start ./sdr/odji_analog_start.sh first" >&2
    exit 1
fi

echo "route,antenna,route_status,ant_mode,ant_mask,ant_word,signal_db,frames,hsync,cvbs,ant_scan,match,latency,video_live,field_hz,canvas_hz,max_gap_ms,rx_lane,quality0,quality1,ant_switches,video_age_ms,canvas_age_ms" > "$OUT"

field() {
    # field <status-text> <key>
    printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -1
}

read_status() {
    adb_sh "cat $DIR/analog.status 2>/dev/null" || true
}

# Enter analog mode once, then only switch route/antenna per cell.
adb_sh "printf '%s\n' 'set-mode analog band A ch 4 freq $FREQ' >> $DIR/analog.cmd"
sleep 1

for r in $ROUTES; do
    for a in $ANTS; do
        adb_sh "printf '%s\n' 'set-route $r' 'set-antenna $a' >> $DIR/analog.cmd"
        st=""
        rs=""
        am=""
        # Wait until the daemon reports the requested route/antenna (or 10 s).
        for _ in $(seq 1 "$TRIES"); do
            sleep 0.5
            st="$(read_status)"
            rs="$(field "$st" route)"
            am="$(field "$st" ant_mode)"
            [ "$rs" = "$r" ] && [ "$am" = "$a" ] && break
        done
        sleep "$SECS"
        st="$(read_status)"
        rs="$(field "$st" route)"
        am="$(field "$st" ant_mode)"
        mask="$(field "$st" ant_mask)"
        word="$(field "$st" ant_word)"
        db="$(field "$st" signal_db)"
        fr="$(field "$st" frames)"
        hs="$(field "$st" hsync)"
        cv="$(field "$st" cvbs)"
        scan="$(field "$st" ant_scan)"
        match="yes"
        if [ "$rs" != "$r" ] || [ "$am" != "$a" ]; then
            match="no"
        fi
        metrics=""
        for key in latency video_live field_hz canvas_hz max_gap_ms rx_lane quality0 quality1 ant_switches video_age_ms canvas_age_ms; do
            metrics="$metrics,$(field "$st" "$key")"
        done
        echo "$r,$a,$rs,$am,$mask,$word,$db,$fr,$hs,$cv,$scan,$match$metrics" >> "$OUT"
        echo "$r/$a -> dbm=$db frames=$fr hsync=$hs cvbs=$cv route=$rs ant=$am mask=$mask match=$match"
    done
done

echo "wrote $OUT"
if command -v column >/dev/null 2>&1; then
    column -s, -t "$OUT"
else
    cat "$OUT"
fi
