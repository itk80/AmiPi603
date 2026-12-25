/* SPDX-License-Identifier: MPL-2.0
 * Diagnostic Pi 5 builds only. Capture selected firmware messages, never
 * guest strings, packet contents, or the general UART byte stream. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum { CON_LINES=32, CON_TEXT=192, CON_BATCH=4, CON_META=10,
       CON_BYTES=4*CON_META+CON_BATCH*(4+CON_TEXT) };
struct ConsoleLine { unsigned used; uint8_t text[CON_TEXT]; };
struct ConsoleRing {
    uint8_t busy;
    uint32_t total, cursor, dropped;
    struct ConsoleLine lines[CON_LINES];
};
extern uint8_t pi5_console_tail[CON_BYTES];

static inline bool consoleFormat(const char *fmt)
{
    static const char *const prefixes[] = {
        "[PI5] ", "[BCM2712] ", "[BCM2712-ERR] ", "[ETH] ", "[FAN] ",
        "[HKEEP] ", "[V3D] BCM2712 ", "[V3D] UNSUPPORTED ", "[SD] fail ",
        "[RTG] Pi 5 ", "[RTG] %dx%d", "[BPPC] RESET ", "[BPPC] MapROM ",
        "[BPPC] WARNING: ", "[HDMI] Pi 5 ", "[PPC-HEARTBEAT] ", "[HOST-FAULT] ",
#if PI5_WATCH_EARLY
        "[BPPC] ", "[PPC] ", "[SD] ", "[BOOT] ",     /* boot diagnosis: the board, the PPC, the card */
#endif
    };
    if (*fmt != '[') return false;
    for (unsigned i=0; i<sizeof(prefixes)/sizeof(*prefixes); ++i) {
        const char *a=prefixes[i], *b=fmt;
        while (*a && *a==*b) { ++a; ++b; }
        if (!*a) return true;
    }
    return false;
}

static inline void consoleChar(struct ConsoleLine *line, unsigned char c)
{
    if (line->used < CON_TEXT && c>=32 && c<127) line->text[line->used++]=c;
}

static inline void consolePush(struct ConsoleRing *ring, const struct ConsoleLine *line)
{
    if (!line->used) return;
    if (__atomic_test_and_set(&ring->busy,__ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&ring->dropped,1,__ATOMIC_RELAXED);
        return;
    }
    struct ConsoleLine *dst=&ring->lines[ring->total%CON_LINES];
    for (unsigned i=0;i<line->used;++i) dst->text[i]=line->text[i];
    dst->used=line->used;
    ++ring->total;
    __atomic_clear(&ring->busy,__ATOMIC_RELEASE);
}

static inline void consoleWord(uint8_t *p, uint32_t n)
{
    p[0]=n>>24; p[1]=n>>16; p[2]=n>>8; p[3]=n;
}

/* Send the latest message on every tick and cycle through the history.
 * A slow reader or a stopped writer must never stall core 2. */
static inline void consoleBatch(struct ConsoleRing *ring, uint8_t *out)
{
    for (unsigned i=0;i<CON_BATCH*(CON_TEXT+4);++i) out[i]=0;
    if (__atomic_test_and_set(&ring->busy,__ATOMIC_ACQUIRE)) return;
    unsigned n=ring->total;
    unsigned first=n>CON_LINES ? n-CON_LINES : 0;
    if (ring->cursor<first || ring->cursor>=n) ring->cursor=first;
    for (unsigned i=0;i<CON_BATCH && n;++i) {
        if (i && ring->cursor>=n-1) { ring->cursor=first; break; }
        unsigned j=i ? ring->cursor++ : n-1;
        const struct ConsoleLine *line=&ring->lines[j%CON_LINES];
        consoleWord(out,j+1);
        for (unsigned k=0;k<line->used;++k) out[4+k]=line->text[k];
        out+=4+CON_TEXT;
    }
    __atomic_clear(&ring->busy,__ATOMIC_RELEASE);
}
