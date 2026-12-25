/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

/* USB HID boot reports to Amiga input events. No controller, board or guest
 * dependency: every host controller feeds the same two functions.
 * Event word: KEY   1<<28 | rawkey (bit 7 set: release)
 *             MOUSE 2<<28 | buttons<<24 | wheel<<16 | dx<<8 | dy  (8-bit signed fields;
 *             buttons bit 0 left, 1 right, 2 middle; dy positive: down) */
#define HID_KEY 0x10000000u
#define HID_MOUSE 0x20000000u
#define HID_KEY_EVENTS 19u /* one Ctrl, six other modifiers, six releases, six presses */

struct UsbHidKeys { uint8_t keys[6], mods, caps; };

/* Usage page 7 (0x04..0x65) to Amiga raw key; 0xff: no key. Caps Lock is handled apart. */
static const uint8_t usb_hid_rawkey[0x66] = {
    0xff,0xff,0xff,0xff,
    0x20,0x35,0x33,0x22,0x12,0x23,0x24,0x25,0x17,0x26,0x27,0x28,0x37, /* a..m */
    0x36,0x18,0x19,0x10,0x13,0x21,0x14,0x16,0x34,0x11,0x32,0x15,0x31, /* n..z */
    0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,                /* 1..0 */
    0x44,0x45,0x41,0x42,0x40,0x0b,0x0c,0x1a,0x1b,0x0d,0x2b,0x29,0x2a, /* Return Esc Backspace Tab Space - = [ ] \ # ; ' */
    0x00,0x38,0x39,0x3a,0xff,                                         /* ` , . / CapsLock */
    0x50,0x51,0x52,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x4b,0x6f,      /* F1..F12 */
    0x6d,0x5f,0x6e,                                                   /* PrintScreen, ScrollLock as Help, Pause */
    0x47,0x70,0x48,0x46,0x71,0x49,                                    /* Insert Home PageUp Delete End PageDown */
    0x4e,0x4f,0x4d,0x4c,                                              /* Right Left Down Up */
    0x5a,0x5c,0x5d,0x4a,0x5e,0x43,                                    /* NumLock as keypad (, / * - + Enter */
    0x1d,0x1e,0x1f,0x2d,0x2e,0x2f,0x3d,0x3e,0x3f,0x0f,0x3c,           /* keypad 1..9 0 . */
    0x30,0x6b                                                         /* key next to left Shift, Menu */
};

/* Keyboard boot report (modifiers, reserved, six usages). Returns the number of events
 * written to out (room for HID_KEY_EVENTS). Releases come before presses. */
static inline unsigned usbHidKeyboard(struct UsbHidKeys* s, const uint8_t* r, unsigned bytes, uint32_t* out)
{
    /* Amiga has one Ctrl: both USB Ctrl keys hold it. Bit order below: Ctrl, LShift, LAlt, LGUI, RShift, RAlt, RGUI. */
    static const uint8_t mod_key[7] = {0x63,0x60,0x64,0x66,0x61,0x65,0x67};
    unsigned n = 0;
    if (bytes < 8) { return 0; }
    for (unsigned i = 2; i < 8; i++) { if (r[i] >= 1 && r[i] <= 3) { return 0; } } /* rollover or error: keep the state */
    uint8_t mods = (uint8_t)((r[0] & 0x11 ? 1 : 0) | (r[0] & 0x0e) | (r[0] & 0xe0) >> 1);
    for (unsigned i = 0; i < 7; i++) {
        if ((mods ^ s->mods) & (1u << i)) { out[n++] = HID_KEY | mod_key[i] | (mods & (1u << i) ? 0 : 0x80); }
    }
    s->mods = mods;
    for (unsigned pass = 0; pass < 2; pass++) {
        const uint8_t* a = pass ? r + 2 : s->keys; const uint8_t* b = pass ? s->keys : r + 2;
        for (unsigned i = 0; i < 6; i++) {
            unsigned u = a[i], held = 0;
            for (unsigned j = 0; j < 6; j++) { held |= b[j] == u; }
            if (!u || held) { continue; }
            if (u == 0x39) {
                /* The Amiga key latches: down when the light goes on, up when it goes off. */
                if (pass) { s->caps ^= 1; out[n++] = HID_KEY | 0x62 | (s->caps ? 0 : 0x80); }
            } else if (u < sizeof(usb_hid_rawkey) && usb_hid_rawkey[u] != 0xff) {
                out[n++] = HID_KEY | usb_hid_rawkey[u] | (pass ? 0 : 0x80);
            }
        }
    }
    for (unsigned i = 0; i < 6; i++) { s->keys[i] = r[2 + i]; }
    return n;
}

/* Mouse boot report (buttons, dx, dy, optional wheel). Returns 1 with the event in out, or 0.
 * Limit: boot protocol only (8-bit movement, three buttons); a report descriptor parser
 * comes when a device that needs it turns up. */
static inline unsigned usbHidMouse(const uint8_t* r, unsigned bytes, uint32_t* out)
{
    if (bytes < 3) { return 0; }
    *out = HID_MOUSE | (uint32_t)(r[0] & 7) << 24 | (uint32_t)(bytes > 3 ? r[3] : 0) << 16 | (uint32_t)r[1] << 8 | r[2];
    return 1;
}
