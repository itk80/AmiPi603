#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# AmiPi603Update without AmigaOS: SHA-256, GitHub release parsing, boot ROM rebuild, URL and HTTP header.
# Optional: sh run.sh <API answer> <zip>  also checks a real release answer and the zip it names.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/update.XXXXXX")
trap 'rm -rf "$B"' EXIT HUP INT TERM
${CC:-cc} -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -DUPDATE_TEST \
  "$ROOT/tools/update/AmiPi603Update.c" -o "$B/test"
"$B/test" "$@"
