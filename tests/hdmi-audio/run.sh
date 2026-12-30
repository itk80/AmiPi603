#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/hdmi-audio.XXXXXX")
trap 'rm -rf "$build"' EXIT HUP INT TERM
compiler=${CC:-cc}
src="$root/firmware/src/raspi"
inc="$root/firmware/include"
"$compiler" -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -fno-sanitize-recover=all -DHDMI_AUDIO_HOST_TEST -I"$src" -I"$inc" \
    "$here/signal_test.c" "$src/hdmi_audio_signal.c" -lm -o "$build/signal"
"$build/signal"
"$compiler" -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -fno-sanitize-recover=all -DHDMI_AUDIO_HOST_TEST -I"$src" -I"$inc" \
    "$here/driver_test.c" "$src/audio_perf.c" "$src/hdmi_audio.c" "$src/hdmi_audio_signal.c" "$src/hdmi_audio_dma.c" -o "$build/driver"
"$build/driver"
"$compiler" -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -fno-sanitize-recover=all -DHDMI_AUDIO_HOST_TEST -DPPC_BOARD=1 -DPPC_PAULA_HDMI=1 -I"$src" -I"$inc" \
    "$here/dma_test.c" "$src/audio_perf.c" "$src/hdmi_audio.c" "$src/hdmi_audio_signal.c" "$src/hdmi_audio_dma.c" -o "$build/dma"
"$build/dma"
for variant in forced-polled no-fallback; do
    flags=-DPPC_HDMI_AUDIO_DMA=0
    test=driver_test
    if [ "$variant" = no-fallback ]; then flags=-DPPC_HDMI_AUDIO_POLL_FALLBACK=0; test=fallback_test; fi
    "$compiler" -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
        -fno-sanitize-recover=all -DHDMI_AUDIO_HOST_TEST $flags -I"$src" -I"$inc" \
        "$here/$test.c" "$src/audio_perf.c" "$src/hdmi_audio.c" "$src/hdmi_audio_signal.c" "$src/hdmi_audio_dma.c" -o "$build/$variant"
    "$build/$variant"
done
python3 -B "$here/client_test.py"
python3 -B "$here/integration_test.py"
# This check is mandatory; fail rather than report a pass when Clang is absent.
for feature in 0 1; do
    for source in hdmi_audio hdmi_audio_signal hdmi_audio_dma audio_perf; do
        clang --target=aarch64_be-none-elf -ffreestanding -mgeneral-regs-only -fno-builtin \
            -mno-outline-atomics -std=gnu11 -O2 -Wall -Wextra -Werror \
            -DPPC_BOARD=1 -DPPC_HDMI_AUDIO="$feature" -I"$inc" -I"$src" \
            -c "$src/$source.c" -o "$build/$source-$feature.o"
    done
done
printf '%s\n' 'PASS AArch64 big-endian firmware sources compiled, feature ON and OFF, general registers only'

# Compile the modified call sites too. These existing files use GCC global
# q19..q26 variables: skip only their declarations for Clang, like tests/v3d.
python3 -B "$here/elf_check.py" "$build"
if [ -r "$inc/nodes.h" ] && [ -r "$inc/lists.h" ]; then
# ps_protocol.c includes the stealth FPGA image, which CMake turns into a header: a stand-in is enough to compile it.
printf 'static const unsigned char firmware_ps32_stealth_bin_gz[] = {0};\nstatic const unsigned int firmware_ps32_stealth_bin_gz_len = 1;\n' \
    > "$build/firmware_ps32_stealth.bin.gz.h"
for feature in 0 1; do
    for source in raspi/rc raspi/support_rpi pistorm/ps_protocol; do
        clang --target=aarch64_be-none-elf -ffreestanding -fno-builtin -mno-outline-atomics \
            -std=gnu23 -O2 -Wall -Wextra -Werror -Wno-asm-operand-widths -Wno-unused-function \
            -D_REGLOCK_H -DPISTORM -DPISTORM_ANY_MODEL -DPPC_BOARD=1 -DPPC_HDMI_AUDIO="$feature" \
            -I"$inc" -I"$src" -I"$root/firmware/src/pistorm" -I"$build" -I"$root/firmware/external/libdeflate" \
            -c "$root/firmware/src/$source.c" -o "$build/$(basename "$source")-$feature.o"
    done
done
printf '%s\n' 'PASS AArch64 BE modified call sites ON/OFF (Clang RegLock workaround; existing asm-width/unused warnings suppressed)'

else
    printf '%s\n' 'SKIP audio firmware call-site compile: inherited list headers withheld pending licence review'
fi

# The yielding V3D call sites must compile with audio both present and removed.
for feature in 0 1; do
    for source in raspi/v3d boards/rtg3d_v3d raspi/v3d_job; do
        if [ "$source" = raspi/v3d ] && { [ ! -r "$inc/nodes.h" ] || [ ! -r "$inc/lists.h" ]; }; then
            printf '%s\n' 'SKIP V3D worker audio compile: inherited list headers withheld pending licence review'
            continue
        fi
        flags=-mgeneral-regs-only
        if [ "$source" = raspi/v3d ]; then flags=; fi
        clang --target=aarch64_be-none-elf -ffreestanding -fno-builtin -mno-outline-atomics \
            -std=gnu11 -O2 -Wall -Wextra -Werror $flags -D_REGLOCK_H -DPPC_BOARD=1 -DPPC_V3D=1 \
            -DPPC_HDMI_AUDIO="$feature" -I"$inc" -I"$src" \
            -c "$root/firmware/src/$source.c" -o "$build/$(basename "$source")-audio-$feature.o"
    done
done
printf '%s\n' 'PASS available AArch64 BE V3D render-yield call sites, HDMI audio ON/OFF'
