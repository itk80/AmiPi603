#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
out="$root/build/paula-hdmi"
mkdir -p "$out"
src="$root/firmware/src/raspi"
inc="$root/firmware/include"
${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -fno-sanitize-recover=all -I"$root/firmware/src/pistorm" "$here/bus_test.c" -o "$out/bus_test"
"$out/bus_test"
${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined -DPPC_PAULA_PS16=1 \
    -fno-sanitize-recover=all -I"$root/firmware/src/pistorm" "$here/bus_test.c" -o "$out/bus_test16"
"$out/bus_test16"
for test in model_test render drift box_test alias_render filter_probe; do
    ${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
        -fno-sanitize-recover=all -DPAULA_HOST_TEST -I"$src" -I"$inc" \
        "$here/$test.c" "$src/paula_model.c" "$src/paula_filter.c" -lm -o "$out/$test"
done
"$out/model_test"
"$out/box_test"
${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -fno-sanitize-recover=all -DPAULA_HOST_TEST -DPPC_BOARD=1 -DPPC_PAULA_HDMI=1 \
    -DPPC_HDMI_AUDIO=1 -I"$src" -I"$inc" "$here/stage_c_render.c" \
    "$src/paula_model.c" "$src/paula_filter.c" "$src/paula_hdmi.c" "$src/audio_perf.c" -o "$out/stage_c_render"
for test in stage_c_batch modes_test ordering_test; do
    source="$test"; flags=
    if [ "$test" = stage_c_batch ]; then source=stage_c_render; flags=-DPAULA_BATCH_TEST; fi
    worker="$src/paula_hdmi.c"
    if [ "$test" = ordering_test ]; then worker=; fi
    ${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined -pthread \
        -fno-sanitize-recover=all -DPAULA_HOST_TEST -DPPC_BOARD=1 -DPPC_PAULA_HDMI=1 -DPPC_HDMI_AUDIO=1 $flags \
        -I"$src" -I"$inc" "$here/$source.c" "$src/paula_model.c" "$src/paula_filter.c" \
        $worker "$src/audio_perf.c" -o "$out/$test"
    if [ "$test" != stage_c_batch ]; then "$out/$test"; fi
done
${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DAUDIO_PERF_HOST_TEST -I"$src" -I"$inc" \
    "$here/perf_test.c" "$src/audio_perf.c" -o "$out/perf_test"
"$out/perf_test"
python3 -B "$here/golden.py" "$out"
python3 -B "$here/alias_test.py" "$out"
python3 -B "$here/filter_test.py" "$out"
for feature in 0 1; do
    clang --target=aarch64_be-none-elf -ffreestanding -mgeneral-regs-only -fno-builtin \
        -mno-outline-atomics -std=gnu11 -O2 -Wall -Wextra -Werror \
        -DPPC_BOARD=1 -DPPC_PAULA_HDMI="$feature" -I"$inc" -I"$src" \
        -c "$src/paula_model.c" -o "$out/paula_model-$feature.o"
done
printf '%s\n' 'PASS AArch64 big-endian model compiled ON/OFF, general registers only'
${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -fno-sanitize-recover=all -DPAULA_HOST_TEST -DHDMI_AUDIO_HOST_TEST \
    -DPPC_BOARD=1 -DPPC_PAULA_HDMI=1 -DPPC_HDMI_AUDIO=1 -I"$src" -I"$inc" \
    "$here/integration_test.c" "$src/paula_model.c" "$src/paula_filter.c" "$src/paula_hdmi.c" \
    "$src/audio_perf.c" "$src/hdmi_audio.c" "$src/hdmi_audio_signal.c" "$src/hdmi_audio_dma.c" -o "$out/integration"
"$out/integration"
for boot in 0 1; do
    ${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
        -fno-sanitize-recover=all -DPAULA_HOST_TEST -DHDMI_AUDIO_HOST_TEST -DPAULA_DMA_TEST -DPPC_PAULA_CLOCK_HZ=3579545 \
        -DPPC_BOARD=1 -DPPC_PAULA_HDMI=1 -DPPC_HDMI_AUDIO=1 -DPPC_PAULA_HDMI_AUTOSTART="$boot" \
        -I"$src" -I"$inc" "$here/../hdmi-audio/dma_test.c" \
        "$src/paula_model.c" "$src/paula_filter.c" "$src/paula_hdmi.c" \
        "$src/audio_perf.c" "$src/hdmi_audio.c" "$src/hdmi_audio_signal.c" "$src/hdmi_audio_dma.c" -o "$out/dma-resume-$boot"
    "$out/dma-resume-$boot"
done
"$out/dma-resume-1" cancel
python3 -B "$here/client_test.py"
python3 -B "$here/measurement_test.py"
python3 -B "$here/compile_check.py" "$out"
