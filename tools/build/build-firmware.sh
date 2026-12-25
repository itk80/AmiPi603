#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Build the AmiPi603 firmware image and overlay with the configuration used on the reference hardware.
# Run from the public root inside the toolbox (docker/Dockerfile). Output: build/artifacts/AmiPi603.img, emu68.dtbo.
#   PAULA_CLOCK=3579545 (NTSC, default) or 3546895 (PAL): Paula clock of the Amiga the image is for
#   AUTOSTART=ON (default) or OFF: start the Paula copy on HDMI automatically once the system is up
#   PPC_USB=ON (default) or OFF: USB mass storage on the Pi 4 USB-A ports for AmigaOS
#   RELEASE=0.3.0: the AmiPi603 release number shown to AmiPi603Update (empty for other builds)
#   PI5=ON (default) or OFF: also build the Raspberry Pi 5 kernel from the same tree (build/artifacts/AmiPi603-pi5.img). With it the
#           card builder writes one card for both Pis; the Pi firmware picks the [pi4] or [pi5] section by itself.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
OUT=${OUT:-"$ROOT/build/artifacts"}
BUILD=${BUILD:-"$ROOT/build/firmware"}
PAULA_CLOCK=${PAULA_CLOCK:-3579545}
AUTOSTART=${AUTOSTART:-ON}
# PowerPC 603e in system mode on the Blizzard PPC board model, 512 MB of board memory.
# Software TLB: 8 ways, 4096 data sets (128 MiB of 4 KiB pages) and 512 instruction sets (16 MiB).
FLAGS="-DPPC_SO_PROPAGATION=1 -DPPC_SYSTEM_MODE=1 -DPPC_SYSTEM_PVR=0x00070101 -DPPC_TLB_WAYS=8 -DPPC_TLB_SETS_LOG2=12 -DPPC_ITLB_SETS_LOG2=9"
FLAGS="$FLAGS -DPPC_FLAG_OPT=1 -DPPC_STREAM_UNROLL=1"
FLAGS="$FLAGS -DPPC_BRIDGE=1 -DPPC_BOARD=1 -DBPPC_RAM_SIZE=0x20000000u -DPPC_FAST_INDIRECT=1 -DPPC_BRIDGE_WATCH=0 -DPPC_TLB_SPARSE_INVALIDATE=1"
# The wired network and the remote console are served by the SD/USB core instead of the housekeeper core.
FLAGS="$FLAGS -DPPC_NET_CORE1=1"
# The Ethernet controller is brought up and served from power-on, with or without "rc" in config.txt.
FLAGS="$FLAGS -DPPC_NET_ALWAYS=1"
# The card's FAT boot partition is unit 1 of amigappc-sd.device, for AmiPi603Update (AmigaOS).
FLAGS="$FLAGS -DPPC_SD_BOOT=1"
# Paula on HDMI also on a PiStorm16 (A600, A500); a PiStorm32 is served as before.
FLAGS="$FLAGS -DPPC_PAULA_PS16=1"
# RELEASE=0.2.6: the release number on the monitor port, so AmiPi603Update knows the installed firmware.
if [ -n "${RELEASE:-}" ]; then
  FLAGS="$FLAGS -DAMIPI603_RELEASE=$(echo "$RELEASE" | awk -F. '{ printf "0x%02x%02x%02x", $1, $2, $3 }')"
fi
cmake -S "$ROOT/firmware" -B "$BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DTARGET=raspi64 -DVARIANT=pistorm \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT/firmware/toolchains/aarch64-linux-gnu.cmake" \
  -DENABLE_DISASM=OFF -DAMIPI603_SKIP_BOOT_FILES=ON -DWIFI_FIRMWARE_DIR= \
  "-DCMAKE_C_FLAGS=$FLAGS" "-DCMAKE_CXX_FLAGS=$FLAGS" \
  -DPPC_USB=${PPC_USB:-ON} -DPPC_USB_READ_ONLY=${PPC_USB_READ_ONLY:-OFF} \
  -DPPC_V3D=ON -DPPC_HDMI_AUDIO=ON -DPPC_PAULA_HDMI=ON \
  -DPPC_PAULA_CLOCK_HZ="$PAULA_CLOCK" -DPPC_PAULA_HDMI_AUTOSTART="$AUTOSTART" \
  -DBUILD_LABEL=AmiPi603
