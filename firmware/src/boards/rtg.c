/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    HDMI output for the PPC guest (AmigaOS 4, Picasso96) of the Blizzard PPC model.

    The guest draws into 16MB of its own memory. Its driver (AmigaPPC drivers/rtg) tells where that memory is, page
    by page, and which part of it is on the screen; this file copies that part to the framebuffer of the firmware.
    The copying is done by the core of the 68k while the board holds the 68k in reset, which is what AmigaOS 4 does
    for good: BPPCHold68k() calls RTGFrame() instead of sleeping.

    Registers at 0x00f70100, 32-bit big-endian accesses of the PPC:

        0x100  read: 'APRG'
        0x104  write: number of the 4K page of the video memory the next write to 0x108 is about
        0x108  write: effective address of that page. read: 1 if the last one was taken, 0 if the guest has to
               touch the page and write again
        0x10c  width << 16 | height         0x110  bits per pixel, 16 (R5G6B5, little-endian) or 32 (B8G8R8A8)
        0x114  bytes per row                0x118  offset of the first visible pixel in the video memory
        0x11c  write: 1 = show what 0x10c-0x118 describe, 0 = stop

    Drawing, done here by native code instead of translated code of the guest. Offsets are into the video memory:

        0x120  source                       0x124  destination
        0x128  bytes per row of the source  0x12c  bytes per row of the destination
        0x130  bytes of a row to do         0x134  rows
        0x138  value to fill with, as the PPC would store it (16 or 32 bits)
        0x13c  write: 1 = copy (the areas may overlap), 2 = fill with 16-bit values, 3 = fill with 32-bit values,
               4 = invert. read: 1 if the last one was done, 0 if it was outside the video memory (do it yourself)

        0x140  existing DRAW_STATS diagnostics (preserved)
        0x144  3D command buffer effective address
        0x148  write: byte length, execute synchronously; read: last submitted length
        0x14c  3D status: zero = success, otherwise command index << 8 | reason
        0x150  write: query selector; read: protocol version/limit (rtg3d_protocol.h)
        0x160  Pi 5 read: 'TEMP'
        0x164  Pi 5 read: signed SoC millidegrees Celsius, INT32_MIN if invalid

    full copy of every frame through the cached mapping of the framebuffer, no vertical sync. Dirty
    rectangles or handing the memory of the guest to the firmware directly if it is too slow.
*/

#include "config.h"
#if PI5_TRANSFER_TRACE
#include <emu68/ppc/transfer_trace.h>
#endif

#if PPC_BOARD && PPC_PAULA_HDMI
#include "../raspi/paula_hdmi.h"
#endif

#if PPC_BOARD && (!defined(BCM2712) || PI5_RTG)

#include <stdint.h>
#include "support.h"
#include "support_rpi.h"
#include "rtg3d.h"
#if PPC_RTG_STAT
#include "tlsf.h"
#endif
#if PPC_V3D
#include "rtg3d_v3d.h"
#endif


#if PI5_TRANSFER_TRACE
struct TransferTrace xfer;
#endif
#define PAGES 4096

extern void *PPCMMUHostAddress(uint32_t ea, int write);
#if PI5_RTG
#include "ppc_rtg.h"
#include "bcm2712_fan.h"
#if PI5_PCM
#include "pi5_pcm.h"
#include "pi5_paula.h"
#endif
#if PI5_GEO
#include "pi5_geo.h"
static uint32_t geoStatus;
#endif
extern void pi5_rtg_frame(const struct Pi5View *v, uint8_t *const *pages);
extern void pi5_rtg_stop(void);
#else
extern uint32_t display_depth;
#endif

struct view { uint32_t size, depth, pitch, offset, enable; };

static uint8_t *pages[PAGES];
static uint32_t page_index, page_ok;
static struct view pending, active;
/* 8-bit screens: the palette of the guest as RGB565, set through the port (0x80 index, 0x84 colour) */
static uint16_t palette565[256];
static uint32_t palette_index;
#define RTG_CLUT_ID 0x434c5554  /* "CLUT" at 0x88: this firmware shows 8-bit screens */
static volatile uint32_t seq;
static uint32_t draw[7];
static uint32_t draw_ok;
static uint32_t command_address, command_bytes, command_status, query_selector;

