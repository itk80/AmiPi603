#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/usb-host.XXXXXX")
trap 'rm -rf "$B"' EXIT HUP INT TERM
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-builtin \
    -fsanitize=address,undefined -fno-sanitize-recover=all -DPPC_BOARD=1 -DPPC_USB=1 \
    -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/usb" \
    "$ROOT/tests/usb-host/test.c" "$ROOT/tests/usb-host/model.c" \
    "$ROOT/firmware/src/usb/usb_xhci.c" "$ROOT/firmware/src/usb/usb_storage.c" -o "$B/test"
"$B/test"
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-builtin \
    -fsanitize=address,undefined -fno-sanitize-recover=all -DPPC_BOARD=1 -DPPC_USB=1 \
    -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/usb" \
    "$ROOT/tests/usb-host/pcie.c" "$ROOT/firmware/src/usb/usb_pcie.c" -o "$B/pcie"
"$B/pcie"
for name in dt mailbox boot cooperate hub_enum hid hid_report amiga_input; do
    extra=""
    if [ "$name" = boot ] || [ "$name" = cooperate ] || [ "$name" = hub_enum ] || [ "$name" = hid ]; then extra="$ROOT/tests/usb-host/model.c"; fi
    ${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-builtin \
        -fsanitize=address,undefined -fno-sanitize-recover=all -DPPC_BOARD=1 -DPPC_USB=1 \
        -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/usb" \
        "$ROOT/tests/usb-host/$name.c" $extra \
        "$ROOT/firmware/src/usb/usb_pcie.c" "$ROOT/firmware/src/usb/usb_xhci.c" \
        "$ROOT/firmware/src/usb/usb_storage.c" "$ROOT/firmware/src/usb/usb_diag.c" \
        "$ROOT/firmware/src/usb/usb_dt.c" "$ROOT/firmware/src/usb/usb_mailbox.c" -o "$B/$name"
    "$B/$name"
done
# Hubs behind hubs: once with the Pi 4 record count, once with the Pi 5 one
for pi5 in 0 1; do
    ${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-builtin \
        -fsanitize=address,undefined -fno-sanitize-recover=all -DPPC_BOARD=1 -DPPC_USB=1 -DPI5_USB=$pi5 \
        -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/usb" "$ROOT/tests/usb-host/hubs.c" \
        "$ROOT/tests/usb-host/model.c" "$ROOT/firmware/src/usb/usb_xhci.c" \
        "$ROOT/firmware/src/usb/usb_storage.c" -o "$B/hubs$pi5"
    "$B/hubs$pi5"
done
# DWC2 host (USB 2.0 port of a Compute Module 5) under the same storage layer
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-builtin \
    -fsanitize=address,undefined -fno-sanitize-recover=all -DPPC_BOARD=1 -DPPC_USB=1 -DPPC_USB_DWC2=1 \
    -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/usb" "$ROOT/tests/usb-host/dwc2.c" \
    "$ROOT/firmware/src/usb/usb_dwc2.c" "$ROOT/firmware/src/usb/usb_xhci.c" \
    "$ROOT/firmware/src/usb/usb_storage.c" -o "$B/dwc2"
"$B/dwc2"
# The same host with a tree of devices: hubs, split transactions, keyboards and mice (eight records as on Pi 5)
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-builtin \
    -fsanitize=address,undefined -fno-sanitize-recover=all -DPPC_BOARD=1 -DPPC_USB=1 -DPPC_USB_DWC2=1 -DPI5_USB=1 \
    -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/usb" "$ROOT/tests/usb-host/dwc2_tree.c" \
    "$ROOT/firmware/src/usb/usb_dwc2.c" "$ROOT/firmware/src/usb/usb_xhci.c" \
    "$ROOT/firmware/src/usb/usb_storage.c" -o "$B/dwc2_tree"
"$B/dwc2_tree"
python3 "$ROOT/tests/usb-host/integration.py" "$B"
python3 "$ROOT/tests/usb-host/client.py"
python3 "$ROOT/tests/usb-host/compile_check.py" "$B"
