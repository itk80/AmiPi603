#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Host test of the PiMon text lines, and the monitor port of the firmware is where the program expects it.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/pimon.XXXXXX")
trap 'rm -rf "$B"' EXIT HUP INT TERM
# development tree (tests/, fork/) or the exported one (tools/, firmware/)
SRC="$ROOT/tests/pimon/pimon.c"; [ -f "$SRC" ] || SRC="$ROOT/tools/pimon/pimon.c"
FW="$ROOT/firmware"; [ -d "$FW" ] || FW="$ROOT/firmware"
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -DPIMON_TEST "$SRC" -o "$B/pimon"
"$B/pimon"
grep -q '(offset & 0xff00) == 0x0400) { uint32_t MonitorPort' "$FW/src/boards/blizzardppc.c"
grep -q 'if (r == 0) return 0x41504d4e;' "$FW/src/raspi/rc.c"
test "$(grep -c 'MonitorService(); }' "$FW/src/pistorm/ps_protocol.c")" = 2
echo "PASS monitor port at 0x0400 with its service on the housekeeper core"
grep -q 'if (r == 12) return log_total;' "$FW/src/raspi/rc.c"
# level 6: from the housekeeper and from the cable service; level 7: once, when core 1 has stopped
test "$(grep -c 'RCLogFlush();' "$FW/src/raspi/rc.c" "$FW/src/pistorm/ps_protocol.c" | awk -F: '{n+=$2} END{print n}')" = 3
echo "PASS log registers of the monitor port, log pushed to memory from two cores (and on a core 1 stop)"
