/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

/* USB keyboard and mouse shown to the Amiga as its own hardware, so they work from
 * power on with no driver: keys through the CIA-A serial port (SP interrupt, SDR,
 * handshake on CRA bit 6), the mouse through JOY0DAT, CIA-A PRA and POTGOR.
 * The real keyboard and mouse keep working: values read from the bus are only altered.
 * Pure state machine: one producer (USB worker) and the bus side, no locks.
 * Level 2 is asked for only while the Amiga itself would raise it: the CIA mask has SP and INTENA has the
 * master bit and PORTS, both followed from the writes on the bus (so the write side runs from power on).
 * Limit: a real key arriving in the same ICR read as a USB key loses one of them;
 * no Ctrl-Amiga-Amiga reset (that is a wire from the keyboard); no wheel (no such hardware). */
struct AmigaInput {
    uint8_t keys[64];
    unsigned head, tail;        /* producer writes head, amigaInputStep reads tail */
    unsigned state;             /* 0 idle, 1 interrupt raised, 2 ICR read (SDR valid), 3 handshake begun */
    unsigned sp_enabled, cra, dropped;
    unsigned intena;            /* INTENA as written by the Amiga */
    unsigned used;              /* a USB keyboard or mouse has said something: reads are altered from now on */
    uint64_t since;
    uint8_t sdr;
    uint32_t x, y, buttons;     /* running totals and USB buttons (bit 0 left, 1 right, 2 middle) */
};
#define AMIGA_INPUT_TIMEOUT_US 250000u /* a key nobody took is dropped; the next one follows */