enum { DRAW_SRC, DRAW_DST, DRAW_SRC_PITCH, DRAW_DST_PITCH, DRAW_BYTES, DRAW_ROWS, DRAW_VALUE };

/* The piece of a row at offset `at` which is in one page: its address (NULL: page not reported) and length */
static uint8_t *piece(uint32_t at, uint32_t *n)
{
    if (*n > 4096 - (at & 4095)) *n = 4096 - (at & 4095);
    return pages[at >> 12] ? pages[at >> 12] + (at & 4095) : NULL;
}

#ifndef PREFETCH
#define PREFETCH 384    /* bytes ahead of the read; measured on a Pi 4, see research/STATUS.md 2026-12-19 */
#endif
#ifndef BCM2712
/*
 * Copies for areas which may overlap by any distance: 32 bytes are read before they are written, so going up
 * is right for a destination below the source and going down for one above it. (memmove of support.c goes
 * byte by byte when the two are less than 16 bytes apart, which is what scrolling by a pixel is.)
 */
static void copy_up(uint8_t *d, const uint8_t *s, uint32_t n)
{
    for (; n >= 32; d += 32, s += 32, n -= 32) {
        uint64_t a, b, c, e;
        __builtin_prefetch(s + PREFETCH);
        __builtin_memcpy(&a, s, 8); __builtin_memcpy(&b, s + 8, 8); __builtin_memcpy(&c, s + 16, 8); __builtin_memcpy(&e, s + 24, 8);
        __builtin_memcpy(d, &a, 8); __builtin_memcpy(d + 8, &b, 8); __builtin_memcpy(d + 16, &c, 8); __builtin_memcpy(d + 24, &e, 8);
    }
    for (; n; n--) { *(volatile uint8_t *)d = *s; d++; s++; }
}
static void copy_down(uint8_t *d, const uint8_t *s, uint32_t n)
{
    for (d += n, s += n; n >= 32; n -= 32) {
        uint64_t a, b, c, e;
        d -= 32; s -= 32;
        __builtin_prefetch(s - PREFETCH);
        __builtin_memcpy(&a, s, 8); __builtin_memcpy(&b, s + 8, 8); __builtin_memcpy(&c, s + 16, 8); __builtin_memcpy(&e, s + 24, 8);
        __builtin_memcpy(d, &a, 8); __builtin_memcpy(d + 8, &b, 8); __builtin_memcpy(d + 16, &c, 8); __builtin_memcpy(d + 24, &e, 8);
    }
    for (; n; n--) { d--; s--; *(volatile uint8_t *)d = *s; }
}
#else
/* Keep the reference selectable only in transfer diagnostics. */
#if PI5_TRANSFER_TRACE || PI5_DRAW_TEST
static unsigned stream_rows;
#else
#define stream_rows 0
#endif

/* Rectangles often move down by several scanlines. Process the rows
 * bottom-up in that case, but copy each disjoint pair of spans forwards.
 * The firmware memmove otherwise walks backwards according to physical
 * address order, which is unrelated to the order of guest pages. */
static inline void copy_span(uint8_t *to, const uint8_t *from, uint32_t n)
{
    const uintptr_t d = (uintptr_t)to, s = (uintptr_t)from;
    if (d == s) return;
    if ((d > s ? d - s : s - d) < n) {
        memmove(to, from, n);
        return;
    }
    /* Disjoint spans only. Align the stores, keep all prefetch addresses
     * within the current pair of mapped pages and avoid live SIMD registers. */
    if (stream_rows && n >= 512) {
        uint32_t head = (-(uintptr_t)to) & 63;
        if (head) {
            __builtin_memcpy(to, from, 64);
            to += head; from += head; n -= head;
        }
        while (n >= 512) {
            __builtin_prefetch(from + 384, 0, 0);
            __builtin_prefetch(to + 384, 1, 0);
            __builtin_memcpy(to, from, 128);
            to += 128; from += 128; n -= 128;
        }
    }
    while (n >= 64) {
        __builtin_memcpy(to, from, 64);
        to += 64;
        from += 64;
        n -= 64;
    }
    if (n) memcpy(to, from, n);
}