cmake --build "$BUILD"
mkdir -p "$OUT"
gzip -dc "$BUILD/Emu68.img.gz" > "$OUT/AmiPi603.img"
cp "$BUILD/overlays/emu68.dtbo" "$OUT/emu68.dtbo"
# A release image must not carry the Cypress Wi-Fi files; they are added by the card builder on the user's machine.
if aarch64-linux-gnu-nm "$BUILD/Emu68.elf" 2>/dev/null | grep -q 'wifi_fw_\(bin\|clm\|txt\)'; then
  echo "Wi-Fi firmware is embedded: not a release image" >&2; exit 1
fi
echo "AmiPi603 firmware: $OUT/AmiPi603.img (Paula clock $PAULA_CLOCK Hz, autostart $AUTOSTART)"

if [ "${PI5:-ON}" = ON ]; then
  # Raspberry Pi 5 (BCM2712, RP1): the configuration of the Pi 5 that booted AmigaOS 4.1, without the
  # diagnostics (interrupt timing trace, a UDP console bound to one workstation). 16 MiB data TLB.
  P5="-DPPC_SO_PROPAGATION=1 -DPPC_SYSTEM_MODE=1 -DPPC_SYSTEM_PVR=0x00070101 -DPPC_TLB_WAYS=8 -DPPC_TLB_SETS_LOG2=13 -DPPC_ITLB_SETS_LOG2=9"
  P5="$P5 -DPPC_STREAM_UNROLL=1 -DPPC_FLAG_OPT=1 -DPPC_BRIDGE=1 -DPPC_BOARD=1 -DBPPC_RAM_SIZE=0x20000000u -DPPC_FAST_INDIRECT=1 -DSD_HIGH_SPEED=0"
  P5="$P5 -DPPC_BRIDGE_LOOP_POLL=1 -DPPC_BRIDGE_INLINE=1 -DPPC_VIRTUAL_DEC=1 -DPI5_TEXT_RO=1"
  P5="$P5 -DPI5_DIAG_HDMI=1 -DPI5_RTG=1 -DPI5_ETH=1 -DPPC_V3D=1 -DPI5_V3D=1 -DPPC_V3D_PREPARE=1"   # the RTG presenter needs the HDMI screen
  P5="$P5 -DPI5_PCM=1 -DPI5_PAULA=1 -DPI5_GEO=1 -DPI5_QPU_GEO=1 -DPI5_TILE_IO=1 -DPI5_SPARSE_COLOR=1 -DPI5_MASK565=1"
  P5="$P5 -DPI5_SCAN_DELTA=1 -DPI5_ARM_COPY565=1"
  # As on the Pi 4: no bridge unit watch, sparse TLB invalidation, the boot partition as unit 1, the Paula clock
  # of the build and the release number for AmiPi603Update
  P5="$P5 -DPPC_BRIDGE_WATCH=0 -DPPC_TLB_SPARSE_INVALIDATE=1 -DPPC_SD_BOOT=1 -DPPC_PAULA_CLOCK_HZ=${PAULA_CLOCK}u"
  if [ -n "${RELEASE:-}" ]; then
    P5="$P5 -DAMIPI603_RELEASE=$(echo "$RELEASE" | awk -F. '{ printf "0x%02x%02x%02x", $1, $2, $3 }')"
  fi
  # The Pi 5's own radio beside the cable: one AmigaOS interface, the cable first (PiWiFi manages the networks)
  P5="$P5 -DPI5_WIFI=1"
  # USB storage (read and write), hubs, keyboards and mice
  P5="$P5 -DPI5_USB=1 -DPI5_USB_PROBE=1 -DPPC_USB=1"
  cmake -S "$ROOT/firmware" -B "$BUILD-pi5" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DTARGET=bcm2712 -DVARIANT=pistorm \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/firmware/toolchains/aarch64-linux-gnu.cmake" \
    -DENABLE_DISASM=OFF -DAMIPI603_SKIP_BOOT_FILES=ON -DWIFI_FIRMWARE_DIR= \
    "-DCMAKE_C_FLAGS=$P5" "-DCMAKE_CXX_FLAGS=$P5" -DBUILD_LABEL=AmiPi603
  cmake --build "$BUILD-pi5"
  # The Pi 5 boot loader takes the gzip kernel as it is (the tested Pi 5 images were all loaded compressed)
  cp "$BUILD-pi5/Emu68.img.gz" "$OUT/AmiPi603-pi5.img"
  # Reproducible: clear the gzip time stamp (bytes 4-7); the compressed data stays as built
  printf '\000\000\000\000' | dd of="$OUT/AmiPi603-pi5.img" bs=1 seek=4 conv=notrunc 2>/dev/null
  echo "AmiPi603 firmware for the Pi 5: $OUT/AmiPi603-pi5.img (Paula clock $PAULA_CLOCK Hz)"
fi
