#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Run from the public root, with your AmigaOS 4 SDK and the Picasso96 card headers mounted.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
: "${SDK:?Set SDK to the OS4 SDK u directory}"
: "${P96:?Set P96 to the directory containing boardinfo.h}"
OUT=${OUT:-"$ROOT/build/artifacts"}
mkdir -p "$OUT"
CC=${PPC_CC:-powerpc-linux-gnu-gcc-15}
LD=${PPC_LD:-powerpc-linux-gnu-ld}
compile() {
    "$CC" -std=gnu11 -O2 -Wall -mcpu=603e -msdata=none -ffreestanding -fno-builtin \
        -fno-pic -fno-pie -fno-tree-loop-distribute-patterns -fno-stack-protector \
        -fno-asynchronous-unwind-tables -D__amigaos4__ -D__AMIGAOS4__ -U__linux__ \
        -DAPICALL= -DSD_EXPLICIT_SELF -DWIFI_EXPLICIT_SELF \
        -I"$ROOT/firmware/src/usb" -DUSB_AUTOMOUNT=${USB_AUTOMOUNT:-1} -I"$ROOT/firmware/include" -I"$ROOT/firmware/src/wifi" -I"$P96" \
        -isystem "$SDK/base/Include/include_h" -isystem "$SDK/newlib-53.87/newlib/include" "$@"
}
G=$("$CC" -print-libgcc-file-name)
link() { "$LD" -m elf32ppc -static --emit-relocs -T "$1" "$2" ${3:+"$3"} "$G" -o "$4"; }
compile -c "$ROOT/drivers/sd/os4_device.c" -o "$OUT/sd.o"
link "$ROOT/tools/build/os4.ld" "$OUT/sd.o" '' "$OUT/amigappc-sd.device"
compile -c "$ROOT/drivers/usb/os4_device.c" -o "$OUT/usb.o"
link "$ROOT/tools/build/os4.ld" "$OUT/usb.o" '' "$OUT/amigappc-usb.device"
compile -c "$ROOT/drivers/net/os4_wifi.c" -o "$OUT/net.o"
link "$ROOT/tools/build/os4.ld" "$OUT/net.o" '' "$OUT/amigappc-net.device"
compile -c "$ROOT/drivers/net/wifistatus.c" -o "$OUT/wifistatus.o"
link "$ROOT/tools/build/os4.ld" "$OUT/wifistatus.o" '' "$OUT/wifistatus"
compile -c "$ROOT/drivers/rtg/card.c" -o "$OUT/rtg.o"
link "$ROOT/drivers/rtg/os4.ld" "$OUT/rtg.o" '' "$OUT/AmigaPPCRTG.card"
compile -c "$ROOT/drivers/warp3d/driver.c" -o "$OUT/warp3d.o"
compile -c "$ROOT/drivers/warp3d/enc.c" -o "$OUT/enc.o"
link "$ROOT/drivers/rtg/os4.ld" "$OUT/warp3d.o" "$OUT/enc.o" "$OUT/W3D_AmigaPPC.library"
compile -Wno-deprecated-declarations -c "$ROOT/tests/rtg3d/w3dtest.c" -o "$OUT/w3dtest.o"
link "$ROOT/tools/build/os4.ld" "$OUT/w3dtest.o" '' "$OUT/w3dtest"
# SoftComposite: CompositeTagList on the CPU for the RTG card (SDL2 windows), started from S:User-Startup
compile -c "$ROOT/drivers/rtg/softcomp.c" -o "$OUT/softcomp.o"
link "$ROOT/tools/build/os4.ld" "$OUT/softcomp.o" '' "$OUT/SoftComposite"
# PiMon: the monitor of the Pi, the AmigaOS tasks and the system
compile -isystem "$SDK/base/Include/netinclude" -c "$ROOT/apps/pimon/pimon.c" -o "$OUT/pimon.o"
link "$ROOT/tools/build/os4.ld" "$OUT/pimon.o" '' "$OUT/PiMon"
# AmiPi603Update: the release updater (bsdsocket and AmiSSL from the SDK)
compile -isystem "$SDK/base/Include/netinclude" -c "$ROOT/apps/update/AmiPi603Update.c" -o "$OUT/update.o"
link "$ROOT/tools/build/os4.ld" "$OUT/update.o" '' "$OUT/AmiPi603Update"
# PiWiFi: the Wi-Fi networks and the TCP/IP values of the cable and of Wi-Fi (bsdsocket from the SDK)
compile -isystem "$SDK/base/Include/netinclude" -c "$ROOT/apps/piwifi/piwifi.c" -o "$OUT/piwifi.o"
link "$ROOT/tools/build/os4.ld" "$OUT/piwifi.o" '' "$OUT/PiWiFi"
# PiBench (Workbench) and GuestBench (Shell): memory, MMU, task switch, integer, floating point and 68k call timings
compile -DAMB_OS4 -c "$ROOT/apps/pibench/guest/amigaos4/gui.c" -o "$OUT/pibench.o"
link "$ROOT/tools/build/os4.ld" "$OUT/pibench.o" '' "$OUT/PiBench"
compile -DAMB_OS4 -c "$ROOT/apps/pibench/guest/amigaos4/main.c" -o "$OUT/guestbench.o"
link "$ROOT/tools/build/os4.ld" "$OUT/guestbench.o" '' "$OUT/GuestBench"
python3 "$ROOT/tools/build/make-bench-icon.py" "$OUT/PiBench.info"
# What AmiPi603Update runs and reads from the unpacked release: the install script and the needs of the parts
cp "$ROOT/apps/update/Update-AmiPi603" "$ROOT/apps/update/AmiPi603.req" "$ROOT/apps/amelinium/Install-Amelinium" "$OUT/"
python3 "$ROOT/tools/build/make-icon.py" "$OUT/Install-Amelinium.info"      # the icon of the script, drawn here
# ... and the versions of the programs, from their own version texts
# (and where Update-AmiPi603 puts each: AmiPi603Update reads the installed version there. A new program is a line
# here and its lines in Update-AmiPi603; the updater takes its list from this file)
for at in SYS:Utilities/AmiPi603Update SYS:Utilities/PiMon SYS:Utilities/PiWiFi SYS:C/wifistatus SYS:Utilities/Install-Amelinium \
          SYS:Utilities/PiBench SYS:C/GuestBench; do
    p=${at##*/}
    v=$(LC_ALL=C grep -a -o "\$VER: $p [0-9][0-9]*\.[0-9][0-9]*" "$OUT/$p" | head -n 1)
    [ -n "$v" ] || { echo "$p has no version text" >&2; exit 1; }
    echo "program $p ${v##* } $at" >> "$OUT/AmiPi603.req"
done
compile -c "$ROOT/tests/sd-driver/chipread.c" -o "$OUT/chipread.o"
link "$ROOT/tools/build/os4.ld" "$OUT/chipread.o" '' "$OUT/chipread"