/* Use integer pairs: translated code can have live SIMD registers here. */
static inline void fill_span(uint8_t *dst, uint32_t n, uint32_t pen, int half)
{
    uint32_t pair = half ? (pen & 65535) * 0x10001u : pen;
    uint64_t wide = ((uint64_t)pair << 32) | pair;
    if (stream_rows && n >= 512) {
        uint32_t head = (-(uintptr_t)dst) & 63;
        if (head) {
            for (unsigned i = 0; i < 64; i += 8) __builtin_memcpy(dst + i, &wide, 8);
            dst += head; n -= head;
        }
        while (n >= 512) {
            __builtin_prefetch(dst + 384, 1, 0);
            for (unsigned i = 0; i < 128; i += 8) __builtin_memcpy(dst + i, &wide, 8);
            dst += 128; n -= 128;
        }
    }
    while (n >= 64) {
        for (unsigned i = 0; i < 64; i += 8) __builtin_memcpy(dst + i, &wide, 8);
        n -= 64;
        dst += 64;
    }
    while (n >= 8) { __builtin_memcpy(dst, &wide, 8); n -= 8; dst += 8; }
    if (n >= 4) { __builtin_memcpy(dst, &pair, 4); n -= 4; dst += 4; }
    if (n) { uint16_t last = pen; __builtin_memcpy(dst, &last, 2); }
}
#endif

static int drawing(uint32_t op)
{
    const uint32_t bytes = draw[DRAW_BYTES], rows = draw[DRAW_ROWS];
    const uint64_t limit = (uint64_t)PAGES * 4096;
    const int copy = op == 1;
    int bottom_up = 0;

    if (op < 1 || op > 4 || !bytes || !rows || bytes > 0x10000 || rows > 0x10000 ||
        draw[DRAW_DST] + (uint64_t)(rows - 1) * draw[DRAW_DST_PITCH] + bytes > limit ||
        (copy && draw[DRAW_SRC] + (uint64_t)(rows - 1) * draw[DRAW_SRC_PITCH] + bytes > limit) ||
        /* rows of a rectangle do not run into each other */
        (rows > 1 && (bytes > draw[DRAW_DST_PITCH] || (copy && bytes > draw[DRAW_SRC_PITCH]))) ||
        (op == 2 && ((bytes | draw[DRAW_DST] | draw[DRAW_DST_PITCH]) & 1)) ||
        (op == 3 && ((bytes | draw[DRAW_DST] | draw[DRAW_DST_PITCH]) & 3)))
        return 0;

    /* Nothing is done unless all of it can be: every page is there, and areas which overlap have the same pitch */
    {
        const uint32_t d0 = draw[DRAW_DST], d1 = d0 + (rows - 1) * draw[DRAW_DST_PITCH] + bytes;
        const uint32_t s0 = draw[DRAW_SRC], s1 = s0 + (rows - 1) * draw[DRAW_SRC_PITCH] + bytes;

        for (uint32_t p = d0 >> 12; p <= (d1 - 1) >> 12; p++) if (!pages[p]) return 0;
        if (copy) {
            for (uint32_t p = s0 >> 12; p <= (s1 - 1) >> 12; p++) if (!pages[p]) return 0;
            if (draw[DRAW_SRC_PITCH] != draw[DRAW_DST_PITCH] && s0 < d1 && d0 < s1) return 0;
            bottom_up = d0 > s0 && d0 < s1;
        }
    }

    for (uint32_t i = 0; i < rows; i++)
    {
        const uint32_t y = bottom_up ? rows - 1 - i : i;
        uint32_t d = draw[DRAW_DST] + y * draw[DRAW_DST_PITCH], s = draw[DRAW_SRC] + y * draw[DRAW_SRC_PITCH];
        const int back = bottom_up && d - s < bytes;
        uint32_t left = bytes;

        while (left)
        {
            uint32_t n = left;
            uint8_t *to, *from = NULL;

            if (back) {
                /* the piece which ends where the rest ends, in one page on both sides */
                if (n > ((d + left - 1) & 4095) + 1) n = ((d + left - 1) & 4095) + 1;
                if (n > ((s + left - 1) & 4095) + 1) n = ((s + left - 1) & 4095) + 1;
                to = piece(d + left - n, &n);
                from = piece(s + left - n, &n);
            } else {
                to = piece(d, &n);
                if (copy) from = piece(s, &n);
            }

            if (to && (from || !copy)) {
                if (copy && left == bytes)
                    for (int k = 0; k < PREFETCH; k += 64)
                        __builtin_prefetch(back ? from + n - 1 - draw[DRAW_SRC_PITCH] - k : from + draw[DRAW_SRC_PITCH] + k);
                if (copy)
#ifdef BCM2712
                    copy_span(to, from, n);
                else if (op == 2 || op == 3)
                    fill_span(to, n, draw[DRAW_VALUE], op == 2);
#else
                    (back ? copy_down : copy_up)(to, from, n);
                else if (op == 2)
                    for (uint32_t k = 0; k < n; k += 2) *(uint16_t *)(to + k) = draw[DRAW_VALUE];
                else if (op == 3)
                    for (uint32_t k = 0; k < n; k += 4) *(uint32_t *)(to + k) = draw[DRAW_VALUE];
#endif
                else
                    for (uint32_t k = 0; k < n; k++) to[k] = ~to[k];
            }
            if (!back) { d += n; s += n; }
            left -= n;
        }
    }
    return 1;
}

