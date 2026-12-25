/* SPDX-License-Identifier: MPL-2.0 */
/* DWC2 host (fork src/usb/usb_dwc2.c) against a register model of the core in buffer DMA mode with one
   bulk-only mass storage device on the port. The storage layer above is the production one. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb_dwc2.h"
#include "usb_storage.h"

#define BUS 0x3e1b0000u                 /* where the arena sits for the controller */
#define BLOCKS 8192u
static struct UsbHost* host;
static struct UsbStorage storage;
static uint8_t disk[BLOCKS * 512];
static uint64_t clock_us;

/* the core */
static uint32_t regs[0x1000 / 4];
static unsigned connected, enabled, power, in_reset, connect_change, enable_change, speed;
/* the device */
static unsigned address, pending_address, configured, stall_max_lun, packet = 512;
static uint8_t setup[8], reply[512];
static unsigned reply_bytes, reply_at, control_stall;
static unsigned toggle_out, toggle_in;          /* what the device expects/sends next: 0 or 1 */
static uint8_t cbw[31], csw[13];
static enum { BOT_COMMAND, BOT_DATA_OUT, BOT_DATA_IN, BOT_STATUS } bot;
static uint32_t data_at, data_left;            /* byte position on the disk, or in reply for small answers */
static int data_disk;
/* faults and counters */
static unsigned nak_before, nak_after_two, in_error, in_silent, pings, naks, chunks, max_packets, writes, port_enable_written;

static uint64_t micros(void* c) { (void)c; return clock_us += 20; }
static void relax(void* c) { (void)c; }
static void barrier(void* c, void* p, size_t n) { (void)c; (void)p; (void)n; }
static uint64_t dma(void* c, const void* p, size_t n)
{
    (void)c;
    const uintptr_t at = (uintptr_t)p - (uintptr_t)host;
    assert(at < sizeof(*host) && n <= sizeof(*host) - at);
    return BUS + at;
}
static uint8_t* memory(uint32_t bus) { assert(bus >= BUS && bus - BUS < sizeof(*host)); return (uint8_t*)host + (bus - BUS); }

static void scsi(void)
{
    const uint8_t* c = cbw + 15;
    const uint32_t expect = usbLe32(cbw + 8);
    memset(csw, 0, sizeof csw);
    memcpy(csw, "USBS", 4); memcpy(csw + 4, cbw + 4, 4);
    memset(reply, 0, sizeof reply);
    data_disk = 0; data_at = 0; data_left = 0;
    bot = BOT_STATUS;
    switch (c[0]) {
    case 0x00: case 0x35: break;                                   /* TEST UNIT READY, SYNCHRONIZE CACHE */
    case 0x12: reply[0] = 0; reply[1] = 0x80; reply[4] = 31; memcpy(reply + 8, "MODEL   DWC2 DISK       1.00", 28);
               data_left = 36; bot = BOT_DATA_IN; break;
    case 0x25: usbPutBe32(reply, BLOCKS - 1); usbPutBe32(reply + 4, 512); data_left = 8; bot = BOT_DATA_IN; break;
    case 0x03: reply[0] = 0x70; reply[7] = 10; data_left = 18; bot = BOT_DATA_IN; break;
    case 0x1a: reply[0] = 3; data_left = 4; bot = BOT_DATA_IN; break;   /* MODE SENSE(6): not write protected */
    case 0x28: case 0x2a: {
        const uint32_t lba = usbBe32(c + 2), count = (uint32_t)c[7] << 8 | c[8];
        assert(lba < BLOCKS && count <= BLOCKS - lba && expect == count * 512);
        data_disk = 1; data_at = lba * 512; data_left = count * 512;
        bot = c[0] == 0x28 ? BOT_DATA_IN : BOT_DATA_OUT;
        if (c[0] == 0x2a) { writes++; }
        break;
    }
    default: csw[12] = 1; break;                                   /* not supported: failed, no data */
    }
    if (bot == BOT_DATA_IN && data_left > expect) { data_left = expect; }
    usbPutLe32(csw + 8, expect - data_left);
}

