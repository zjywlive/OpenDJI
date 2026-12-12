#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_loader_health_test"
gcc -O2 -Wall -Wextra -rdynamic -I../.. -o "$OUT" test_health.c
"$OUT"
OUT2="${TMPDIR:-/tmp}/odji_hookkit_test"
gcc -O2 -Wall -Wextra -o "$OUT2" test_hookkit.c
"$OUT2"
OUT3="${TMPDIR:-/tmp}/odji_menu_bridge_test"
gcc -O2 -Wall -Wextra -rdynamic -I../.. -o "$OUT3" test_menu_bridge.c menu_bridge.c
"$OUT3"
