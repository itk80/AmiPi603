/* SPDX-License-Identifier: MPL-2.0 */
/* USB input shown as Amiga hardware: the sequence keyboard.device and gameport.device use. */
#include "amiga_input.h"
#include "usb_hid.h"
#include <assert.h>
#include <stdio.h>
static struct AmigaInput in;
struct AmigaInput amiga_input;
static uint64_t now;
/* What the system does on a level 2 interrupt. Returns the raw key or -1. */
static int serve(void)
{
    if (amigaInputRead(&in, 0xdff01e, 2, 0x0020) != 0x0028) { return -1; } /* PORTS pending beside the real VERTB */
    uint32_t icr = amigaInputRead(&in, 0xbfed01, 1, 0x01);            /* a real timer flag stays */
    if (!(icr & 8)) { return -1; }
    assert(icr == 0x89 && amigaInputRead(&in, 0xdff01e, 2, 0) == 0);  /* interrupt gone after the ICR read */
    uint8_t sdr = (uint8_t)amigaInputRead(&in, 0xbfec01, 1, 0x55);
    uint8_t code = (uint8_t)~sdr; code = (uint8_t)((code >> 1) | (code << 7));
    amigaInputWrite(&in, 0xbfee01, 1, 0x40);
    assert(!amigaInputStep(&in, now += 85));                          /* nothing new during the pulse */
    amigaInputWrite(&in, 0xbfee01, 1, 0x00);
    return code;
}
int main(void)
{
    /* Before the system enables the SP interrupt nothing is raised and reads pass through. */
    amigaInputKey(&in, 0x20);
    assert(!amigaInputStep(&in, now) && amigaInputRead(&in, 0xbfed01, 1, 0x01) == 0x01);
    assert(amigaInputRead(&in, 0xbfec01, 1, 0x55) == 0x55 && amigaInputRead(&in, 0xdff01e, 2, 0x20) == 0x20);
    amigaInputWrite(&in, 0xbfed01, 1, 0x88);
    /* Level 2 only with the master bit and PORTS in INTENA, as Paula would: not inside Disable(). */
    assert(!amigaInputStep(&in, now) && amigaInputRead(&in, 0xdff01e, 2, 0) == 8);   /* pending, not raised */
    amigaInputWrite(&in, 0xdff09a, 2, 0x8008);
    assert(!amigaInputStep(&in, now));
    amigaInputWrite(&in, 0xdff09a, 2, 0xc000);
    assert(amigaInputStep(&in, now));
    amigaInputWrite(&in, 0xdff09a, 2, 0x4000);
    assert(!amigaInputStep(&in, now));
    amigaInputWrite(&in, 0xdff09a, 2, 0xc000);
    assert(amigaInputStep(&in, now));
    /* A USB report (Shift+a after a) becomes three keys, one interrupt each, in order. */
    struct UsbHidKeys keys = {{0}, 0, 0}; uint32_t ev[HID_KEY_EVENTS];
    const uint8_t r1[8] = {2, 0, 5, 0, 0, 0, 0, 0}, r2[8] = {0};
    unsigned n = usbHidKeyboard(&keys, r1, 8, ev); assert(n == 2);
    for (unsigned i = 0; i < n; i++) { amigaInputKey(&in, (uint8_t)ev[i]); }
    n = usbHidKeyboard(&keys, r2, 8, ev); assert(n == 2);
    for (unsigned i = 0; i < n; i++) { amigaInputKey(&in, (uint8_t)ev[i]); }
    const int want[5] = {0x20, 0x60, 0x35, 0xe0, 0xb5};
    for (unsigned i = 0; i < 5; i++) {
        assert(amigaInputStep(&in, ++now) && amigaInputStep(&in, ++now)); /* held until the ICR is read */
        assert(serve() == want[i]);
    }
    assert(!amigaInputStep(&in, ++now) && serve() == -1);
    /* The real keyboard still works: its SDR passes when no USB key is in flight. */
    assert(amigaInputRead(&in, 0xbfec01, 1, 0x37) == 0x37 && amigaInputRead(&in, 0xbfed01, 1, 0x08) == 0x08);
    /* A key nobody takes is dropped after the timeout and the next one follows. */
    amigaInputKey(&in, 0x44); amigaInputKey(&in, 0x45);
    assert(amigaInputStep(&in, ++now));
    now += AMIGA_INPUT_TIMEOUT_US + 1;
    assert(amigaInputStep(&in, now) && in.dropped == 1 && serve() == 0x45);
    /* Disabling the SP interrupt stops delivery; a full queue drops new keys, not old ones. */
    amigaInputWrite(&in, 0xbfed01, 1, 0x08);
    for (unsigned i = 0; i < 70; i++) { amigaInputKey(&in, (uint8_t)i); }
    assert(!amigaInputStep(&in, ++now) && in.dropped == 1 + 6);
    amigaInputWrite(&in, 0xbfed01, 1, 0x88);
    for (unsigned i = 0; i < 64; i++) { assert(amigaInputStep(&in, ++now) && serve() == (int)i); }
    assert(!amigaInputStep(&in, ++now));
    puts("PASS keys: SP interrupt, PORTS bit, SDR encoding, handshake, order, timeout, queue limit, real keyboard untouched");

    /* Mouse: movement adds to the real counters and wraps; buttons pull the lines low. */
    assert(amigaInputRead(&in, 0xdff00a, 2, 0x1234) == 0x1234 && amigaInputRead(&in, 0xbfe001, 1, 0xfc) == 0xfc);
    amigaInputMouse(&in, 0, 5, -3);
    assert(amigaInputRead(&in, 0xdff00a, 2, 0x1234) == 0x0f39);
    amigaInputMouse(&in, 1, 250, 4);                                   /* totals 255, 1 */
    assert(amigaInputRead(&in, 0xdff00a, 2, 0x0002) == 0x0101);
    assert(amigaInputRead(&in, 0xdff00a, 1, 0xff) == 0x00 && amigaInputRead(&in, 0xdff00b, 1, 0x01) == 0x00);
    assert(amigaInputRead(&in, 0xbfe001, 1, 0xfc) == 0xbc && amigaInputRead(&in, 0xdff016, 2, 0xff00) == 0xff00);
    amigaInputMouse(&in, 6, 0, 0);
    assert(amigaInputRead(&in, 0xbfe001, 1, 0xfc) == 0xfc && amigaInputRead(&in, 0xdff016, 2, 0xff00) == 0xfa00);
    assert(amigaInputRead(&in, 0xdff016, 1, 0xff) == 0xfa);
    /* Other addresses and sizes are never altered. */
    assert(amigaInputRead(&in, 0xdff00c, 2, 0x1234) == 0x1234 && amigaInputRead(&in, 0xbfd001, 1, 0x12) == 0x12);
    assert(amigaInputRead(&in, 0xbfe101, 1, 0x12) == 0x12 && amigaInputRead(&in, 0x00dff00a & 0xffff, 2, 7) == 7);
    puts("PASS mouse: JOY0DAT offsets with wrap, left on CIA-A PRA, right and middle on POTGOR");

    /* What the bus calls: nothing altered until a USB device has spoken; a long read is two words. */
    assert(amigaInputBusRead(0xdff00a, 2, 0x1234) == 0x1234 && !amiga_input.used);
    amigaInputMouse(&amiga_input, 2, 1, 2);
    assert(amiga_input.used && amigaInputBusRead(0xdff00a, 2, 0x1234) == 0x1435);
    assert(amigaInputBusRead(0xdff00a, 4, 0x12345678) == 0x14355678 && amigaInputBusRead(0xdff014, 4, 0x0000ff00) == 0x0000fb00);
    /* Reset of the Amiga: masks clear, nothing raised until the system sets them again. */
    amigaInputWrite(&amiga_input, 0xbfed01, 1, 0x88); amigaInputWrite(&amiga_input, 0xdff09a, 2, 0xc008);
    amigaInputKey(&amiga_input, 1);
    assert(amigaInputStep(&amiga_input, now));
    amigaInputReset(&amiga_input);
    assert(!amigaInputStep(&amiga_input, now) && amigaInputBusRead(0xbfed01, 1, 0) == 0);
    puts("PASS bus: INTENA gate, untouched before the first USB event, long reads, reset");
    return 0;
}
