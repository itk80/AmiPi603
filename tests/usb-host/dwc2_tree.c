/* SPDX-License-Identifier: MPL-2.0 */
/* DWC2 host (fork src/usb/usb_dwc2.c) against a register model of the core with a tree of devices: hubs,
   disks, boot keyboards and mice at high, full and low speed. The model works packet by packet; a full or low
   speed device below a high speed hub answers only through split transactions addressed to that hub.
   Built with PI5_USB=1: eight device records, as on a Compute Module 5. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb_dwc2.h"
#include "usb_storage.h"

#define BUS 0x3e1b0000u
#define BLOCKS 512u
enum { HUB, DISK, KEYBOARD, MOUSE, OTHER };
enum { HS, FS, LS };
enum { OK, NAK, STALL };
enum { BOT_COMMAND, BOT_DATA_OUT, BOT_DATA_IN, BOT_STATUS };
struct hub_port { int dev; unsigned connected, enabled, power, c_connect, c_reset; };
struct mdev {
    int kind, speed, parent, port;                 /* parent: hub index, -1 on the controller, -2 in the drawer */
    unsigned address, pending, configured, packet0, mps;
    uint8_t setup[8], reply[256];
    unsigned reply_bytes, reply_at, stall, data_pid, toggle_in, toggle_out;
    struct hub_port ports[5];
    unsigned nports;
    uint8_t disk[BLOCKS * 512], cbw[31], csw[13], small[64];
    int bot, data_disk;
    uint32_t data_at, data_left;
    uint8_t queue[8][8];
    unsigned queued, report_bytes;
    unsigned tt_pending, tt_ep, tt_in, tt_pid, tt_len;
    uint8_t tt_data[64];
};
static struct mdev m[12];
static struct UsbHost* host;
static struct UsbStorage storage;
static uint64_t clock_us;
static uint32_t regs[0x1000 / 4], frame;
static int root_dev = -1;
static unsigned connected, enabled, power, in_reset, connect_change, enable_change;
static unsigned nyet_each, ssplits, csplits, nyets, low_packets, periodic_starts, port_disables;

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

static void device_reset(struct mdev* d)
{
    d->address = d->pending = d->configured = 0; d->toggle_in = d->toggle_out = 0; d->bot = BOT_COMMAND; d->tt_pending = 0;
    for (unsigned i = 1; i <= d->nports; i++) { d->ports[i].connected = d->ports[i].enabled = d->ports[i].power = 0; }
}
static int reachable(int i)
{
    if (m[i].parent == -1) { return root_dev == i && connected && enabled; }
    if (m[i].parent < 0) { return 0; }
    return m[m[i].parent].ports[m[i].port].enabled && m[m[i].parent].configured && reachable(m[i].parent);
}
/* The hub that must translate for device i: address in *hub, port in *port; 0 when it is reached directly */
static int translator(int i, unsigned* hub, unsigned* port)
{
    if (m[i].speed == HS) { return 0; }
    for (int c = i; m[c].parent >= 0; c = m[c].parent) {
        if (m[m[c].parent].speed == HS) { *hub = m[m[c].parent].address; *port = (unsigned)m[c].port; return 1; }
    }
    return 0;
}

static void scsi(struct mdev* d)
{
    const uint8_t* c = d->cbw + 15;
    const uint32_t expect = usbLe32(d->cbw + 8);
    memset(d->csw, 0, 13); memcpy(d->csw, "USBS", 4); memcpy(d->csw + 4, d->cbw + 4, 4);
    memset(d->small, 0, sizeof d->small);
    d->data_disk = 0; d->data_at = 0; d->data_left = 0; d->bot = BOT_STATUS;
    switch (c[0]) {
    case 0x00: case 0x35: break;
    case 0x12: d->small[1] = 0x80; d->small[4] = 31; memcpy(d->small + 8, "MODEL   TREE DISK       1.00", 28);
               d->data_left = 36; d->bot = BOT_DATA_IN; break;
    case 0x25: usbPutBe32(d->small, BLOCKS - 1); usbPutBe32(d->small + 4, 512); d->data_left = 8; d->bot = BOT_DATA_IN; break;
    case 0x03: d->small[0] = 0x70; d->small[7] = 10; d->data_left = 18; d->bot = BOT_DATA_IN; break;
    case 0x1a: d->small[0] = 3; d->data_left = 4; d->bot = BOT_DATA_IN; break;
    case 0x28: case 0x2a: {
        const uint32_t lba = usbBe32(c + 2), count = (uint32_t)c[7] << 8 | c[8];
        assert(lba < BLOCKS && count <= BLOCKS - lba && expect == count * 512);
        d->data_disk = 1; d->data_at = lba * 512; d->data_left = count * 512;
        d->bot = c[0] == 0x28 ? BOT_DATA_IN : BOT_DATA_OUT;
        break;
    }
    default: d->csw[12] = 1; break;
    }
    if (d->bot == BOT_DATA_IN && d->data_left > expect) { d->data_left = expect; }
    usbPutLe32(d->csw + 8, expect - d->data_left);
}