uint32_t RTGPort(uint32_t offset, int size, int write, uint32_t value)
{
    if (size != 4)
        return 0;
    switch (offset & 0xfc)
    {
        case 0x00: return 0x41505247;
#if PI5_RTG
#if PI5_V3D
#if PI5_RTG_PROFILE
        case 0xcc: return write ? 0 : 0x54494d31; /* TIM1 */
        case 0xc8: {
            static uint32_t guest_ticks;
            if (write) guest_ticks = value;
            return guest_ticks;
        }
#endif
#if PI5_GEO
        case 0xd4: return write ? 0 : GEO_ID;
        case 0xd8:
            if (write) {
                /* As for the software rasterizer, preserve live guest FP state. */
                uint64_t keep[16], fpsr, fpcr;
                __asm__ volatile("stp q20, q21, [%2]\n stp q22, q23, [%2, #32]\n stp q24, q25, [%2, #64]\n str q26, [%2, #96]\n"
                                 "mrs %0, FPSR\n mrs %1, FPCR" : "=&r"(fpsr), "=&r"(fpcr) : "r"(keep) : "memory");
                __asm__ volatile("msr FPCR, xzr");      /* round to nearest for geometry, whatever the guest has set */
                geoStatus = geoRun(value, PPCMMUHostAddress);
                __asm__ volatile("ldp q20, q21, [%0]\n ldp q22, q23, [%0, #32]\n ldp q24, q25, [%0, #64]\n ldr q26, [%0, #96]\n"
                                 "msr FPSR, %1\n msr FPCR, %2" : : "r"(keep), "r"(fpsr), "r"(fpcr) : "v20", "v21", "v22", "v23", "v24", "v25", "v26");
            }
            return geoStatus;
#endif
#if PI5_PCM
#if PI5_PAULA
        case 0xec: return write ? 0 : PA5_ID;
#endif
        case 0xdc: case 0xe0: case 0xe4: case 0xe8:
            return pi5PcmPort(0x100 | (offset & 0xfc), write, value);
#endif
        case 0xd0: return write ? 0 : 0x43353652; /* C56R: one guest retry */
        case 0xa0: return write ? 0 : 0x43353635; /* C565 */
        case 0xa4: case 0xa8: case 0xac: case 0xb0: case 0xb4: case 0xb8: case 0xbc: case 0xc0:
        case 0xc4: {
            static unsigned comp[9];
            unsigned index = ((offset & 0xfc) - 0xa4) / 4;
            if (write) {
                comp[index] = value;
                if (index == 8) comp[8] = rtgComposite(comp, PPCMMUHostAddress, pages);
            }
            return comp[index];
        }
#endif
        case 0x54: case 0x58: case 0x5c: {
            extern uint32_t pi5_rtg_info(unsigned);
            return write ? 0 : pi5_rtg_info(offset & 0xfc);
        }
#endif
        case 0x04: if (write) page_index = value; return page_index;
        case 0x08:
            if (write) {
                uint8_t *host = page_index < PAGES ? PPCMMUHostAddress(value & ~4095u, 0) : NULL;
                page_ok = host != NULL;
                if (host) pages[page_index] = host;
            }
            return page_ok;
        case 0x0c: if (write) pending.size = value; return pending.size;
        case 0x10: if (write) pending.depth = value; return pending.depth;
        case 0x14: if (write) pending.pitch = value; return pending.pitch;
        case 0x18: if (write) pending.offset = value; return pending.offset;
        case 0x1c:
            if (write) {
                pending.enable = value & 1;
#if PPC_BOARD && PPC_PAULA_HDMI
                if (!pending.enable) { paulaHdmiGuestDisplay(0); }
#endif
                seq++;
                active = pending;
                seq++;
#if PI5_RTG
                __asm__ volatile("dsb ishst; sev" ::: "memory");
#endif
            }
            return active.enable;
        case 0x20: case 0x24: case 0x28: case 0x2c: case 0x30: case 0x34: case 0x38:
            if (write) draw[((offset & 0xfc) - 0x20) / 4] = value;
            return draw[((offset & 0xfc) - 0x20) / 4];
        case 0x3c:
            if (write) {
                static uint32_t count;
#if PPC_RTG_STAT
                /* diagnostic: time spent here per kind of operation, a line a second while there is drawing */
                static uint64_t n[4], bytes[4], ticks[4], last;
                uint64_t t0, t1, hz;
                const int kind = value == 1 ? (draw[DRAW_DST] > draw[DRAW_SRC] ? 1 : 0) : value == 4 ? 3 : 2;
                asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
                draw_ok = drawing(value);
                asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t1));
                asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(hz));
                n[kind]++; bytes[kind] += (uint64_t)draw[DRAW_BYTES] * draw[DRAW_ROWS]; ticks[kind] += t1 - t0;
                if (t1 - last > hz) {
                    for (int k = 0; k < 4; k++) if (n[k]) {
                        kprintf("[RTG] stat %d: %d ops %d KB %d us (%d x %d)\n", k, (uint32_t)n[k], (uint32_t)(bytes[k] >> 10),
                                (uint32_t)(ticks[k] * 1000000 / hz), draw[DRAW_BYTES], draw[DRAW_ROWS]);
                        n[k] = bytes[k] = ticks[k] = 0;
                    }
                    last = t1;
                }
