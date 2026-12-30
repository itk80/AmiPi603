#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# PowerPC engine of the firmware on QEMU: random instruction tests against qemu-ppc, and the privileged tests of
# system.s against system.expected. Needs the tools of docker/Dockerfile.
#   tests/ppc-qemu/run.sh [pi4] [pi5]      engine settings of these kernels, default both
#   SEEDS="1 2 3 4"                        instruction tests to run, 630 per seed
#   BUILD=DIR                              kernels are built there and used again (default build/ppc-qemu)
#   KERNEL=FILE                            test this Emu68.img, built as below, instead of building
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
HERE=$ROOT/tests/ppc-qemu
BUILD=${BUILD:-$ROOT/build/ppc-qemu}
SEEDS=${SEEDS:-1 2 3 4}
CROSS=${PPC_CROSS:-powerpc-linux-gnu-}
mkdir -p "$BUILD"
BUILD=$(CDPATH= cd -- "$BUILD" && pwd)
W=$(mktemp -d "${TMPDIR:-/tmp}/ppc-qemu.XXXXXX")
trap 'rm -rf "$W"' EXIT HUP INT TERM

# Kernels without PiStorm and board. The settings of the engine are those of tools/build/build-firmware.sh.
COMMON="-DPPC_SO_PROPAGATION=1 -DPPC_SYSTEM_MODE=1 -DPPC_SYSTEM_PVR=0x00070101 -DPPC_TLB_WAYS=8 -DPPC_ITLB_SETS_LOG2=9"
COMMON="$COMMON -DPPC_FLAG_OPT=1 -DPPC_STREAM_UNROLL=1 -DPPC_TLB_SPARSE_INVALIDATE=1"
kernel() {
    case $1 in
        pi4) flags="$COMMON -DPPC_TLB_SETS_LOG2=12" ;;
        pi5) flags="$COMMON -DPPC_TLB_SETS_LOG2=13 -DPPC_VIRTUAL_DEC=1" ;;
        *) echo "unknown kernel $1" >&2; exit 2 ;;
    esac
    { cmake -S "$ROOT/firmware" -B "$BUILD/$1" -G Ninja -DCMAKE_BUILD_TYPE=Release -DTARGET=raspi64 \
        -DCMAKE_TOOLCHAIN_FILE="$ROOT/firmware/toolchains/aarch64-linux-gnu.cmake" -DENABLE_DISASM=OFF \
        -DAMIPI603_SKIP_BOOT_FILES=ON -DWIFI_FIRMWARE_DIR= "-DCMAKE_C_FLAGS=$flags" "-DCMAKE_CXX_FLAGS=$flags" &&
      cmake --build "$BUILD/$1"; } > "$BUILD/$1.log" 2>&1 || { tail -20 "$BUILD/$1.log"; echo "FAIL build $1"; exit 1; }
}

rom() {     # directory, options of the assembler
    d=$1; shift
    (cd "$d" && "${CROSS}as" -I"$HERE" -mppc -many "$@" "$HERE/rom.s" -o rom.o &&
        "${CROSS}ld" -Ttext=0xfff00000 rom.o -o rom.elf 2>ld.log && "${CROSS}objcopy" -O binary -j .text rom.elf rom.bin)
}

boot() {    # kernel, ROM, output: until the last line of the ROM, at most LIMIT seconds
    : > "$3"
    qemu-system-aarch64 -M raspi3b -kernel "$1" -dtb "$W/raspi3.dtb" -initrd "$2" -append enable-ppc \
        -serial "file:$3" -display none -monitor none 2> "$3.qemu" &
    pid=$!; n=0
    while kill -0 $pid 2>/dev/null; do
        grep -aq '7fff 00000000' "$3" && break
        n=$((n+1)); [ $n -gt $((${LIMIT:-60}*2)) ] && break
        sleep 0.5
    done
    kill $pid 2>/dev/null || :
    wait $pid 2>/dev/null || :
}

dtc -q -I dts -O dtb "$HERE/raspi3.dts" -o "$W/raspi3.dtb"
mkdir "$W/system"
rom "$W/system" --defsym SYSTEM=1
for seed in $SEEDS; do
    mkdir "$W/$seed"
    (cd "$W/$seed" && python3 "$HERE/programs.py" "$seed" &&
        "${CROSS}as" -mppc -many "$HERE/user.s" -o user.o && "${CROSS}ld" -Ttext=0x10000000 user.o -o user 2>ld.log &&
        qemu-ppc -cpu 603e ./user > expected)
    rom "$W/$seed"
done

if [ -n "${KERNEL:-}" ]; then set -- given; elif [ $# = 0 ]; then set -- pi4 pi5; fi
status=0
for k in "$@"; do
    if [ "$k" = given ]; then image=$KERNEL; else kernel "$k"; image=$BUILD/$k/Emu68.img; fi
    boot "$image" "$W/system/rom.bin" "$W/system/$k"
    printf '%s system: ' "$k"
    python3 "$HERE/compare.py" "$HERE/system.expected" "$W/system/$k" || status=1
    for seed in $SEEDS; do
        boot "$image" "$W/$seed/rom.bin" "$W/$seed/$k"
        printf '%s seed %s: ' "$k" "$seed"
        python3 "$HERE/compare.py" "$W/$seed/expected" "$W/$seed/$k" "$W/$seed/names.txt" || status=1
    done
done
exit $status