static void setup_packet(struct mdev* d)
{
    const uint8_t* s = d->setup;
    const unsigned value = usbLe16(s + 2), index = usbLe16(s + 4), length = usbLe16(s + 6);
    d->reply_bytes = d->reply_at = 0; d->stall = 0; d->data_pid = 2;
    memset(d->reply, 0, sizeof d->reply);
    if (s[0] == 0x80 && s[1] == 6 && s[3] == 1) {
        const uint8_t device[18] = { 18, 1, 0, 2, d->kind == HUB ? 9 : 0, 0, 0, (uint8_t)d->packet0, 0x34, 0x12, (uint8_t)d->kind, 0x56, 0, 1, 0, 0, 0, 1 };
        memcpy(d->reply, device, 18); d->reply_bytes = 18;
    } else if (s[0] == 0x80 && s[1] == 6 && s[3] == 2) {
        const uint8_t hub[] = { 9, 2, 25, 0, 1, 1, 0, 0xe0, 50, 9, 4, 0, 0, 1, 9, 0, 0, 0, 7, 5, 0x81, 3, 1, 0, 12 };
        const uint8_t disk[] = { 9, 2, 32, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 2, 8, 6, 0x50, 0,
                                 7, 5, 0x81, 2, (uint8_t)d->mps, (uint8_t)(d->mps >> 8), 0, 7, 5, 0x02, 2, (uint8_t)d->mps, (uint8_t)(d->mps >> 8), 0 };
        const uint8_t hid[] = { 9, 2, 34, 0, 1, 1, 0, 0xa0, 50, 9, 4, 0, 0, 1, 3, 1, d->kind == KEYBOARD ? 1 : 2, 0,
                                9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0, 7, 5, 0x81, 3, (uint8_t)d->mps, 0, 10 };
        const uint8_t other[] = { 9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 0xff, 0, 0, 0 };
        const uint8_t* c = d->kind == HUB ? hub : d->kind == DISK ? disk : d->kind == OTHER ? other : hid;
        d->reply_bytes = c[2]; memcpy(d->reply, c, d->reply_bytes);
    } else if (s[0] == 0 && s[1] == 5) { d->pending = value; }
    else if (s[0] == 0 && s[1] == 9) { d->configured = value; d->toggle_in = d->toggle_out = 0; }
    else if (d->kind == DISK && s[0] == 0xa1 && s[1] == 0xfe) { d->reply_bytes = 1; }
    else if (d->kind == DISK && s[0] == 2 && s[1] == 1) { if (index & 0x80) { d->toggle_in = 0; } else { d->toggle_out = 0; } }
    else if (d->kind == DISK && s[0] == 0x21 && s[1] == 0xff) { d->bot = BOT_COMMAND; }
    else if ((d->kind == KEYBOARD || d->kind == MOUSE) && s[0] == 0x21 && s[1] == 0x0b) { assert(!value); }
    else if ((d->kind == KEYBOARD || d->kind == MOUSE) && s[0] == 0x21 && s[1] == 0x0a) { if (d->kind == MOUSE) { d->stall = 1; } }
    else if (d->kind == HUB && s[0] == 0xa0 && s[1] == 6 && value == 0x2900) {
        const uint8_t h[9] = { 9, 0x29, (uint8_t)d->nports, 0, 0, 50, 0, 0, 0xff };
        memcpy(d->reply, h, 9); d->reply_bytes = 9;
    } else if (d->kind == HUB && s[0] == 0xa3 && s[1] == 0 && index >= 1 && index <= d->nports) {
        const struct hub_port* p = &d->ports[index];
        const int speed = p->dev >= 0 ? m[p->dev].speed : FS;
        usbPutLe32(d->reply, p->connected | p->enabled << 1 | p->power << 8 | (p->enabled && speed == LS ? 1u << 9 : 0) |
                             (p->enabled && speed == HS ? 1u << 10 : 0) | p->c_connect << 16 | p->c_reset << 20);
        d->reply_bytes = 4;
    } else if (d->kind == HUB && s[0] == 0x23 && s[1] == 3 && index >= 1 && index <= d->nports) {
        struct hub_port* p = &d->ports[index];
        assert(d->configured);
        if (value == 8) { p->power = 1; if (p->dev >= 0 && !p->connected) { p->connected = p->c_connect = 1; } }
        else if (value == 4) { assert(p->connected && p->power); p->enabled = p->c_reset = 1; device_reset(&m[p->dev]); }
        else { d->stall = 1; }
    } else if (d->kind == HUB && s[0] == 0x23 && s[1] == 1 && index >= 1 && index <= d->nports) {
        struct hub_port* p = &d->ports[index];
        if (value == 16) { p->c_connect = 0; } else if (value == 20) { p->c_reset = 0; }
        else if (value == 1) { p->enabled = 0; port_disables++; }
    } else { d->stall = 1; }
    if (d->reply_bytes > length) { d->reply_bytes = length; }
}