/* One channel start: the whole programmed transfer, or up to the point where the device or a fault stops it */
static void run(void)
{
    const uint32_t ch = regs[0x500 / 4], tsiz = regs[0x510 / 4];
    const unsigned mps = ch & 0x7ff, ep = (ch >> 11) & 15, in = (ch >> 15) & 1, type = (ch >> 18) & 3;
    unsigned pid = (tsiz >> 29) & 3, packets = (tsiz >> 19) & 0x3ff, bytes = tsiz & 0x7ffff, moved = 0, done = 0;
    uint8_t* p = memory(regs[0x514 / 4]);
    uint32_t why = 2;                                              /* halted */
    assert(connected && enabled && power && !in_reset && ((ch >> 22) & 127) == address);
    assert(packets && packets <= 511 && !(regs[0x514 / 4] & 3) && !regs[0x504 / 4]);
    assert(in ? bytes == packets * mps : bytes <= packets * mps && (bytes + mps > packets * mps || (!bytes && packets == 1)));
    chunks++;
    if (packets > max_packets) { max_packets = packets; }
    if (tsiz >> 31) { assert(!in && speed == 0); pings++; }
    if (!ep) {
        assert(type == 0 && (mps == 64 || (mps == 8 && speed && !address)));   /* full speed: 8 until the descriptor says more */
        if (pid == 3) {                                            /* SETUP */
            assert(!in && bytes == 8);
            memcpy(setup, p, 8);
            reply_bytes = reply_at = 0; control_stall = 0;
            memset(reply, 0, sizeof reply);
            const unsigned length = usbLe16(setup + 6);
            if (setup[0] == 0x80 && setup[1] == 6 && setup[3] == 1) {
                static const uint8_t device[18] = { 18, 1, 0, 2, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1 };
                memcpy(reply, device, 18); reply_bytes = 18;
            } else if (setup[0] == 0x80 && setup[1] == 6 && setup[3] == 2) {
                const uint8_t config[] = { 9, 2, 32, 0, 1, 1, 0, 0x80, 50,
                                           9, 4, 0, 0, 2, 8, 6, 0x50, 0,
                                           7, 5, 0x81, 2, (uint8_t)packet, (uint8_t)(packet >> 8), 0,
                                           7, 5, 0x02, 2, (uint8_t)packet, (uint8_t)(packet >> 8), 0 };
                memcpy(reply, config, sizeof config); reply_bytes = sizeof config;
            } else if (setup[0] == 0 && setup[1] == 5) { pending_address = setup[2]; }
            else if (setup[0] == 0 && setup[1] == 9) { configured = setup[2]; toggle_in = toggle_out = 0; }
            else if (setup[0] == 0xa1 && setup[1] == 0xfe) { if (stall_max_lun) { control_stall = 1; } reply_bytes = 1; }
            else if (setup[0] == 2 && setup[1] == 1) { if (setup[4] & 0x80) { toggle_in = 0; } else { toggle_out = 0; } }
            else if (setup[0] == 0x21 && setup[1] == 0xff) { bot = BOT_COMMAND; }
            else { control_stall = 1; }
            if (reply_bytes > length) { reply_bytes = length; }
            done = 1; pid = 2;
        } else {
            assert(pid == 2);                                      /* data and status stages start at DATA1 */
            if (control_stall) { why |= 8; }
            else if (in) {
                unsigned n = reply_bytes - reply_at;
                if (n > bytes) { n = bytes; }
                memcpy(p, reply + reply_at, n); reply_at += n; moved = n; done = 1;
                packets -= (n + mps - 1) / mps ? (n + mps - 1) / mps : 1;
                if (!usbLe16(setup + 6) || !(setup[0] & 0x80)) {   /* that was the status stage */
                    if (pending_address) { address = pending_address; pending_address = 0; }
                }
            } else { assert(!bytes); done = 1; packets = 0; }
        }
    } else if (!in) {
        assert(ep == 2 && type == 2 && mps == packet && configured);
        unsigned accept = packets;
        if (nak_before) { nak_before--; accept = 0; }
        else if (nak_after_two && packets > 2) { nak_after_two--; accept = 2; }
        for (unsigned i = 0; i < accept; i++) {
            unsigned n = bytes - moved < mps ? bytes - moved : mps;
            assert(pid == (toggle_out ? 2u : 0u));
            if (bot == BOT_COMMAND) { assert(n == 31 && !memcmp(p, "USBC", 4)); memcpy(cbw, p, 31); scsi(); }
            else { assert(bot == BOT_DATA_OUT && data_disk && n <= data_left); memcpy(disk + data_at, p + moved, n);
                   data_at += n; data_left -= n; if (!data_left) { bot = BOT_STATUS; } }
            moved += n; toggle_out ^= 1; pid = toggle_out ? 2 : 0; packets--;
        }
        if (accept == ((tsiz >> 19) & 0x3ff)) { done = 1; } else { why |= 0x10; naks++; }
    } else {
        assert(ep == 1 && type == 2 && mps == packet && configured);
        if (in_silent) { return; }                                 /* NAK for ever: the channel stays enabled */
        if (in_error) { in_error--; why |= 0x80; }
        else {
            assert(pid == (toggle_in ? 2u : 0u));
            const uint8_t* source; unsigned n;
            if (bot == BOT_DATA_IN) { source = data_disk ? disk + data_at : reply + data_at; n = data_left; }
            else { assert(bot == BOT_STATUS); source = csw; n = 13; }
            if (n > bytes) { n = bytes; }
            memcpy(p, source, n);
            const unsigned sent = n / mps + (n % mps || n < bytes || !n ? 1 : 0);   /* with the short packet */
            if (bot == BOT_DATA_IN) { data_at += n; data_left -= n; if (!data_left) { bot = BOT_STATUS; } }
            else { bot = BOT_COMMAND; }
            moved = n; done = 1; packets -= sent > packets ? packets : sent;
            if (sent & 1) { toggle_in ^= 1; }
            pid = toggle_in ? 2 : 0;
        }
    }
    if (done) { why |= 1; }
    regs[0x510 / 4] = pid << 29 | packets << 19 | (in ? bytes - moved : (tsiz & 0x7ffff));
    regs[0x508 / 4] |= why;
    regs[0x500 / 4] &= ~(1u << 31);
}

