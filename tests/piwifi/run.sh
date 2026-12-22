#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Host test of PiWiFi's logic (no AmigaOS, no hardware).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/piwifi.XXXXXX")
trap 'rm -rf "$B"' EXIT HUP INT TERM
# development tree (Apps/, fork/) or the exported one (apps/, tests/, firmware/)
SRC="$ROOT/Apps/PiWiFi"; TEST="$SRC/test.c"; FW="$ROOT/firmware"
[ -f "$TEST" ] || { SRC="$ROOT/apps/piwifi"; TEST="$ROOT/tests/piwifi/test.c"; FW="$ROOT/firmware"; }
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$FW/src/wifi" -I"$SRC" \
  "$TEST" -o "$B/test"
"$B/test"
