#!/usr/bin/env bash
# analog_ctl.sh — small host-side toggle for the live analog daemon.
#
#   ./sdr/analog_ctl.sh route host16|host16raw|host8|ap8|raw
#   ./sdr/analog_ctl.sh antenna auto|ant2|ant3|rx0|rx1|mimo|div|combine|mrc|mimo01..13|div01..13|combine01..13
#   ./sdr/analog_ctl.sh antenna 0x05|mask:0x05|div:0x05|combine:0x05
#   ./sdr/analog_ctl.sh latency normal|low  # AP8 only
#   ./sdr/analog_ctl.sh scan
#   ./sdr/analog_ctl.sh survey           # every single chain + every pair
#   ./sdr/analog_ctl.sh mode analog [MHz] | mode digital
#   ./sdr/analog_ctl.sh status
#   ./sdr/analog_ctl.sh matrix [analog_matrix.sh args...]
#
#   ./sdr/analog_ctl.sh fullscreen on|off  # default centered 2x, optional 3x
#   ./sdr/analog_ctl.sh bridge on|off      # opt-in local menu dispatcher

set -euo pipefail
ADB="${ADB:-adb}"
DIR="${ODJI_DIR:-/data/local/tmp/odji}"
[[ "$DIR" =~ ^/[a-zA-Z0-9_./-]+$ && "/$DIR/" != */../* ]] || { echo "Invalid ODJI_DIR" >&2; exit 2; }

usage() {
    sed -n '2,15p' "$0"
    exit 2
}

send() {
    printf '%s\n' "$1" | $ADB shell "cat >> $DIR/analog.cmd"
}

cmd="${1:-}"
[ -n "$cmd" ] || usage
shift || true

case "$cmd" in
    route)
        [ $# -ge 1 ] || usage
        send "set-route $1"
        echo "route -> $1"
        ;;
    antenna|ant)
        [ $# -ge 1 ] || usage
        send "set-antenna $1"
        echo "antenna -> $1"
        ;;
    latency)
        case "${1:-}" in
            normal|low) send "set-latency $1"; echo "latency -> $1" ;;
            *) usage ;;
        esac
        ;;
    scan)
        send "ant-scan"
        echo "antenna scan queued"
        ;;
    survey)
        send "ant-survey"
        echo "full antenna survey queued"
        sleep "${2:-3}"
        $ADB shell "cat $DIR/ant-survey.csv 2>/dev/null" || true
        ;;
    mode)
        case "${1:-}" in
            analog)
                freq="${2:-5805}"
                send "set-mode analog band A ch 4 freq $freq"
                echo "mode -> analog $freq MHz"
                ;;
            digital)
                send "set-mode digital"
                echo "mode -> digital"
                ;;
            *) usage ;;
        esac
        ;;
    fullscreen|bridge)
        flag=video-on
        if [[ "$cmd" == bridge ]]; then flag=menu-bridge-on; fi
        case "${1:-}" in
            on) $ADB shell "touch $DIR/$flag" ;;
            off) $ADB shell "rm -f $DIR/$flag" ;;
            *) usage ;;
        esac
        ;;
    status)
        $ADB shell "cat $DIR/analog.status 2>/dev/null" || true
        ;;
    matrix)
        exec "$(dirname "$0")/analog_matrix.sh" "$@"
        ;;
    *)
        usage
        ;;
esac