/* One packet. OUT: len bytes at data. IN: up to max bytes to data, *got says how many. */
static int packet(struct mdev* d, unsigned ep, int in, unsigned pid, uint8_t* data, unsigned len, unsigned* got)
{
    *got = 0;
    if (!ep) {
        if (pid == 3) { assert(!in && len == 8); memcpy(d->setup, data, 8); setup_packet(d); return OK; }
        const int request_in = (d->setup[0] & 0x80) && usbLe16(d->setup + 6);
        if (in && request_in) {                                   /* data stage */
            if (d->stall) { return STALL; }
            assert(pid == d->data_pid);
            unsigned n = d->reply_bytes - d->reply_at;
            if (n > d->packet0) { n = d->packet0; }
            assert(n <= len);
            memcpy(data, d->reply + d->reply_at, n); d->reply_at += n; *got = n; d->data_pid ^= 2;
            return OK;
        }
        assert(pid == 2 && !len == !in ? 1 : 1);                  /* status stage: DATA1, no data */
        assert(in != request_in);
        if (d->stall) { return STALL; }
        if (in && d->pending) { d->address = d->pending; d->pending = 0; }
        return OK;
    }
    assert(d->configured && pid == ((in ? d->toggle_in : d->toggle_out) ? 2u : 0u));
    if (d->kind == KEYBOARD || d->kind == MOUSE) {
        assert(in && ep == 1 && len == d->mps);
        if (!d->queued) { return NAK; }
        memcpy(data, d->queue[0], d->report_bytes); *got = d->report_bytes;
        memmove(d->queue[0], d->queue[1], sizeof d->queue - sizeof d->queue[0]); d->queued--;
        d->toggle_in ^= 1;
        return OK;
    }
    assert(d->kind == DISK);
    if (!in) {
        assert(ep == 2);
        if (d->bot == BOT_COMMAND) { assert(len == 31 && !memcmp(data, "USBC", 4)); memcpy(d->cbw, data, 31); scsi(d); }
        else { assert(d->bot == BOT_DATA_OUT && len <= d->data_left); memcpy(d->disk + d->data_at, data, len);
               d->data_at += len; d->data_left -= len; if (!d->data_left) { d->bot = BOT_STATUS; } }
        d->toggle_out ^= 1;
        return OK;
    }
    assert(ep == 1);
    const uint8_t* source; unsigned n;
    if (d->bot == BOT_DATA_IN) { source = d->data_disk ? d->disk + d->data_at : d->small + d->data_at; n = d->data_left; }
    else { assert(d->bot == BOT_STATUS); source = d->csw; n = 13; }
    if (n > d->mps) { n = d->mps; }
    assert(n <= len);
    memcpy(data, source, n); *got = n;
    if (d->bot == BOT_DATA_IN) { d->data_at += n; d->data_left -= n; if (!d->data_left) { d->bot = BOT_STATUS; } }
    else { d->bot = BOT_COMMAND; }
    d->toggle_in ^= 1;
    return OK;
}

