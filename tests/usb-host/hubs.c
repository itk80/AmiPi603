/* SPDX-License-Identifier: MPL-2.0 */
/* Several hubs and hubs behind hubs through the xHCI core: route strings, transaction translators,
 * records from the pool, removal of a whole branch, a full pool, a declined SuperSpeed hub.
 * Built twice: with the Pi 4 record count and with the Pi 5 one (-DPI5_USB=1). */
#include "model.h"
#include "usb_hid.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
static struct UsbHost* host;
static struct UsbStorage storage;
static struct Model model;
static void fresh(unsigned slots)
{
    modelInit(&model, host);
    model.registers[1] = 2u << 24 | slots;
    struct UsbPlatform p = modelPlatform(&model);
    assert(!usbHostInit(host, &p)); usbStorageInit(&storage, host);
}
static void finish(void) { assert(!usbHostStop(host)); modelDestroy(&model); }
static void place(unsigned device, unsigned hub, unsigned port) { model.dev[device].parent = hub + 1; model.dev[device].hub_port = port; }
/* The record the host gave to a model device, or USB_PORTS */
static unsigned recordOf(unsigned device)
{
    for (unsigned i = 0; i < USB_PORTS; i++) { if (host->device[i].slot && host->device[i].slot == model.dev[device].slot && model.slots[host->device[i].slot] == device) { return i; } }
    return USB_PORTS;
}
static void readBack(unsigned device, uint8_t mark)
{
    uint8_t out[512], in[512]; unsigned done = 0, r = recordOf(device);
    assert(r < USB_PORTS && storage.lun[r][0].present);
    memset(out, mark, sizeof(out)); memset(in, 0, sizeof(in));
    assert(!usbStorageReadWrite(&storage, r, 0, 7, out, 1, 1, &done) && done == 1);
    assert(!usbStorageReadWrite(&storage, r, 0, 7, in, 1, 0, &done) && done == 1 && !memcmp(in, out, 512));
    assert(model.dev[device].writes && model.dev[device].reads);
}
/* Outer hub 0 on root port 1, inner hub 2 on its port 1, a stick (6) and a low speed keyboard (7) behind the inner one */
static void tree(unsigned inner_speed)
{
    fresh(8);
    model.dev[0].is_hub = 1; model.dev[2].is_hub = 1; model.dev[2].speed = inner_speed;
    place(6, 2, 2); place(7, 2, 3); model.dev[7].hid = 1; model.dev[7].speed = 2;
    if (inner_speed == 1) { model.dev[6].speed = 1; }
    modelConnect(&model, 0, 1); modelConnect(&model, 2, 1); modelConnect(&model, 6, 1); modelConnect(&model, 7, 1);
    assert(!usbStorageScan(&storage));
}
int main(void)
{
    assert(!posix_memalign((void**)&host, 65536, sizeof(*host)));
    const unsigned pool = USB_PORTS - 2;
    unsigned record, protocol, bytes; uint8_t report[64];
    const uint8_t a_down[8] = {0, 0, 4, 0, 0, 0, 0, 0};

    tree(3);
    assert(host->device[0].hub_ports == 4 && !host->device[0].route && host->device[2].hub_ports == 4 && host->device[2].route == 1);
    assert(model.hub_configures == 2 && model.dev[2].seen_route == 1 && !model.dev[2].seen_tt);
    unsigned stick = recordOf(6), kb = recordOf(7);
    assert(stick == 3 && kb == 4 && host->device[stick].configured && host->device[kb].hid_count == 1);
    assert(host->device[stick].parent == 3 && host->device[kb].parent == 3 && host->device[kb].port == 1);
    assert(model.dev[6].seen_route == 0x21 && !model.dev[6].seen_tt);
    assert(model.dev[7].seen_route == 0x31 && model.dev[7].seen_tt == (model.dev[2].slot | 3u << 8));
    readBack(6, 0x5a);
    modelHidReport(&model, 7, 0, a_down, 8, 0);
    assert(usbHidNext(host, &record, &protocol, report, &bytes) == USB_OK && record == kb && protocol == 1 && bytes == 8 && !memcmp(report, a_down, 8));
    assert(!host->errors && !host->timeouts && !host->failed);
    puts("PASS hub behind a hub: stick route 0x21, low speed keyboard route 0x31 with the inner hub as translator, both work");

    /* (d) the inner hub goes: its branch only */
    modelConnect(&model, 2, 0); assert(!usbStorageScan(&storage));
    assert(host->device[0].hub_ports == 4 && !host->device[2].slot && !host->device[2].parent && !host->device[stick].slot && !host->device[kb].slot);
    assert(model.allocated == (1u << model.dev[0].slot) && !storage.lun[stick][0].present && !host->port_state[kb].present);
    assert(usbHidNext(host, &record, &protocol, report, &bytes) == USB_BUSY);
    modelConnect(&model, 2, 1); assert(!usbStorageScan(&storage));
    assert(recordOf(2) == 2 && recordOf(6) == 3 && recordOf(7) == 4 && model.dev[6].addressed == 2 && model.dev[7].addressed == 2);
    readBack(6, 0x33);
    /* the outer hub goes: everything */
    modelConnect(&model, 0, 0); assert(!usbStorageScan(&storage));
    assert(!model.allocated && !host->failed);
    for (unsigned i = 0; i < USB_PORTS; i++) { assert(!host->device[i].slot && !host->device[i].parent && !host->port_state[i].present && !storage.lun[i][0].present); }
    modelConnect(&model, 0, 1); assert(!usbStorageScan(&storage));
    assert(recordOf(0) == 0 && recordOf(2) == 2 && recordOf(6) == 3 && recordOf(7) == 4 && model.dev[6].seen_route == 0x21);
    assert(model.dev[7].seen_tt == (model.dev[2].slot | 3u << 8) && model.dev[6].addressed == 3);
    readBack(6, 0x77);
    modelHidReport(&model, 7, 0, a_down, 8, 0);
    assert(usbHidNext(host, &record, &protocol, report, &bytes) == USB_OK && record == 4);
    assert(!host->failed && !host->timeouts);
    puts("PASS unplugging the inner hub retires its branch only, the outer hub every descendant and slot; replug brings all back");
    finish();

    /* A full speed hub behind the high speed one: the translator is the outer hub, at the port the inner hub sits on */
    tree(1);
    assert(host->device[2].hub_ports == 4 && host->device[2].speed == 1 && model.dev[2].seen_tt == (model.dev[0].slot | 1u << 8));
    assert(model.dev[6].seen_route == 0x21 && model.dev[6].seen_tt == (model.dev[0].slot | 1u << 8));
    assert(model.dev[7].seen_route == 0x31 && model.dev[7].seen_tt == (model.dev[0].slot | 1u << 8));
    readBack(6, 0x11);
    puts("PASS full speed hub behind a high speed hub: its devices name the high speed hub and its port as translator");
    finish();

    /* (c) a hub on each root port; the second hub's ports want records the first one holds */
    fresh(8);
    model.dev[0].is_hub = 1; model.dev[1].is_hub = 1; place(8, 1, 1); place(9, 1, 2);
    modelConnect(&model, 0, 1); modelConnect(&model, 1, 1);
    modelConnect(&model, 2, 1); modelConnect(&model, 3, 1); modelConnect(&model, 8, 1); modelConnect(&model, 9, 1);
    assert(!usbStorageScan(&storage));
    assert(host->device[0].hub_ports == 4 && host->device[1].hub_ports == 4 && model.hub_configures == 2);
    assert(recordOf(2) == 2 && recordOf(3) == 3 && recordOf(8) == 4 && recordOf(9) == 5);
    assert(host->device[4].port == 2 && host->device[4].parent == 2 && model.dev[8].seen_route == 1 && model.dev[9].seen_route == 2);
    readBack(2, 1); readBack(3, 2); readBack(8, 3); readBack(9, 4);
    modelConnect(&model, 1, 0); assert(!usbStorageScan(&storage));
    assert(!host->device[4].slot && !host->device[5].slot && host->device[2].configured && host->device[3].configured);
    readBack(3, 5);
    puts("PASS two hubs on two root ports: four sticks, records shared from one pool, one hub leaves and the other goes on");
    finish();

    /* (e) more devices than records: a 15 port hub, every port taken */
    fresh(pool + 1);
    model.dev[0].is_hub = 1; model.dev[0].hub_ports = 15;
    for (unsigned d = 6; d <= 16; d++) { place(d, 0, d - 1); }
    modelConnect(&model, 0, 1);
    for (unsigned d = 2; d <= 16; d++) { modelConnect(&model, d, 1); }
    assert(!usbStorageScan(&storage));
    assert(host->device[0].hub_ports == 15);
    unsigned served = 0;
    for (unsigned d = 2; d <= 16; d++) { if (recordOf(d) < USB_PORTS) { served++; assert(d - 2 < pool); } else { assert(!model.dev[d].addressed); } }
    assert(served == pool && !host->failed && !host->errors);
    readBack(2, 0x21); readBack(pool + 1, 0x22);
    for (unsigned i = 0; i < 3; i++) { assert(!usbStorageScan(&storage)); }
    assert(!model.dev[pool + 2].addressed && !host->errors);
    modelConnect(&model, 3, 0); assert(!usbStorageScan(&storage)); assert(!usbStorageScan(&storage));
    assert(recordOf(pool + 2) == 3 && model.dev[pool + 2].addressed == 1 && !model.dev[pool + 3].addressed);
    readBack(pool + 2, 0x23); readBack(2, 0x24);
    printf("PASS full pool: %u of 15 devices behind one hub served, the rest wait without errors, a freed record goes to the next\n", pool);
    finish();

    /* (f) a SuperSpeed hub is declined once; the other port is not disturbed */
    fresh(8);
    model.dev[1].is_hub = 1; model.dev[1].speed = 4;
    modelConnect(&model, 0, 1); modelConnect(&model, 1, 1);
    assert(!usbStorageScan(&storage));
    struct UsbPortState* ps = &host->port_state[1];
    assert(ps->state == USB_ENUM_FAILED && ps->attempts == 1 && ps->reason == USB_UNSUPPORTED && ps->step == USB_ENUM_HUB_VALIDATE);
    assert(!host->device[1].slot && !host->device[1].hub_ports && host->device[1].device_class == 9 && !host->failed);
    unsigned commands = host->commands;
    for (unsigned i = 0; i < 5; i++) { model.now += 2000000; assert(!usbStorageScan(&storage)); }
    assert(host->commands == commands && ps->attempts == 1 && !model.hub_configures);
    readBack(0, 0x44);
    puts("PASS SuperSpeed hub declined after one attempt, no retries, no slot kept; the stick on the other port works");
    finish();
    free(host); return 0;
}
