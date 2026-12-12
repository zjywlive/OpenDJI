#!/bin/sh
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/odji-sdr-view.XXXXXX")
trap 'if [ -f "$tmp/test_sdr_view" ]; then unlink "$tmp/test_sdr_view"; fi; rmdir "$tmp"' EXIT
"${CC:-cc}" -O2 -Wall -Wextra -I../.. test_sdr_view.c -o "$tmp/test_sdr_view"
"$tmp/test_sdr_view"