#else
#if PI5_TRANSFER_TRACE
                uint32_t started = tr_now();
#endif
                draw_ok = drawing(value);
#if PI5_TRANSFER_TRACE
                xfer.draws++; xfer.draw_ticks += tr_now()-started;
                if (xfer.step && value<=4) xfer.stats[7+value]++;
#endif
#endif
                /* a sign of life in the log: at 1, 2, 4, ... operations */
                if (draw_ok && !(count & (count + 1)))
                    kprintf("[RTG] drawing: operation %d (%d: %d bytes x %d rows)\n", count + 1, value, draw[DRAW_BYTES], draw[DRAW_ROWS]);
                count += draw_ok;
            }
            return draw_ok;
        case 0x40:
            /* diagnostics of the driver built with DRAW_STATS: a code for each call it left to the software */
            if (write) {
                static uint32_t codes[32], counts[32];
                int i = 0;
                while (i < 31 && counts[i] && codes[i] != value) i++;
                codes[i] = value;
                if (!(counts[i] & (counts[i] + 1)))
                    kprintf("[RTG] software: code %08x, %d times\n", value, counts[i] + 1);
                counts[i]++;
            }
            return 0;
        case 0x44:
            if (write) { command_address = value; }
            return command_address;
        case 0x48:
            if (write) {
                command_bytes = value;
#if PPC_V3D
                command_status = rtg3dV3dExecute(command_address, value, PPCMMUHostAddress, pages);
#else
                /* runs on the PPC core; move to a worker core when measured. */
                /*
                    This runs in the middle of translated PPC code, whose exception entry keeps v0-v7, v16-v19 and
                    v27-v31 only. The rasterizer computes in floating point: the compiler takes v20-v26 for it and
                    the host FPSR collects exception flags which translated code would read as its own.
                */
                uint64_t keep[16], fpsr, fpcr;
                __asm__ volatile("stp q20, q21, [%2]\n stp q22, q23, [%2, #32]\n stp q24, q25, [%2, #64]\n str q26, [%2, #96]\n"
                                 "mrs %0, FPSR\n mrs %1, FPCR" : "=&r"(fpsr), "=&r"(fpcr) : "r"(keep) : "memory");
                __asm__ volatile("msr FPCR, xzr");      /* round to nearest for the rasterizer, whatever the guest has set */
                command_status = rtg3dExecute(command_address, value, PPCMMUHostAddress, pages);
                __asm__ volatile("ldp q20, q21, [%0]\n ldp q22, q23, [%0, #32]\n ldp q24, q25, [%0, #64]\n ldr q26, [%0, #96]\n"
                                 "msr FPSR, %1\n msr FPCR, %2" : : "r"(keep), "r"(fpsr), "r"(fpcr) : "v20", "v21", "v22", "v23", "v24", "v25", "v26");
#endif
            }
            return command_bytes;
        case 0x4c: return command_status;
        case 0x80: if (write) palette_index = value & 255; return palette_index;
        case 0x84:
            if (write) {
                /* 0x00RRGGBB; the index steps on, so a run of colours is one index and many colours */
                palette565[palette_index & 255] = ((value >> 8) & 0xf800) | ((value >> 5) & 0x07e0) | ((value >> 3) & 0x001f);
                palette_index = (palette_index + 1) & 255;
            }
            return 0;
        case 0x88: return RTG_CLUT_ID;
        case 0x50:
            if (write) { query_selector = value; }