static void run(void)
{
    const uint32_t ch = regs[0x500 / 4], tsiz = regs[0x510 / 4], splt = regs[0x504 / 4];
    const unsigned mps = ch & 0x7ff, ep = (ch >> 11) & 15, in = (ch >> 15) & 1, low = (ch >> 17) & 1, type = (ch >> 18) & 3;
    unsigned pid = (tsiz >> 29) & 3, packets = (tsiz >> 19) & 0x3ff, bytes = tsiz & 0x7ffff, moved = 0, got, hub = 0, hub_port = 0;
    uint8_t* p = memory(regs[0x514 / 4]);
    uint32_t why = 2;
    int target = -1;
    assert(connected && enabled && power && !in_reset && packets && !(regs[0x514 / 4] & 3));
    for (int i = 0; i < 12; i++) {
        if (reachable(i) && m[i].address == ((ch >> 22) & 127)) { assert(target < 0); target = i; }   /* one device per address */
    }
    assert(target >= 0);
    struct mdev* d = &m[target];
    assert(low == (d->speed == LS));
    if (low) { low_packets++; }
    assert(type == (!ep ? 0u : d->kind == DISK ? 2u : 3u));
    if (type == 3) { periodic_starts++; assert(((ch >> 29) & 1) == !(frame & 1)); }
    assert(ep ? mps == d->mps : mps == d->packet0 || (mps == 8 && !d->address));
    if (translator(target, &hub, &hub_port)) {
        assert(splt >> 31 && ((splt >> 7) & 127) == hub && (splt & 127) == hub_port && ((splt >> 14) & 3) == 3 && packets == 1);
        if (!((splt >> 16) & 1)) {                                 /* start split: the hub takes the packet */
            assert(in ? bytes == mps : bytes <= mps);
            ssplits++;
            d->tt_pending = 1; d->tt_ep = ep; d->tt_in = in; d->tt_pid = pid; d->tt_len = in ? mps : bytes;
            if (!in) { memcpy(d->tt_data, p, bytes); }
            why |= 0x20;
        } else {
            static unsigned waited;
            assert(d->tt_pending && d->tt_ep == ep && d->tt_in == in && d->tt_pid == pid && (in || !bytes));
            csplits++;
            if (waited < nyet_each) { waited++; nyets++; why |= 0x40; }
            else {
                waited = 0; d->tt_pending = 0;
                const int r = packet(d, ep, in, pid, in ? p : d->tt_data, d->tt_len, &got);
                if (r == NAK) { why |= 0x10; } else if (r == STALL) { why |= 8; }
                else { why |= 1; if (in) { bytes -= got; } }
            }
        }
        regs[0x510 / 4] = pid << 29 | 1u << 19 | bytes;            /* the toggle is the host's business here */
    } else {
        assert(!splt && (in ? bytes == packets * mps : bytes <= packets * mps));
        while (packets) {
            const unsigned len = in ? mps : (bytes - moved < mps ? bytes - moved : mps);
            const int r = packet(d, ep, in, pid, p + moved, len, &got);
            if (r == NAK) { assert(type == 3); why |= 0x10; break; }
            if (r == STALL) { why |= 8; break; }
            moved += in ? got : len; packets--;
            pid = pid == 3 ? 2 : pid ^ 2;
            if ((in && got < mps) || !packets) { why |= 1; break; }
        }
        regs[0x510 / 4] = pid << 29 | packets << 19 | (in ? bytes - moved : bytes);
    }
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
    case 0x010: return 1u << 31;
    case 0x014: return (regs[0x00c / 4] >> 29) & 1;
    case 0x408: return frame = (uint32_t)(clock_us / 125) & 0x3fff;
    case 0x440: return connected | connect_change << 1 | enabled << 2 | enable_change << 3 | in_reset << 8 |
                       power << 12 | (unsigned)(root_dev >= 0 ? m[root_dev].speed : 0) << 17;
    default: return regs[reg / 4];
    }
}
static void write_reg(void* c, uint32_t reg, uint32_t v)
{
    (void)c;
    assert(reg < 0x1000 && !(reg & 3));
    if (reg == 0x440) {
        assert(!(v & 4));                                          /* never write "enabled" back */
        if (v & 2) { connect_change = 0; }
        if (v & 8) { enable_change = 0; }
        power = (v >> 12) & 1;
        if (in_reset && !(v & 0x100) && connected) { enabled = 1; enable_change = 1; device_reset(&m[root_dev]); }
        in_reset = (v >> 8) & 1;
        if (in_reset) { enabled = 0; }
    } else if (reg == 0x508) { regs[reg / 4] &= ~v; }
    else if (reg == 0x500) {
        regs[reg / 4] = v;
        if ((v >> 30) == 3) { regs[0x508 / 4] |= 2; regs[reg / 4] &= ~(3u << 30); }
        else if (v >> 31) { run(); }
    } else { regs[reg / 4] = v; }
}

