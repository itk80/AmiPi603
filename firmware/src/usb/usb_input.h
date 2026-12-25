/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "usb_xhci.h"
#include "usb_hid.h"
#include "amiga_input.h"

/* Keyboards and mice of the USB hosts to the Amiga's own input hardware (amiga_input.h). For the USB worker:
 * usbInputPoll for every running host, then usbInputFlow, about once a millisecond.
 * PPC_USB_MOUSE_DIVIDER: USB mice count several times finer than an Amiga mouse.
 * The counters the Amiga reads are eight bits wide and read once per frame: movement is let through at
 * USB_MOUSE_FLOW counts per millisecond, the rest waits, so a fast sweep is never taken for the other direction. */
#ifndef PPC_USB_MOUSE_DIVIDER
#define PPC_USB_MOUSE_DIVIDER 2
#endif
#define USB_MOUSE_FLOW 5
#define USB_INPUT_HOSTS 2
static struct { struct UsbHidKeys keys; uint32_t generation; } usb_keyboards[USB_INPUT_HOSTS][USB_PORTS];
static int32_t usb_mouse_wait[2];
static uint32_t usb_mouse_buttons;

static inline void usbInputKeys(struct UsbHidKeys* keys, const uint8_t* report, unsigned bytes)
{
    uint32_t events[HID_KEY_EVENTS];
    unsigned n = usbHidKeyboard(keys, report, bytes, events);
    for (unsigned i = 0; i < n; i++) { amigaInputKey(&amiga_input, (uint8_t)events[i]); }
}
static inline void usbInputPoll(struct UsbHost* h, unsigned host)
{
    static const uint8_t nothing[8];
    unsigned record, protocol, bytes;
    uint8_t report[64];
    for (unsigned budget = 4; budget-- && !usbHidNext(h, &record, &protocol, report, &bytes);) {
        if (protocol == 1) {
            if (usb_keyboards[host][record].generation != h->device[record].generation) {
                usbInputKeys(&usb_keyboards[host][record].keys, nothing, 8);   /* another keyboard in this record */
                usb_keyboards[host][record].generation = h->device[record].generation;
            }
            usbInputKeys(&usb_keyboards[host][record].keys, report, bytes);
        } else {
            uint32_t event;
            if (!usbHidMouse(report, bytes, &event)) { continue; }
            usb_mouse_buttons = (event >> 24) & 7;
            usb_mouse_wait[0] += (int8_t)(event >> 8);
            usb_mouse_wait[1] += (int8_t)event;
        }
    }
    /* A keyboard pulled out with keys held: let them go */
    for (unsigned p = 0; p < USB_PORTS; p++) {
        struct UsbHidKeys* k = &usb_keyboards[host][p].keys;
        if (!h->device[p].connected && (k->mods || k->caps || k->keys[0] || k->keys[1] || k->keys[2] || k->keys[3] || k->keys[4] || k->keys[5])) {
            usbInputKeys(k, nothing, 8);
            if (k->caps) { k->caps = 0; amigaInputKey(&amiga_input, 0x62 | 0x80); }
        }
    }
}
static inline void usbInputFlow(uint64_t now_us)
{
    static uint64_t last;
    int32_t allowance = (int32_t)((now_us - last) / 1000) * USB_MOUSE_FLOW, step[2];
    if (now_us - last > 20000 || allowance > 100) { allowance = 100; }
    if (allowance < USB_MOUSE_FLOW) { allowance = USB_MOUSE_FLOW; }
    last = now_us;
    for (unsigned a = 0; a < 2; a++) {
        step[a] = usb_mouse_wait[a] / PPC_USB_MOUSE_DIVIDER;
        if (step[a] > allowance) { step[a] = allowance; }
        if (step[a] < -allowance) { step[a] = -allowance; }
        usb_mouse_wait[a] -= step[a] * PPC_USB_MOUSE_DIVIDER;
    }
    if (step[0] || step[1] || usb_mouse_buttons != __atomic_load_n(&amiga_input.buttons, __ATOMIC_RELAXED)) {
        amigaInputMouse(&amiga_input, usb_mouse_buttons, step[0], step[1]);
    }
}
