#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
FW="$ROOT/firmware"; [ -d "$FW" ] || FW="$ROOT/firmware"
B=$(mktemp -d); trap 'rm -r "$B"' EXIT
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$FW/src/boards" "$ROOT/tests/chipkeep/test.c" -o "$B/test" 2>/dev/null \
  || ${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$FW/src/boards" "$ROOT/tests/chipkeep/test.c" -o "$B/test"
"$B/test"
