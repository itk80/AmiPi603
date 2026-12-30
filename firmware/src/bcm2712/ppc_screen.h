/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#pragma once
#include <stdint.h>

/* Firmware HDMI surface. Never hand this buffer to the guest or use the
 * Pi 4 framebuffer mailbox. Console glyphs are monochrome (endian independent). */
extern const uint32_t topaz8_charloc[];
extern const uint8_t topaz8_chardata[];

struct Pi5Screen {
    volatile uint8_t *base;
    uint32_t width, height, pitch, bytes, scale, cols, rows, col, row;
};

/* Allocate the current display buffer, retaining the firmware mode. */
static const uint32_t pi5_fb_request[] = {
    21 * 4, 0,
    0x40001, 8, 4, 4096, 0,
    0x40003, 8, 0, 0, 0,
    0x40005, 4, 0, 0,
    0x40008, 4, 0, 0,
    0
};

static inline uint32_t pi5_fb_layout(struct Pi5Screen *s, const uint32_t *r)
{
    if (r[0] != sizeof(pi5_fb_request) || r[1] != 0x80000000u ||
        r[2] != 0x40001 || r[4] != 0x80000008u ||
        r[7] != 0x40003 || r[9] != 0x80000008u ||
        r[12] != 0x40005 || r[14] != 0x80000004u ||
        r[16] != 0x40008 || r[18] != 0x80000004u) return 0;
    uint32_t pa = r[5] & 0x3fffffffu;
    uint32_t width = r[10], height = r[11], depth = r[15], pitch = r[19];
    if ((r[5] >> 30) != 0 && (r[5] >> 30) != 3) return 0;
    if (width < 640 || width > 4096 || height < 400 || height > 2160 ||
        (depth != 16 && depth != 32) || pitch < width * (depth / 8) ||
        pitch > 32768 || ((pa | pitch) & 3)) return 0;
    /* The BPPC configuration leaves this low window unused. Avoid the
       bootloader, ROM aliases, DMA/SWD, fan, and the 1 GiB mapping limit. */
    if (pa < 0x30000000u || r[6] > 0x40000000u - pa ||
        (pa < 0x3d200000u && pa + r[6] > 0x3d000000u) ||
        pitch * height > r[6]) return 0;
    s->width = width;
    s->height = height;
    s->pitch = pitch;
    s->bytes = depth / 8;
    s->scale = width >= 2560 ? 3 : width >= 1280 ? 2 : 1;
    s->cols = width / (8 * s->scale);
    s->rows = height / (10 * s->scale);
    s->row = 2;
    s->col = 0;
    return pa;
}

static inline void pi5_glyph(const struct Pi5Screen *s, uint32_t col, uint32_t row, unsigned ch)
{
    if (!s->base || row >= s->rows || col >= s->cols) return;
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t *font = topaz8_chardata + (topaz8_charloc[ch - 32] >> 19);
    volatile uint8_t *dst = s->base + (row * 10 * s->pitch + col * 8 * s->bytes) * s->scale;
    for (unsigned y = 0; y < 10; ++y) {
        uint8_t bits = y < 8 ? font[y * 192] : 0;
        for (unsigned dy = 0; dy < s->scale; ++dy) {
            for (unsigned x = 0; x < 8 * s->scale; ++x) {
                uint32_t pixel = (bits & (0x80u >> (x / s->scale))) ? ~0u : 0;
                if (s->bytes == 4) ((volatile uint32_t *)dst)[x] = pixel;
                else ((volatile uint16_t *)dst)[x] = (uint16_t)pixel;
            }
            dst += s->pitch;
        }
    }
}

/* No framebuffer scroll or readback. The next line is blanked on wrap. */
static inline void pi5_screen_put(struct Pi5Screen *s, unsigned ch)
{
    if (!s->base || (ch < 32 && ch != '\n')) return;
    if (ch == '\n' || s->col == s->cols) {
        s->col = 0;
        if (++s->row == s->rows) s->row = 2;
        for (unsigned x = 0; x < s->cols; ++x) pi5_glyph(s, x, s->row, ' ');
    }
    if (ch != '\n') pi5_glyph(s, s->col++, s->row, ch);
}

static inline void pi5_status_line(const struct Pi5Screen *s, uint32_t row, const char *str)
{
    for (unsigned i = 0; str[i] && i < s->cols; i++) pi5_glyph(s, i, row, (uint8_t)str[i]);
}