#if PI5_TRANSFER_TRACE
            if (!write && (query_selector==0x7504 || query_selector==0x7505)) {
                stream_rows = query_selector & 1;
                return stream_rows;
            }
            if (!write && ((query_selector>=TR_ID && query_selector<=TR_RATE) ||
                           (query_selector>=0x7510 && query_selector<0x751c) ||
                           (query_selector>=TR_DATA && query_selector<TR_DATA+TR_ROWS*TR_WIDTH))) {
                uint64_t hz;
                __asm__ volatile("mrs %0, CNTFRQ_EL0":"=r"(hz));
                return tr_read(&xfer,query_selector,hz);
            }
#endif

#if PI5_MMU_PROFILE
            if (query_selector >= 0x7400 && query_selector <= 0x7480) {
                extern uint32_t pi5_mmu_query(unsigned);
                return write ? 0 : pi5_mmu_query(query_selector);
            }
#endif
#if PPC_V3D
            return rtg3dV3dQuery(query_selector);
#else
            return rtg3dQuery(query_selector);
#endif
    }
    return 0;
}

void RTGReset(void)
{
#if PI5_GEO
    geoStatus = GEO_NONE;
#endif
#if PI5_RTG
    pi5_rtg_stop();
#endif
#if PPC_BOARD && PPC_PAULA_HDMI
    paulaHdmiGuestDisplay(0);
#endif
#if PPC_V3D
    rtg3dV3dReset();
#else
    rtg3dReset();
#endif
    command_address = command_bytes = command_status = query_selector = 0;
    seq++;
    active.enable = pending.enable = 0;
    seq++;
}

static uint64_t now_us(void)
{
    uint64_t count, freq;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(count));
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    return count / (freq / 1000000);
}

#ifdef BCM2712
/* Board port 0x0600 (Pi 5): SoC temperature and the Active Cooler, read only. The offsets are those the RTG port
   used before the ports of both Pis were brought into one map; the RTG port keeps 0x80..0x88 for the palette. */
uint32_t Pi5SensorPort(uint32_t offset, int size, int write)
{
    if (size != 4 || write) return 0;
    switch (offset & 0xfc) {
        case 0x00: return 0x53454e53u;                          /* SENS */
        case 0x60: return 0x54454d50u;                          /* TEMP */
        case 0x64: return (uint32_t)bcm2712_temp_mc();
        case 0x68: return 0x5046414eu;                          /* PFAN */
        case 0x6c: case 0x70: case 0x74: case 0x78: case 0x7c:
        case 0x80: case 0x84: case 0x88: case 0x8c: case 0x90:
        case 0x94: case 0x98: case 0x9c:
            return bcm2712_fan_info(offset & 0xfc);
    }
    return 0;
}
#endif