static uint32_t read_reg(void* c, uint32_t reg)
{
    (void)c;
    assert(reg < 0x1000 && !(reg & 3));
    switch (reg) {
    case 0x040: return 0x4f54280a;
    case 0x048: return 2u << 3;
    case 0x010: return 1u << 31;                                   /* idle; reset and flushes are over at once */
    case 0x014: return (regs[0x00c / 4] >> 29) & 1;
    case 0x440: return connected | connect_change << 1 | enabled << 2 | enable_change << 3 | in_reset << 8 |
                       power << 12 | speed << 17;
    default: return regs[reg / 4];
    }
}
static void write_reg(void* c, uint32_t reg, uint32_t v)
{
    (void)c;
    assert(reg < 0x1000 && !(reg & 3));
    if (reg == 0x440) {
        if (v & 4) { port_enable_written++; enabled = 0; }         /* write one to clear: the port goes off */
        if (v & 2) { connect_change = 0; }
        if (v & 8) { enable_change = 0; }
        power = (v >> 12) & 1;
        if (in_reset && !(v & 0x100) && connected) { enabled = 1; enable_change = 1; address = 0; configured = 0; bot = BOT_COMMAND; }
        in_reset = (v >> 8) & 1;
        if (in_reset) { enabled = 0; }
    } else if (reg == 0x508) { regs[reg / 4] &= ~v; }
    else if (reg == 0x500) {
        regs[reg / 4] = v;
        if ((v >> 30) == 3) { regs[0x508 / 4] |= 2; regs[reg / 4] &= ~(3u << 30); }   /* disabled by the host */
        else if (v >> 31) { run(); }
    } else { regs[reg / 4] = v; }
}
static void plug(unsigned full_speed, unsigned packet_bytes)
{
    connected = 1; connect_change = 1; enabled = 0; speed = full_speed; packet = packet_bytes;
    address = configured = 0; toggle_in = toggle_out = 0; bot = BOT_COMMAND;
}
static void unplug(void) { connected = 0; enabled = 0; connect_change = 1; }
static void settle(void) { for (unsigned i = 0; i < 40; i++) { clock_us += 50000; assert(!usbStorageScan(&storage)); } }
static void pattern(uint8_t* p, unsigned n, unsigned seed) { for (unsigned i = 0; i < n; i++) { p[i] = (uint8_t)(i * 31 + seed + (i >> 9)); } }

