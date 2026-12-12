#!/bin/sh
# CSV on stdout, diagnostics on stderr. No hardware or capture files needed.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/odji-quality.XXXXXX")
trap 'if [ -f "$tmp/test" ]; then unlink "$tmp/test"; fi; rmdir "$tmp"' EXIT
"${CC:-cc}" -O2 -Wall -Wextra -Werror test_signal_quality.c analog_routes.c fm_cvbs_demod.c -lm -o "$tmp/test"
"$tmp/test"
