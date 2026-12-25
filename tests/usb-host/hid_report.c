/* SPDX-License-Identifier: MPL-2.0 */
/* Boot reports to Amiga events: usb_hid.h has no controller or board dependency. */
#include "usb_hid.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static struct UsbHidKeys keys;
static uint32_t out[HID_KEY_EVENTS];
static unsigned key(uint8_t mods, uint8_t a, uint8_t b, uint8_t c)
{
    uint8_t r[8] = {mods, 0, a, b, c, 0, 0, 0};
    return usbHidKeyboard(&keys, r, 8, out);
}
int main(void)
{
    _Static_assert(sizeof(usb_hid_rawkey) == 0x66, "one entry per usage 0x00..0x65");
    /* a, then a+b, then b alone, then nothing. */
    assert(key(0, 4, 0, 0) == 1 && out[0] == (HID_KEY | 0x20));
    assert(key(0, 4, 5, 0) == 1 && out[0] == (HID_KEY | 0x35));
    assert(key(0, 5, 0, 0) == 1 && out[0] == (HID_KEY | 0x20 | 0x80));
    assert(key(0, 0, 0, 0) == 1 && out[0] == (HID_KEY | 0x35 | 0x80));
    assert(key(0, 0, 0, 0) == 0);
    /* The device may reorder held keys between reports: no events. */
    assert(key(0, 4, 5, 6) == 3 && key(0, 6, 4, 5) == 0 && key(0, 0, 0, 0) == 3);
    /* Modifiers: left Shift, right Alt, left GUI = left Amiga. */
    assert(key(0x02, 0, 0, 0) == 1 && out[0] == (HID_KEY | 0x60));
    assert(key(0x4a, 0, 0, 0) == 2 && out[0] == (HID_KEY | 0x66) && out[1] == (HID_KEY | 0x65));
    assert(key(0, 0, 0, 0) == 3 && out[0] == (HID_KEY | 0xe0) && out[1] == (HID_KEY | 0xe6) && out[2] == (HID_KEY | 0xe5));
    /* Two Ctrl keys are one Amiga Ctrl: released when both are up. */
    assert(key(0x01, 0, 0, 0) == 1 && out[0] == (HID_KEY | 0x63));
    assert(key(0x11, 0, 0, 0) == 0 && key(0x10, 0, 0, 0) == 0);
    assert(key(0, 0, 0, 0) == 1 && out[0] == (HID_KEY | 0xe3));
    /* A release and a press in one report: the release first. */
    assert(key(0, 0x28, 0, 0) == 1 && out[0] == (HID_KEY | 0x44));
    assert(key(0, 0x2c, 0, 0) == 2 && out[0] == (HID_KEY | 0xc4) && out[1] == (HID_KEY | 0x40));
    assert(key(0, 0, 0, 0) == 1);
    /* Caps Lock latches: down on the first press, up on the second, nothing on release. */
    assert(key(0, 0x39, 0, 0) == 1 && out[0] == (HID_KEY | 0x62));
    assert(key(0, 0, 0, 0) == 0);
    assert(key(0, 0x39, 0, 0) == 1 && out[0] == (HID_KEY | 0xe2));
    assert(key(0, 0, 0, 0) == 0);
    /* Rollover (all 1) keeps the state: the held key is not released, and not pressed again after. */
    assert(key(0, 4, 0, 0) == 1 && key(0, 1, 1, 1) == 0 && key(0, 4, 0, 0) == 0 && key(0, 0, 0, 0) == 1);
    /* Unmapped usage, usage past the table and a short report: no event, no fault. */
    assert(key(0, 0x66, 0xff, 0) == 0 && key(0, 0, 0, 0) == 0);
    uint8_t brief[7] = {0, 0, 4, 0, 0, 0, 0};
    assert(usbHidKeyboard(&keys, brief, 7, out) == 0);
    /* Worst case fits the buffer: seven modifiers, six releases, six presses. */
    assert(key(0, 4, 5, 6) == 3);
    uint8_t full[8] = {0xff, 0, 7, 8, 9, 10, 11, 12}, held[8] = {0, 0, 4, 5, 6, 13, 14, 15};
    assert(usbHidKeyboard(&keys, held, 8, out) == 3 && usbHidKeyboard(&keys, full, 8, out) == HID_KEY_EVENTS);
    /* Every key the table maps is a valid Amiga code, used once (Help, the keypad and both of a pair apart). */
    unsigned seen[128] = {0}, mapped = 0;
    for (unsigned u = 0; u < sizeof(usb_hid_rawkey); u++) {
        if (usb_hid_rawkey[u] == 0xff) { continue; }
        assert(usb_hid_rawkey[u] < 0x72 && !seen[usb_hid_rawkey[u]]++); mapped++;
    }
    assert(mapped == 0x66 - 5 && !seen[0x62] && !seen[0x60] && !seen[0x63]);
    /* Mouse: buttons, signed movement, optional wheel. */
    uint32_t m;
    uint8_t move[4] = {5, 0xfe, 3, 0xff};
    assert(usbHidMouse(move, 3, &m) && m == (HID_MOUSE | 5u << 24 | 0xfe03));
    assert(usbHidMouse(move, 4, &m) && m == (HID_MOUSE | 5u << 24 | 0xfffe03));
    assert((int8_t)(m >> 8) == -2 && (int8_t)m == 3 && (int8_t)(m >> 16) == -1);
    assert(!usbHidMouse(move, 2, &m));
    printf("PASS HID boot reports: %u mapped keys, press/release order, one Ctrl, latching Caps Lock, rollover, mouse\n", mapped);
    return 0;
}