int main(void)
{
    static uint8_t a[65536], b[65536];
    unsigned n;
    assert(!posix_memalign((void**)&host, 65536, sizeof(*host)));
    const struct UsbPlatform io = { 0, read_reg, write_reg, dma, barrier, barrier, micros, relax, 0x1000 };
    assert(!usbDwc2Init(host, &io) && usbDwc2Owns(host) && power && (regs[0x00c / 4] >> 29) & 1 && regs[0x008 / 4] == 0x30);
    usbStorageInit(&storage, host);
    settle();
    assert(!storage.lun[0][0].present && !host->device[0].connected);
    puts("PASS DWC2 start: core identity, forced host mode, DMA, port power, no device");

    plug(0, 512);
    settle();
    struct UsbDevice* d = &host->device[0];
    assert(d->configured && d->ep_in == 0x81 && d->ep_out == 2 && d->packet_in == 512 && address == 1 && configured == 1);
    assert(d->vendor == 0x1234 && d->product == 0x5678 && regs[0x404 / 4] == 7500);
    assert(storage.lun[0][0].present && storage.lun[0][0].blocks == BLOCKS && storage.lun[0][0].block_bytes == 512);
    assert(!storage.lun[0][1].present && !port_enable_written);
    puts("PASS DWC2 high speed disk: reset, address, descriptors, configuration, capacity");

    static const unsigned counts[] = { 1, 3, 8, 127, 128 };
    for (unsigned i = 0; i < 5; i++) {
        const unsigned bytes = counts[i] * 512, lba = 11 + i * 300;
        pattern(a, bytes, i + 1);
        assert(!usbStorageReadWrite(&storage, 0, 0, lba, a, counts[i], 1, &n) && n == counts[i]);
        assert(!memcmp(disk + lba * 512, a, bytes));
        memset(b, 0, bytes);
        assert(!usbStorageReadWrite(&storage, 0, 0, lba, b, counts[i], 0, &n) && n == counts[i] && !memcmp(a, b, bytes));
    }
    assert(!usbStorageSync(&storage, 0, 0) && writes == 5);
    assert(usbStorageReadWrite(&storage, 0, 0, BLOCKS, a, 1, 1, &n) == USB_RANGE && writes == 5);
    puts("PASS DWC2 write, read back and sync: 1 to 128 blocks, medium contents, range refusal");

    pattern(a, 65536, 77);
    nak_before = 3; nak_after_two = 2;
    unsigned before = naks;
    assert(!usbStorageReadWrite(&storage, 0, 0, 4000, a, 128, 1, &n) && n == 128 && !memcmp(disk + 4000 * 512, a, 65536));
    assert(naks == before + 5 && pings == 5 && writes == 6);
    in_error = 2;
    assert(!usbStorageReadWrite(&storage, 0, 0, 4000, b, 128, 0, &n) && n == 128 && !memcmp(a, b, 65536));
    assert(!in_error && !host->failed);
    puts("PASS DWC2 faults: OUT refused before and inside a transfer goes on where it stopped with PING, IN errors retried");

    in_silent = 1;
    before = host->timeouts;
    {
        uint8_t command[31] = { 'U', 'S', 'B', 'C', 9, 9, 9, 9, 0, 0, 0, 0, 0, 0, 6 };
        assert(!usbBulk(host, d, 0, command, 31, &n) && n == 31);
        assert(usbBulk(host, d, 1, b, 13, &n) == USB_TIMEOUT && !n && host->timeouts == before + 1 && !host->failed);
        in_silent = 0;
        assert(!usbBulk(host, d, 1, b, 13, &n) && n == 13 && !memcmp(b, "USBS", 4));
    }
    puts("PASS DWC2 silent device: the channel is stopped after 5 s, the host stays usable");

    unplug();
    assert(usbStorageReadWrite(&storage, 0, 0, 0, b, 1, 0, &n) != USB_OK);
    settle();
    assert(!storage.lun[0][0].present && !d->configured);
    const uint32_t generation = d->generation;
    stall_max_lun = 1; max_packets = 0;
    plug(1, 64);
    settle();
    assert(d->configured && d->generation != generation && d->max_lun == 0 && d->packet_in == 64 && regs[0x404 / 4] == 60000);
    assert(storage.lun[0][0].present);
    pattern(a, 65536, 5);
    assert(!usbStorageReadWrite(&storage, 0, 0, 100, a, 128, 1, &n) && n == 128);
    assert(!usbStorageReadWrite(&storage, 0, 0, 100, b, 128, 0, &n) && n == 128 && !memcmp(a, b, 65536));
    assert(max_packets == 511 && pings == 5 && !port_enable_written && !host->failed);
    puts("PASS DWC2 unplug and a full speed disk: units go, come back, refused Get Max LUN, 1024 packets in parts");
    return 0;
}
