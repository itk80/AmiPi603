/* SPDX-License-Identifier: MPL-2.0 */
/* Boot keyboard and mouse through the xHCI core: enumeration, reports that never block,
 * reports that finish while storage is busy, a refused SET_IDLE, errors and unplugging. */
#include "model.h"
#include "usb_hid.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
static struct UsbHost* host;
static struct UsbStorage storage;
static struct Model model;
static unsigned record, protocol, bytes;
static uint8_t report[64];
static void fresh(void)
{
    modelInit(&model, host);
    struct UsbPlatform p = modelPlatform(&model);
    assert(!usbHostInit(host, &p)); usbStorageInit(&storage, host);
}
static void finish(void) { assert(!usbHostStop(host)); modelDestroy(&model); }
static int next(void) { memset(report, 0xee, sizeof(report)); return usbHidNext(host, &record, &protocol, report, &bytes); }
int main(void)
{
    assert(!posix_memalign((void**)&host, 65536, sizeof(*host)));
    const uint8_t a_down[8] = {0, 0, 4, 0, 0, 0, 0, 0}, none[8] = {0}, shift_a[8] = {2, 0, 4, 0, 0, 0, 0, 0};
    struct UsbHidKeys keys = {{0}, 0, 0}; uint32_t ev[HID_KEY_EVENTS];

    /* Low-speed keyboard on a root port, a stick on the other. */
    fresh(); model.dev[0].hid = 1; model.dev[0].speed = 2;
    modelConnect(&model, 0, 1); modelConnect(&model, 1, 1);
    assert(!usbStorageScan(&storage));
    struct UsbDevice* kb = &host->device[0];
    assert(kb->hid_count == 1 && kb->device_class == 3 && kb->speed == 2 && !kb->configured && kb->connected);
    assert(kb->hid[0].protocol == 1 && kb->hid[0].endpoint == 0x81 && kb->hid[0].packet == 8);
    assert(model.dev[0].hid_protocols == 1 && model.dev[0].hid_idles == 1 && model.dev[0].int_period[0] == 6);
    assert(host->port_state[0].state == USB_ENUM_READY && !storage.lun[0][0].present);
    assert(host->device[1].configured && storage.lun[1][0].present);
    assert(model.dev[0].int_at[0] && next() == USB_BUSY);
    puts("PASS low-speed boot keyboard: boot protocol, idle 0, interrupt IN 8 bytes every 8 ms; not a storage unit");

    unsigned stale = host->stale_events;
    modelHidReport(&model, 0, 0, a_down, 8, 0);
    assert(next() == USB_OK && record == 0 && protocol == 1 && bytes == 8 && !memcmp(report, a_down, 8));
    assert(usbHidKeyboard(&keys, report, bytes, ev) == 1 && ev[0] == (HID_KEY | 0x20));
    assert(next() == USB_BUSY && model.dev[0].int_at[0]); /* the next request is already out */
    modelHidReport(&model, 0, 0, none, 8, 0);
    assert(next() == USB_OK && usbHidKeyboard(&keys, report, bytes, ev) == 1 && ev[0] == (HID_KEY | 0xa0));
    assert(next() == USB_BUSY && host->stale_events == stale);
    puts("PASS key down and up arrive as Amiga raw keys; reading never waits");

    /* A report that finishes while a storage transfer is awaited is kept, not dropped as stale. */
    uint8_t sector[512]; unsigned done = 0;
    modelHidReport(&model, 0, 0, shift_a, 8, 0);
    assert(!usbStorageReadWrite(&storage, 1, 0, 7, sector, 1, 0, &done) && done == 1);
    assert(host->stale_events == stale && kb->hid[0].done);
    assert(next() == USB_OK && usbHidKeyboard(&keys, report, bytes, ev) == 2);
    assert(ev[0] == (HID_KEY | 0x60) && ev[1] == (HID_KEY | 0x20));
    /* 200 reports wrap the interrupt ring three times and the event ring too. */
    for (unsigned i = 0; i < 200; i++) {
        modelHidReport(&model, 0, 0, i & 1 ? shift_a : none, 8, 0);
        assert(next() == USB_OK && report[2] == (i & 1 ? 4 : 0) && next() == USB_BUSY);
    }
    assert(model.transfer_wraps >= 3 && model.event_wraps >= 3 && host->stale_events == stale && !host->failed);
    puts("PASS a report finishing during a storage read is delivered; 200 reports across ring wraps");

    /* A transaction error retires the keyboard; it comes back after the backoff. Storage stays. */
    unsigned attempts = host->port_state[0].attempts;
    modelHidReport(&model, 0, 0, none, 0, 4);
    assert(next() == USB_BUSY && !kb->connected);
    assert(!usbStorageScan(&storage) && !kb->hid_count && host->port_state[0].state == USB_ENUM_BACKOFF);
    model.now += 1000001;
    assert(!usbStorageScan(&storage) && kb->hid_count == 1 && host->port_state[0].attempts == attempts + 1);
    modelHidReport(&model, 0, 0, a_down, 8, 0);
    assert(next() == USB_OK && report[2] == 4 && storage.lun[1][0].present && !host->failed);
    puts("PASS transaction error: device retired, enumerated again after 1 s, storage untouched");

    /* Unplug and plug again. */
    modelConnect(&model, 0, 0);
    assert(!usbStorageScan(&storage) && !kb->hid_count && !kb->slot && next() == USB_BUSY);
    modelConnect(&model, 0, 1);
    assert(!usbStorageScan(&storage) && kb->hid_count == 1);
    modelHidReport(&model, 0, 0, a_down, 8, 0);
    assert(next() == USB_OK && report[2] == 4 && !host->failed);
    puts("PASS unplug and plug again");
    finish();

    /* Full-speed receiver with keyboard and mouse interfaces behind the hub; the mouse refuses SET_IDLE. */
    fresh(); model.dev[0].is_hub = 1; model.dev[2].hid = 3; model.dev[2].speed = 1; model.idle_stall = 1;
    modelConnect(&model, 0, 1); modelConnect(&model, 2, 1);
    assert(!usbStorageScan(&storage));
    struct UsbDevice* rx = &host->device[2];
    assert(rx->hid_count == 2 && rx->speed == 1 && rx->hid[0].protocol == 1 && rx->hid[1].protocol == 2);
    assert(rx->hid[1].endpoint == 0x82 && rx->hid[1].packet == 4 && model.dev[2].hid_protocols == 3);
    assert(model.dev[2].int_period[0] == 6 && model.dev[2].int_period[1] == 4 && !host->failed);
    const uint8_t move[4] = {1, 0xfb, 2, 1};
    modelHidReport(&model, 2, 1, move, 4, 0); modelHidReport(&model, 2, 0, a_down, 8, 0);
    uint32_t m = 0; unsigned got = 0;
    while (next() == USB_OK) {
        assert(record == 2);
        if (protocol == 2) { assert(bytes == 4 && usbHidMouse(report, bytes, &m)); got |= 2; }
        else { assert(bytes == 8 && report[2] == 4); got |= 1; }
    }
    assert(got == 3 && m == (HID_MOUSE | 1u << 24 | 0x01fb02) && (int8_t)(m >> 8) == -5);
    /* A three-byte report from a four-byte endpoint is a short packet, not an error. */
    modelHidReport(&model, 2, 1, move, 3, 0);
    assert(next() == USB_OK && protocol == 2 && bytes == 3 && usbHidMouse(report, bytes, &m) && !(m >> 16 & 255));
    puts("PASS full-speed receiver behind the hub: keyboard and mouse interfaces, refused SET_IDLE, short report");
    finish();

    /* A low-speed device that is neither keyboard nor mouse is still refused, with no fault. */
    fresh(); model.dev[0].speed = 2; modelConnect(&model, 0, 1);
    assert(!usbStorageScan(&storage) && !host->device[0].hid_count && !host->device[0].configured && !host->failed);
    assert(host->port_state[0].reason == USB_UNSUPPORTED || host->port_state[0].reason == USB_PROTOCOL);
    puts("PASS other low-speed device refused");
    finish();
    return 0;
}
