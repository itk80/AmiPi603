/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
/* Reserved uncached PA 3d000000..3d1fffff: telemetry and PiStorm ring
 * below arena 0, SWD and fan before GEM, arena 1 above GEM. */
#define PI5_USB0_PA 0x3d030000u
#define PI5_USB1_PA 0x3d1b0000u
#define PI5_USB_BYTES 0x50000u

static inline uint64_t pi5_usb_dma_range(uintptr_t start, uintptr_t ptr, size_t n,
                                         uint32_t pa)
{
    if (!n || ptr < start || ptr-start >= PI5_USB_BYTES || n > PI5_USB_BYTES-(ptr-start))
        return 0;
    return BCM2712_RP1_AXI_HOST_DRAM_BASE + pa + (ptr-start);
}

/* Each UsbPlatform advertises a 64 KiB register window. Use the fixed
 * BAR offset rather than a writable cached pointer to the register base. */
static inline uintptr_t pi5_usb_register(uintptr_t bar, const void *ctx,
                                         const void *a, const void *b, uint32_t reg)
{
    if (!ctx || (reg & 3u) || reg > 65536u - sizeof(uint32_t)) return 0;
    if (ctx == a) return bar + 0x200000u + reg;
    if (ctx == b) return bar + 0x300000u + reg;
    return 0;
}