static void make(int i, int kind, int speed, unsigned packet0, unsigned mps)
{
    memset(&m[i], 0, sizeof m[i]);
    m[i].kind = kind; m[i].speed = speed; m[i].packet0 = packet0; m[i].mps = mps; m[i].parent = -2;
    m[i].report_bytes = kind == KEYBOARD ? 8 : 4;
    if (kind == HUB) { m[i].nports = 4; for (unsigned p = 1; p <= 4; p++) { m[i].ports[p].dev = -1; } }
}
static void plug(int hub, int port, int dev)
{
    m[dev].parent = hub; m[dev].port = port;
    if (hub < 0) { root_dev = dev; connected = connect_change = 1; enabled = 0; return; }
    struct hub_port* p = &m[hub].ports[port];
    p->dev = dev; p->enabled = 0;
    if (p->power) { p->connected = p->c_connect = 1; }
}
static void unplug(int dev)
{
    if (m[dev].parent == -1) { root_dev = -1; connected = enabled = 0; connect_change = 1; }
    else {
        struct hub_port* p = &m[m[dev].parent].ports[m[dev].port];
        p->dev = -1; p->connected = p->enabled = 0; p->c_connect = 1;
    }
    m[dev].parent = -2;
}
static void settle(void) { for (unsigned i = 0; i < 80; i++) { clock_us += 50000; assert(!usbStorageScan(&storage)); } }
/* The record the driver gave to the model's device, or -1 */
static int record(int dev)
{
    for (int i = 0; i < USB_PORTS; i++) {
        if (host->device[i].connected && m[dev].address == (unsigned)i + 1 && reachable(dev)) { return i; }
    }
    return -1;
}
static void type_report(int dev, uint8_t a, uint8_t b2)
{
    assert(m[dev].queued < 8);
    memset(m[dev].queue[m[dev].queued], 0, 8);
    m[dev].queue[m[dev].queued][0] = a; m[dev].queue[m[dev].queued][2] = b2; m[dev].queued++;
}
/* Poll as the worker does until a report comes or 100 ms pass */
static int next_report(unsigned* rec, unsigned* protocol, uint8_t* report, unsigned* bytes)
{
    for (unsigned i = 0; i < 100; i++) {
        const int r = usbDwc2HidNext(host, rec, protocol, report, bytes);
        if (r != USB_BUSY) { return r; }
        clock_us += 1000;
    }
    return USB_BUSY;
}
static void pattern(uint8_t* p, unsigned n, unsigned seed) { for (unsigned i = 0; i < n; i++) { p[i] = (uint8_t)(i * 31 + seed + (i >> 9)); } }

enum { HUB_A, DISK_HS, KEYS_LS, DISK_FS, HUB_B, MOUSE_FS, KEYS2, KEYS3, KEYS4, STRANGE };