/* Producer. */
static inline void amigaInputKey(struct AmigaInput* s, uint8_t rawkey)
{
    unsigned head = __atomic_load_n(&s->head, __ATOMIC_RELAXED);
    if (head - __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE) == sizeof(s->keys)) { s->dropped++; return; }
    s->keys[head % sizeof(s->keys)] = rawkey;
    __atomic_store_n(&s->head, head + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->used, 1, __ATOMIC_RELEASE);
}
static inline void amigaInputMouse(struct AmigaInput* s, unsigned buttons, int dx, int dy)
{
    __atomic_fetch_add(&s->x, (uint32_t)dx, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->y, (uint32_t)dy, __ATOMIC_RELAXED);
    __atomic_store_n(&s->buttons, buttons, __ATOMIC_RELEASE);
    __atomic_store_n(&s->used, 1, __ATOMIC_RELEASE);
}
/* The Amiga was reset: its interrupt masks are clear again, a key on its way is lost. */
static inline void amigaInputReset(struct AmigaInput* s)
{
    __atomic_store_n(&s->intena, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s->sp_enabled, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s->state, 0, __ATOMIC_RELEASE);
}
/* One caller only. Loads the next key when the port is free. Returns 1 while level 2 must be held. */
static inline unsigned amigaInputStep(struct AmigaInput* s, uint64_t now_us)
{
    unsigned state = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
    if (state && now_us - s->since > AMIGA_INPUT_TIMEOUT_US) {
        if (__atomic_compare_exchange_n(&s->state, &state, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { s->dropped++; }
        state = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
    }
    unsigned tail = s->tail;
    if (!state && __atomic_load_n(&s->sp_enabled, __ATOMIC_ACQUIRE) && tail != __atomic_load_n(&s->head, __ATOMIC_ACQUIRE)) {
        uint8_t k = s->keys[tail % sizeof(s->keys)];
        s->sdr = (uint8_t)~((k << 1) | (k >> 7)); /* the keyboard sends the code rotated left and inverted */
        s->since = now_us;
        __atomic_store_n(&s->tail, tail + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s->state, state = 1, __ATOMIC_RELEASE);
    }
    return state == 1 && (__atomic_load_n(&s->intena, __ATOMIC_ACQUIRE) & 0x4008) == 0x4008;
}
/* Bus side: value as read from the Amiga, returns what the CPU gets. bytes is 1 or 2. */
static inline uint32_t amigaInputRead(struct AmigaInput* s, uint32_t address, unsigned bytes, uint32_t value)
{
    address &= 0xffffff;
    if ((address & 0xfff000) == 0xdff000) {
        uint32_t b = __atomic_load_n(&s->buttons, __ATOMIC_ACQUIRE);
        if (address == 0xdff00a && bytes == 2) {
            uint32_t x = __atomic_load_n(&s->x, __ATOMIC_RELAXED), y = __atomic_load_n(&s->y, __ATOMIC_RELAXED);
            return (((value >> 8) + y) & 0xff) << 8 | ((value + x) & 0xff);
        }
        if (address == 0xdff00a && bytes == 1) { return (value + __atomic_load_n(&s->y, __ATOMIC_RELAXED)) & 0xff; }
        if (address == 0xdff00b && bytes == 1) { return (value + __atomic_load_n(&s->x, __ATOMIC_RELAXED)) & 0xff; }
        if (address == 0xdff016 && bytes == 2) { return value & ~((b & 2 ? 0x0400u : 0) | (b & 4 ? 0x0100u : 0)); }
        if (address == 0xdff016 && bytes == 1) { return value & ~((b & 2 ? 0x04u : 0) | (b & 4 ? 0x01u : 0)); }
        if (address == 0xdff01e && bytes == 2 && __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) == 1) { return value | 8; }
        if (address == 0xdff01f && bytes == 1 && __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) == 1) { return value | 8; }
        return value;
    }
    if (bytes != 1 || (address & 0xfff0ff) != 0xbfe001) { return value; }
    if (address == 0xbfe001 && (__atomic_load_n(&s->buttons, __ATOMIC_ACQUIRE) & 1)) { return value & ~0x40u; }
    if (address == 0xbfed01) { /* ICR: reading clears; our SP flag goes with it */
        unsigned one = 1;
        if (__atomic_compare_exchange_n(&s->state, &one, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { return value | 0x88; }
    }
    if (address == 0xbfec01 && __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) >= 2) { return s->sdr; }
    return value;
}
static inline void amigaInputWrite(struct AmigaInput* s, uint32_t address, unsigned bytes, uint32_t value)
{
    address &= 0xffffff;
    if (address == 0xdff09a && bytes == 2) { /* INTENA: bit 15 says set or clear */
        unsigned old = __atomic_load_n(&s->intena, __ATOMIC_ACQUIRE);
        __atomic_store_n(&s->intena, value & 0x8000 ? old | (value & 0x7fff) : old & ~value, __ATOMIC_RELEASE);
        return;
    }
    if (bytes != 1) { return; }
    if (address == 0xbfed01) { /* ICR mask: bit 7 set or clear, bit 3 SP */
        if (value & 8) { __atomic_store_n(&s->sp_enabled, value >> 7 & 1, __ATOMIC_RELEASE); }
    } else if (address == 0xbfee01) { /* CRA bit 6: the handshake pulse on the serial line */
        unsigned state = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
        if (state == 2 && (value & 0x40)) { __atomic_store_n(&s->state, 3, __ATOMIC_RELEASE); }
        else if (state == 3 && !(value & 0x40)) { __atomic_store_n(&s->state, 0, __ATOMIC_RELEASE); }
    }
}

/* The one instance, defined by the bus protocol of the build, and what its read path calls. */
extern struct AmigaInput amiga_input;
static inline uint32_t amigaInputBusRead(uint32_t address, unsigned bytes, uint32_t value)
{
    if (__builtin_expect(!__atomic_load_n(&amiga_input.used, __ATOMIC_RELAXED), 1)) { return value; }
    if (bytes == 4) {
        return amigaInputRead(&amiga_input, address, 2, value >> 16) << 16 |
               (amigaInputRead(&amiga_input, address + 2, 2, value & 0xffff) & 0xffff);
    }
    return amigaInputRead(&amiga_input, address, bytes, value);
}
