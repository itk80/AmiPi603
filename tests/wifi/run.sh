#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Native host test of the network control and notification paths.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/wifi.XXXXXX")
trap 'rm -rf "$B"' EXIT HUP INT TERM
python3 $ROOT/tests/wifi/prepare.py "$B"
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I"$B" -I$ROOT/tests/wifi/include -I$ROOT/firmware/src/wifi \
  -I$ROOT/firmware/src/wifi/compat -I$ROOT/firmware/src/wifi/upstream \
  $ROOT/tests/wifi/test.c -o "$B/test"
"$B/test"
python3 $ROOT/tests/wifi/check.py
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I"$B" $ROOT/tests/wifi/notify.c -o "$B/notify"
"$B/notify"