int main(void)
{
    static uint8_t a[65536], b[65536];
    uint8_t report[64];
    unsigned n, rec, protocol, bytes;
    assert(USB_PORTS == 8);
    assert(!posix_memalign((void**)&host, 65536, sizeof(*host)));
    const struct UsbPlatform io = { 0, read_reg, write_reg, dma, barrier, barrier, micros, relax, 0x1000 };
    assert(!usbDwc2Init(host, &io));
    usbStorageInit(&storage, host);
    make(HUB_A, HUB, HS, 64, 1); make(DISK_HS, DISK, HS, 64, 512); make(KEYS_LS, KEYBOARD, LS, 8, 8);
    make(DISK_FS, DISK, FS, 64, 64); make(HUB_B, HUB, HS, 64, 1); make(MOUSE_FS, MOUSE, FS, 8, 4);
    make(KEYS2, KEYBOARD, LS, 8, 8); make(KEYS3, KEYBOARD, FS, 8, 8); make(KEYS4, KEYBOARD, LS, 8, 8);
    make(STRANGE, OTHER, FS, 8, 8);

    /* a low speed keyboard straight on the port */
    plug(-1, 0, KEYS_LS);
    settle();
    assert(host->device[0].connected && host->device[0].hid_count == 1 && host->device[0].hid[0].protocol == 1);
    assert(!host->device[0].configured && regs[0x404 / 4] == 60000 && !ssplits && low_packets);
    assert(next_report(&rec, &protocol, report, &bytes) == USB_BUSY && !host->errors);
    type_report(KEYS_LS, 2, 4); type_report(KEYS_LS, 0, 0);
    assert(!next_report(&rec, &protocol, report, &bytes) && rec == 0 && protocol == 1 && bytes == 8 && report[0] == 2 && report[2] == 4);
    assert(!next_report(&rec, &protocol, report, &bytes) && bytes == 8 && !report[0] && !report[2]);
    assert(next_report(&rec, &protocol, report, &bytes) == USB_BUSY && periodic_starts > 2);
    unplug(KEYS_LS);
    settle();
    assert(!host->device[0].connected && !host->device[0].hid_count);
    puts("PASS DWC2 low speed keyboard on the port: low speed packets, reports in order, nothing when idle, unplug");

    /* hub A: high speed disk, low speed keyboard, full speed disk, hub B with a full speed mouse */
    plug(HUB_A, 1, DISK_HS); plug(HUB_A, 2, KEYS_LS); plug(HUB_A, 3, DISK_FS); plug(HUB_A, 4, HUB_B); plug(HUB_B, 1, MOUSE_FS);
    plug(-1, 0, HUB_A);
    settle();
    const int r_disk = record(DISK_HS), r_keys = record(KEYS_LS), r_slow = record(DISK_FS), r_hub = record(HUB_B), r_mouse = record(MOUSE_FS);
    assert(record(HUB_A) == 0 && host->device[0].hub_ports == 4 && regs[0x404 / 4] == 7500);
    assert(r_disk > 0 && r_keys > 0 && r_slow > 0 && r_hub > 0 && r_mouse > 0);
    assert(host->device[r_hub].hub_ports == 4 && host->device[r_hub].parent == 1 && host->device[r_hub].hub_port == 4);
    assert(host->device[r_mouse].parent == (unsigned)r_hub + 1 && host->device[r_mouse].hid[0].protocol == 2);
    assert(host->device[r_disk].configured && host->device[r_slow].configured && !host->device[r_keys].configured);
    assert(storage.lun[r_disk][0].present && storage.lun[r_slow][0].present && storage.lun[r_disk][0].blocks == BLOCKS);
    assert(ssplits && csplits >= ssplits && !host->failed);
    puts("PASS DWC2 tree: hub, hub behind hub, two disks, keyboard and mouse get their records; slow devices through splits");

    for (unsigned i = 0; i < 2; i++) {
        const int r = i ? r_slow : r_disk; const int dev = i ? DISK_FS : DISK_HS;
        const unsigned before = ssplits;
        pattern(a, 65536, 3 + i);
        assert(!usbStorageReadWrite(&storage, (unsigned)r, 0, 40, a, 128, 1, &n) && n == 128 && !memcmp(m[dev].disk + 40 * 512, a, 65536));
        memset(b, 0, 65536);
        nyet_each = i ? 2 : 0;
        assert(!usbStorageReadWrite(&storage, (unsigned)r, 0, 40, b, 128, 0, &n) && n == 128 && !memcmp(a, b, 65536));
        nyet_each = 0;
        assert(i ? ssplits >= before + 2 * 1024 : ssplits == before);   /* 64 byte packets one by one, or none at high speed */
    }
    assert(nyets >= 2 * 1024 && !host->failed);
    puts("PASS DWC2 disks behind the hub: 64 KiB written and read back at high speed and through splits with NYET");

    type_report(KEYS_LS, 1, 0x14); type_report(MOUSE_FS, 1, 0xfe);
    unsigned seen = 0;
    for (unsigned i = 0; i < 2; i++) {
        assert(!next_report(&rec, &protocol, report, &bytes));
        if ((int)rec == r_keys) { assert(protocol == 1 && bytes == 8 && report[0] == 1 && report[2] == 0x14); seen |= 1; }
        else { assert((int)rec == r_mouse && protocol == 2 && bytes == 4 && report[0] == 1 && report[2] == 0xfe); seen |= 2; }
    }
    assert(seen == 3 && next_report(&rec, &protocol, report, &bytes) == USB_BUSY);
    nyet_each = 2;
    for (unsigned i = 0; i < 5; i++) {
        type_report(MOUSE_FS, (uint8_t)i, 9);
        assert(!next_report(&rec, &protocol, report, &bytes) && (int)rec == r_mouse && report[0] == i);
    }
    nyet_each = 0;
    assert(!host->errors && !host->failed);
    puts("PASS DWC2 keyboard and mouse behind hubs: each through its own hub and port, toggles kept over seven reports, NYET");

    /* the mouse goes and comes back; then the records run out */
    unplug(MOUSE_FS);
    settle();
    assert(!host->device[r_mouse].connected && !host->device[r_mouse].parent && next_report(&rec, &protocol, report, &bytes) == USB_BUSY);
    plug(HUB_B, 1, MOUSE_FS);
    settle();
    assert(record(MOUSE_FS) > 0);
    type_report(MOUSE_FS, 4, 1);
    assert(!next_report(&rec, &protocol, report, &bytes) && (int)rec == record(MOUSE_FS) && report[0] == 4);
    plug(HUB_B, 2, KEYS2); plug(HUB_B, 3, KEYS3);
    settle();
    assert(record(KEYS2) > 0 && record(KEYS3) > 0);            /* eight records: all taken now */
    plug(HUB_B, 4, KEYS4);
    settle();
    assert(record(KEYS4) < 0 && !m[HUB_B].ports[4].enabled && !host->failed);
    unplug(KEYS3);
    settle();
    assert(record(KEYS4) > 0);
    type_report(KEYS4, 0, 7);
    assert(!next_report(&rec, &protocol, report, &bytes) && (int)rec == record(KEYS4) && report[2] == 7);
    puts("PASS DWC2 replug and full house: a ninth device waits for a free record and gets it");

    /* a device of no use: its port is switched off, the others go on */
    unplug(KEYS4); unplug(KEYS2);
    settle();
    const unsigned disables = port_disables;
    plug(HUB_B, 2, STRANGE);
    settle();
    assert(port_disables == disables + 1 && !m[HUB_B].ports[2].enabled && record(STRANGE) < 0);
    pattern(a, 512, 9);
    assert(!usbStorageReadWrite(&storage, (unsigned)r_slow, 0, 1, a, 1, 1, &n) && !memcmp(m[DISK_FS].disk + 512, a, 512));
    puts("PASS DWC2 unknown device behind a hub: refused once, its port off, nothing left at address 0");

    /* the whole tree goes with the hub and comes back */
    unplug(HUB_A);
    assert(usbStorageReadWrite(&storage, (unsigned)r_disk, 0, 0, b, 1, 0, &n) != USB_OK);
    settle();
    for (unsigned i = 0; i < USB_PORTS; i++) { assert(!host->device[i].connected && !host->device[i].parent && !storage.lun[i][0].present); }
    plug(-1, 0, HUB_A);
    settle();
    assert(record(DISK_HS) > 0 && record(DISK_FS) > 0 && record(KEYS_LS) > 0 && record(MOUSE_FS) > 0 && !host->failed);
    assert(storage.lun[record(DISK_HS)][0].present && storage.lun[record(DISK_FS)][0].present);
    memset(b, 0, 512);
    assert(!usbStorageReadWrite(&storage, (unsigned)record(DISK_FS), 0, 1, b, 1, 0, &n) && !memcmp(a, b, 512));
    puts("PASS DWC2 hub unplugged and back: every record and unit goes, the tree is found again");
    return 0;
}