/*
    Remote console (screenshot without the guest): pixels of what is on the screen, read from the guest's video
    memory as RTGFrame() reads it. Row y, from column x, count pixels, every step-th one. out gets the width and the
    height (2 bytes each), the depth (1 byte), then the pixels as the guest keeps them (2 or 4 bytes). Returns the
    bytes written; 5 when nothing is on the screen or the row is outside it.
*/
uint32_t RTGShot(uint32_t y, uint32_t x, uint32_t count, uint32_t step, uint8_t *out, uint32_t max)
{
    struct view v;
    uint32_t s, k = 5;

    do {
        s = seq;
        v = active;
    } while ((s & 1) || s != seq);

    const uint32_t width = v.size >> 16, height = v.size & 0xffff, bpp = v.depth / 8;
    out[0] = width >> 8; out[1] = width; out[2] = height >> 8; out[3] = height; out[4] = bpp == 1 ? 16 : v.depth;
    if (!v.enable || (bpp != 1 && bpp != 2 && bpp != 4) || y >= height || !step)
        return k;
    if (bpp == 1) {
        /* 8-bit screens come as RGB565 through the palette, as on HDMI */
        for (; count && x < width && k + 2 <= max; count--, x += step) {
            const uint64_t at = v.offset + (uint64_t)y * v.pitch + x;
            const uint8_t *page = at < (uint64_t)PAGES * 4096 ? pages[at >> 12] : NULL;
            const uint16_t c = page ? palette565[page[at & 4095]] : 0;
            out[k++] = c; out[k++] = c >> 8;
        }
        return k;
    }
    for (; count && x < width && k + bpp <= max; count--, x += step) {
        const uint64_t src = v.offset + (uint64_t)y * v.pitch + (uint64_t)x * bpp;
        for (uint32_t b = 0; b < bpp; b++) {
            const uint64_t at = src + b;
            const uint8_t *page = at < (uint64_t)PAGES * 4096 ? pages[at >> 12] : NULL;
            out[k++] = page ? page[at & 4095] : 0;
        }
    }
    return k;
}

/* On the core of the 68k while it is held. 0: nothing to show, the caller may sleep */
int RTGFrame(void)
{
#if !PI5_RTG
    static struct view shown;
    static uint8_t *fb;
    static uint32_t fb_pitch;
    uint32_t width, height, row;
#endif
    static uint64_t next;
    struct view v;
    uint32_t s;
    uint64_t start;

    do {
        s = seq;
        v = active;
    } while ((s & 1) || s != seq);

    if (!v.enable) {
#if PI5_RTG
        pi5_rtg_stop();
#endif
        return 0;
    }
    start = now_us();
    if (start < next)
        return 1;

#if PI5_RTG
    const struct Pi5View view = { v.size >> 16, v.size & 0xffff, v.depth, v.pitch, v.offset, palette565 };
    pi5_rtg_frame(&view, pages);
#if PI5_PAULA
    if (v.pitch && v.size) pi5PaulaDisplay();
#endif
#else
    width = v.size >> 16;
    height = v.size & 0xffff;
    row = width * (v.depth / 8);                /* bytes of a row of the guest */

    if (v.size != shown.size || v.depth != shown.depth)
    {
        struct Size sz = { width, height };
        void *base = NULL;

        shown = v;
        fb = NULL;
        if ((v.depth == 8 || v.depth == 16 || v.depth == 32) && width >= 320 && width <= 1920 && height >= 200 && height <= 1200)
        {
            display_depth = v.depth == 8 ? 16 : v.depth;     /* 8 bits are shown as RGB565 through the palette */
            init_display(sz, &base, &fb_pitch);
            if (base && fb_pitch >= width * (display_depth / 8))
                fb = (uint8_t *)(0xffffff9000000000ULL + (uintptr_t)base);
        }
        kprintf("[RTG] %dx%d, %d bits: framebuffer %p, %d bytes per row\n", width, height, v.depth, base, fb_pitch);
    }

#if PPC_BOARD && PPC_PAULA_HDMI
    paulaHdmiGuestDisplay(fb && v.pitch >= row &&
        (uint64_t)v.offset + (uint64_t)(height - 1) * v.pitch + row <= (uint64_t)PAGES * 4096);
#endif
    if (fb && v.pitch >= row && (uint64_t)v.offset + (uint64_t)(height - 1) * v.pitch + row <= (uint64_t)PAGES * 4096)
    {
        for (uint32_t y = 0; y < height; y++)
        {
            uint32_t src = v.offset + y * v.pitch, left = row;
            uint8_t *dst = fb + (uint64_t)y * fb_pitch;

            while (left)
            {
                const uint8_t *page = pages[src >> 12];
                uint32_t n = 4096 - (src & 4095);

                if (n > left) n = left;
                if (page && v.depth == 8) {
                    const uint8_t *s8 = page + (src & 4095);
                    for (uint32_t i = 0; i < n; i++) {
                        const uint16_t c = palette565[s8[i]];
                        dst[2 * i] = c; dst[2 * i + 1] = c >> 8;   /* RGB565 little endian, as the guest's RGB16PC */
                    }
                } else if (page)
                    copy_up(dst, page + (src & 4095), n);
                src += n; dst += v.depth == 8 ? 2 * n : n; left -= n;
            }
        }
    }

#endif
    /* 60 frames a second at most, and no more than half of the time of this core */
    s = now_us() - start;
#if PPC_IRQ_LAT
    {
        /* diagnostic, printed with the [IRQ] line: frames copied, their total and longest copy time */
        extern volatile uint32_t rtg_lat[3];
        rtg_lat[0]++; rtg_lat[1] += s; if (s > rtg_lat[2]) rtg_lat[2] = s;
    }
#endif
#ifdef PPC_RTG_FRAME_US
    next = start + PPC_RTG_FRAME_US;   /* diagnostic: another frame period */
#else
    next = start + (s > 8333 ? 2 * s : 16667);
#endif
    return 1;
}

#if PPC_RTG_STAT
/* Diagnostic: how fast this core moves memory which does not fit the caches, in the ways drawing() does */
void RTGBench(void)
{
    enum { N = 4 << 20, REPS = 8 };
    static uint8_t *m;
    uint64_t t0, t1, hz, sum = 0;
    if (!m) m = tlsf_malloc_aligned(tlsf, 2 * N + 8192, 4096);
    if (!m) return;
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(hz));
#define TIMED(name, body) do { asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0)); for (int r = 0; r < REPS; r++) { body; } \
        asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t1)); \
        kprintf("[RTG] bench %s: %d MB/s\n", name, (uint32_t)((uint64_t)REPS * N * hz / (t1 - t0) >> 20)); } while (0)
    static const int32_t deltas[] = { -4, -64, -3840, -61440, -(2 << 20), -(N + 4096) };
    for (int v = 0; v < 4; v++)
        for (unsigned i = 0; i < sizeof deltas / sizeof deltas[0]; i++) {
            uint8_t *s = m + N + 4096, *d = s + deltas[i];
            asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
            for (int r = 0; r < REPS; r++)
                switch (v) {
                    case 0: copy_up(d, s, N); break;
                    case 1: for (uint32_t k = 0; k < N; k += 32) {      /* no prefetch */
                                uint64_t a, b, c, e;
                                __builtin_memcpy(&a, s + k, 8); __builtin_memcpy(&b, s + k + 8, 8); __builtin_memcpy(&c, s + k + 16, 8); __builtin_memcpy(&e, s + k + 24, 8);
                                __builtin_memcpy(d + k, &a, 8); __builtin_memcpy(d + k + 8, &b, 8); __builtin_memcpy(d + k + 16, &c, 8); __builtin_memcpy(d + k + 24, &e, 8);
                            } break;
                    case 2: for (uint32_t k = 0; k < N; k += 64) {      /* 64 bytes in vector registers, prefetch 1024 */
                                typedef uint8_t v16 __attribute__((vector_size(16), aligned(1), may_alias));
                                __builtin_prefetch(s + k + 1024);
                                v16 a = *(v16 *)(s + k), b = *(v16 *)(s + k + 16), c = *(v16 *)(s + k + 32), e = *(v16 *)(s + k + 48);
                                *(v16 *)(d + k) = a; *(v16 *)(d + k + 16) = b; *(v16 *)(d + k + 32) = c; *(v16 *)(d + k + 48) = e;
                            } break;
                    case 3: for (uint32_t k = 0; k < N; k += 4096) {    /* through a buffer on the stack, a page at a time */
                                uint8_t tmp[4096];
                                copy_up(tmp, s + k, 4096); copy_up(d + k, tmp, 4096);
                            } break;
                }
            asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t1));
            kprintf("[RTG] bench variant %d delta %d: %d MB/s\n", v, deltas[i], (uint32_t)((uint64_t)REPS * N * hz / (t1 - t0) >> 20));
        }
    (void)sum;
    kprintf("[RTG] bench done %d\n", (uint32_t)sum);
}
#endif

#endif /* PPC_BOARD */
