/*
 * DWC2 (Synopsys OTG) as a USB host: the USB 2.0 port of a Compute Module 4 or 5 on a carrier made for the
 * Compute Module 4 (pins 103/105). Same entry points as the xHCI host, so mass storage runs unchanged on top.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Polled, buffer DMA, one channel, one transfer at a time, like the xHCI host here.
 * Devices: bulk-only mass storage, boot keyboards and mice, hubs (nested too). Record 0 is the device on the
 * port, the other records are taken by devices behind hubs as they appear; the USB address is record + 1.
 * A full or low speed device behind a high speed hub is reached with split transactions through that hub.
 * Limit: one channel, so a keyboard waits while one storage request runs (64 KiB at most); no isochronous
 * transfers, no hub interrupt endpoint (the port status is asked for ten times a second instead).
 */
#include "usb_dwc2.h"

enum {
    GAHBCFG = 0x008, GUSBCFG = 0x00c, GRSTCTL = 0x010, GINTSTS = 0x014, GINTMSK = 0x018, GRXFSIZ = 0x024,
    GNPTXFSIZ = 0x028, GSNPSID = 0x040, GHWCFG2 = 0x048, HPTXFSIZ = 0x100, HCFG = 0x400, HFIR = 0x404,
    HFNUM = 0x408, HAINTMSK = 0x418, HPRT = 0x440, HCCHAR = 0x500, HCSPLT = 0x504, HCINT = 0x508,
    HCINTMSK = 0x50c, HCTSIZ = 0x510, HCDMA = 0x514, PCGCCTL = 0xe00
};
enum { PORT_CONNECTED = 1, PORT_CONNECT_CHANGE = 2, PORT_ENABLED = 4, PORT_ENABLE_CHANGE = 8,
       PORT_OVERCURRENT_CHANGE = 0x20, PORT_RESET = 0x100, PORT_POWER = 0x1000,
       PORT_W1C = PORT_CONNECT_CHANGE | PORT_ENABLED | PORT_ENABLE_CHANGE | PORT_OVERCURRENT_CHANGE };
enum { INT_COMPLETE = 1, INT_HALTED = 2, INT_AHB = 4, INT_STALL = 8, INT_NAK = 0x10, INT_ACK = 0x20, INT_NYET = 0x40,
       INT_ERRORS = 0x780 };                       /* transaction, babble, frame overrun, data toggle */
enum { PID_DATA0 = 0, PID_DATA1 = 2, PID_SETUP = 3 };
enum { MAX_PACKETS = 511 };                        /* packet count of one channel start, as Linux has for this core */
enum { IDLE, DEBOUNCE, READY, BACKOFF, FAILED };
enum { HIGH, FULL, LOW };                          /* speeds as the port register has them */
enum { HID_MIN_MS = 4, HID_MAX_MS = 20, HID_WAIT_MS = 4, HUB_POLL_US = 100000 };

struct dev {
    uint8_t address, packet0, speed, tt_address, tt_port;   /* tt: the high speed hub which talks to a slower device */
    unsigned toggle[2], hid_toggle[2], hid_ms[2];           /* toggle[1]: bulk IN */
    uint64_t hid_due[2];
};
static struct {
    struct UsbHost* host;
    unsigned state, tries;
    uint64_t at, hubs_at;
    struct dev dev[USB_PORTS];
    uint32_t count[8];                             /* interrupt transfers: see usbDwc2Counters */
} dw;

static uint32_t rd(struct UsbHost* h, unsigned reg) { return h->io.read(h->io.context, reg); }
static void wr(struct UsbHost* h, unsigned reg, uint32_t v) { h->io.write(h->io.context, reg, v); }
static uint64_t now(struct UsbHost* h) { return h->io.micros(h->io.context); }
static void relax(struct UsbHost* h) { if (h->io.relax) { h->io.relax(h->io.context); } }
static void sleep_ms(struct UsbHost* h, unsigned ms)
{
    const uint64_t end = now(h) + ms * 1000ull;
    while (now(h) < end) { relax(h); }
}
/* Wait until (register & mask) == value */
static int wait_for(struct UsbHost* h, unsigned reg, uint32_t mask, uint32_t value, unsigned ms)
{
    const uint64_t end = now(h) + ms * 1000ull;
    for (;;) {
        if ((rd(h, reg) & mask) == value) { return 1; }
        if (now(h) >= end) { return (rd(h, reg) & mask) == value; }
        relax(h);
    }
}
/* HPRT has write-one-to-clear bits beside the control bits: writing back "enabled" would switch the port off */
static void port(struct UsbHost* h, uint32_t set, uint32_t clear)
{
    wr(h, HPRT, ((rd(h, HPRT) & ~(uint32_t)PORT_W1C) & ~clear) | set);
}
static int fatal(struct UsbHost* h, int r) { h->failed = 1; h->last_error = (unsigned)r; h->errors++; return r; }

int usbDwc2Owns(const struct UsbHost* h) { return dw.host && dw.host == h; }
/* Interrupt transfers so far: started, reports, nothing to say, hub not ready after four asks, start refused,
   timed out, failed; and the microframe of the last start that the hub did not finish */
void usbDwc2Counters(uint32_t out[8]) { for (unsigned i = 0; i < 8; i++) { out[i] = dw.count[i]; } }

int usbDwc2Init(struct UsbHost* h, const struct UsbPlatform* io)
{
    usbZero(h, sizeof(*h));
    usbZero(&dw, sizeof(dw));
    h->io = *io;
    if ((rd(h, GSNPSID) & 0xfffff000u) != 0x4f542000u) { return USB_UNSUPPORTED; }   /* "OT2" */
    if (((rd(h, GHWCFG2) >> 3) & 3) != 2) { return USB_UNSUPPORTED; }                  /* internal DMA */
    wr(h, GAHBCFG, 0);                                  /* no interrupt line: polled */
    wr(h, GINTMSK, 0);
    wr(h, PCGCCTL, 0);
    /* Core reset. Up to 4.20a the bit clears by itself, later cores raise "done" (bit 29) instead. */
    if (!wait_for(h, GRSTCTL, 1u << 31, 1u << 31, 100)) { return USB_TIMEOUT; }
    wr(h, GRSTCTL, rd(h, GRSTCTL) | 1);
    {
        const uint64_t end = now(h) + 100000;
        for (;;) {
            const uint32_t v = rd(h, GRSTCTL);
            if (!(v & 1)) { break; }
            if (v & (1u << 29)) { wr(h, GRSTCTL, (v & ~1u) | (1u << 29)); break; }
            if (now(h) >= end) { return USB_TIMEOUT; }
            relax(h);
        }
    }
    if (!wait_for(h, GRSTCTL, 1u << 31, 1u << 31, 100)) { return USB_TIMEOUT; }
    /* Internal UTMI+ PHY with an 8 bit interface (the BCM2835 settings of this core), host mode forced: the
       ID pin of the carrier decides nothing. No HNP, no SRP. */
    uint32_t cfg = rd(h, GUSBCFG);
    cfg &= ~((1u << 3) | (1u << 4) | (1u << 8) | (1u << 9) | (0xfu << 10) | (1u << 30));
    wr(h, GUSBCFG, cfg | (9u << 10) | (1u << 29));
    if (!wait_for(h, GINTSTS, 1, 1, 200)) { return USB_TIMEOUT; }                      /* current mode: host */
    wr(h, HCFG, rd(h, HCFG) & ~7u);                     /* 30/60 MHz PHY clock, high speed allowed */
    wr(h, GRXFSIZ, 774);
    wr(h, GNPTXFSIZ, 256u << 16 | 774);
    wr(h, HPTXFSIZ, 512u << 16 | 1030);
    wr(h, GRSTCTL, 0x10u << 6 | 1u << 5);               /* flush every transmit FIFO, then the receive FIFO */
    if (!wait_for(h, GRSTCTL, 1u << 5, 0, 100)) { return USB_TIMEOUT; }
    wr(h, GRSTCTL, 1u << 4);
    if (!wait_for(h, GRSTCTL, 1u << 4, 0, 100)) { return USB_TIMEOUT; }
    wr(h, HAINTMSK, 0);
    wr(h, HCINTMSK, 0);
    wr(h, GAHBCFG, 0x30);                               /* DMA; bit 4 as Linux sets for the Broadcom integration */
    port(h, PORT_POWER, 0);
    dw.host = h;
    h->running = 1; h->ports = 1;
    return USB_OK;
}

int usbDwc2Stop(struct UsbHost* h)
{
    if (!usbDwc2Owns(h)) { return USB_ABSENT; }
    port(h, 0, PORT_POWER);
    h->running = 0; dw.host = 0;
    return USB_OK;
}


/* The device on the port is there and the port still enabled (an unplug or a babble disables the port) */
static int attached(struct UsbHost* h)
{
    return (rd(h, HPRT) & (PORT_CONNECTED | PORT_ENABLED)) == (PORT_CONNECTED | PORT_ENABLED);
}

/* One endpoint transfer on channel 0. buffer is DMA memory; an IN buffer has room for whole packets.
   type 3 (interrupt): one packet, USB_BUSY when the device has nothing to say.
   Through a hub's transaction translator every packet is a start split, then complete splits until the hub
   has the answer; the data toggle is counted here then, the core keeps it otherwise. */
static int transfer(struct UsbHost* h, const struct dev* v, unsigned endpoint, int in, unsigned type, unsigned* pid,
                    uint8_t* buffer, unsigned size, unsigned packet, unsigned* actual, unsigned timeout_ms)
{
    const uint64_t end = now(h) + timeout_ms * 1000ull;
    const int split = v->tt_address != 0, periodic = type == 3;
    unsigned done = 0, errors = 0, ping = 0, complete = 0, nyet = 0, start_frame = 0;
    *actual = 0;
    h->transfers++;
    for (;;) {
        unsigned packets = (size - done + packet - 1) / packet;
        if (!packets) { packets = 1; }                  /* a zero length packet */
        if (packets > MAX_PACKETS) { packets = MAX_PACKETS; }
        if (split) { packets = 1; }
        unsigned bytes = in ? packets * packet : size - done;
        if (!in && bytes > packets * packet) { bytes = packets * packet; }
        const uint64_t bus = h->io.dma(h->io.context, buffer + done, bytes ? bytes : packet);
        if (!bus || bus >> 32) { return fatal(h, USB_RANGE); }
        if (!attached(h)) { return USB_ABSENT; }
        if (periodic && split && !complete) {
            /* The hub runs the slow transaction inside one frame: start in its first microframes, never near
               the end (a start in microframe 6 is not allowed, one in 5 or 7 leaves no room for the answer) */
            while ((rd(h, HFNUM) & 7) != 7 && now(h) < end) { relax(h); }
            start_frame = rd(h, HFNUM) & 7;
        }
        wr(h, HCINT, 0x7ff);
        wr(h, HCSPLT, split ? 1u << 31 | (complete ? 1u << 16 : 0) | 3u << 14 | (unsigned)v->tt_address << 7 | v->tt_port : 0);
        /* the data of an OUT packet went with the start split: the complete split carries none */
        wr(h, HCTSIZ, (ping ? 1u << 31 : 0) | *pid << 29 | packets << 19 | (complete && !in ? 0 : bytes));
        wr(h, HCDMA, (uint32_t)bus);
        wr(h, HCCHAR, packet | endpoint << 11 | (in ? 1u << 15 : 0) | (v->speed == LOW ? 1u << 17 : 0) | type << 18 |
                      1u << 20 | (unsigned)v->address << 22 |
                      (periodic && !(rd(h, HFNUM) & 1) ? 1u << 29 : 0) |   /* periodic: in the next (micro)frame */
                      1u << 31);
        for (;;) {
            if (rd(h, HCINT) & INT_HALTED) { break; }
            if (now(h) >= end || !attached(h)) {
                /* Stop the channel ourselves: a device which only says NAK never ends an IN transfer */
                if (rd(h, HCCHAR) & (1u << 31)) {
                    wr(h, HCCHAR, rd(h, HCCHAR) | 1u << 30 | 1u << 31);
                    if (!wait_for(h, HCINT, INT_HALTED, INT_HALTED, 100)) { return fatal(h, USB_TIMEOUT); }
                }
                if (!periodic) { h->timeouts++; }
                return attached(h) ? USB_TIMEOUT : USB_ABSENT;
            }
            /* the hub keeps the answer of a keyboard for a few microframes only: no other work in between */
            if (!(periodic && split)) { relax(h); }
        }
        const uint32_t why = rd(h, HCINT), left = rd(h, HCTSIZ);
        if (!split) { *pid = (left >> 29) & 3; }        /* the core keeps the data toggle */
        if (why & INT_STALL) { h->stalls++; return USB_STALL; }
        if (why & INT_AHB) { return fatal(h, USB_IO); }
        if (split && !complete && (why & INT_ACK) && !(why & (INT_NAK | INT_ERRORS))) {
            complete = 1; nyet = 0;                     /* the hub took the start split */
            continue;
        }
        if ((why & INT_COMPLETE) && (!split || complete)) {
            if (split && *pid != PID_SETUP) { *pid ^= PID_DATA1; }
            complete = 0;
            if (in) {
                const unsigned got = bytes - (left & 0x7ffff);
                if (got > bytes) { return fatal(h, USB_PROTOCOL); }
                done += got;
                if (got < bytes || done >= size) { break; }   /* a short packet ends the transfer */
            } else {
                done += bytes;
                if (done >= size) { break; }
            }
            errors = 0; ping = 0;
            continue;
        }
        /* Halted without completion: count the packets which went through and go on from there */
        if (!split) {
            unsigned moved = (packets - ((left >> 19) & 0x3ff)) * packet;
            if (moved > bytes) { moved = bytes; }
            done += moved;
        }
        if (why & INT_ERRORS) {
            h->errors++; complete = 0;
            if (++errors >= 3) { return USB_IO; }
        } else if (split && complete && (why & INT_NYET)) {
            if (periodic && ++nyet >= 4) { dw.count[3]++; dw.count[7] = start_frame; return USB_BUSY; }   /* the hub has nothing yet */
        } else if (why & (INT_NAK | INT_NYET | INT_ACK)) {
            if (periodic) { dw.count[complete || !split ? 2 : 4]++; return USB_BUSY; }
            complete = 0;
            ping = !split && v->speed == HIGH && !in;   /* high speed OUT: ask before sending the data again */
        } else { return fatal(h, USB_PROTOCOL); }
        if (now(h) >= end) { if (!periodic) { h->timeouts++; } return USB_TIMEOUT; }
        if (!(periodic && split)) { relax(h); }
    }
    *actual = done > size ? size : done;
    return USB_OK;
}

static int control(struct UsbHost* h, const struct dev* v, uint8_t type, uint8_t request, uint16_t value,
                   uint16_t index, void* data, unsigned size, unsigned* actual)
{
    uint8_t* setup = h->data, * stage = h->data + 64;
    unsigned n, pid = PID_SETUP;
    const int in = !!(type & 0x80);
    *actual = 0;
    if (size > 4096 || (size && !data)) { return USB_RANGE; }
    setup[0] = type; setup[1] = request; setup[2] = (uint8_t)value; setup[3] = (uint8_t)(value >> 8);
    setup[4] = (uint8_t)index; setup[5] = (uint8_t)(index >> 8); setup[6] = (uint8_t)size; setup[7] = (uint8_t)(size >> 8);
    if (size && !in) { usbCopy(stage, data, size); }
    h->io.publish(h->io.context, h->data, 64 + size);
    int r = transfer(h, v, 0, 0, 0, &pid, setup, 8, v->packet0, &n, 1000);
    if (r) { return r; }
    if (size) {
        pid = PID_DATA1;
        r = transfer(h, v, 0, in, 0, &pid, stage, size, v->packet0, actual, 1000);
        if (r) { return r; }
    }
    pid = PID_DATA1;                                    /* status: the other direction, always DATA1 */
    r = transfer(h, v, 0, !size || !in, 0, &pid, stage + 4096, 0, v->packet0, &n, 1000);
    if (r) { return r; }
    if (*actual > size) { *actual = size; }             /* never more than the caller's buffer */
    if (size && in) { h->io.acquire(h->io.context, stage, size); usbCopy(data, stage, *actual); }
    return USB_OK;
}

static struct dev* state_of(struct UsbHost* h, struct UsbDevice* d) { return &dw.dev[d - h->device]; }

int usbDwc2Control(struct UsbHost* h, struct UsbDevice* d, uint8_t type, uint8_t request, uint16_t value,
                   uint16_t index, void* data, unsigned size, unsigned* actual)
{
    if (!actual) { return USB_RANGE; }
    *actual = 0;
    if (h->failed || !h->running || !d->connected) { return USB_ABSENT; }
    return control(h, state_of(h, d), type, request, value, index, data, size, actual);
}

int usbDwc2Bulk(struct UsbHost* h, struct UsbDevice* d, int in, void* data, unsigned size, unsigned* actual)
{
    if (!actual) { return USB_RANGE; }
    *actual = 0;
    if (h->failed || !h->running || !d->configured) { return USB_ABSENT; }
    if (!size || size > USB_IO_BYTES || !data) { return USB_RANGE; }
    if (!in) { usbCopy(h->data, data, size); }
    h->io.publish(h->io.context, h->data, size);
    struct dev* v = state_of(h, d);
    int r = transfer(h, v, (in ? d->ep_in : d->ep_out) & 15, in, 2, &v->toggle[!!in], h->data, size,
                     in ? d->packet_in : d->packet_out, actual, 5000);
    if (r) { *actual = 0; return r; }
    if (in) { h->io.acquire(h->io.context, h->data, size); usbCopy(data, h->data, *actual); }
    return USB_OK;
}

int usbDwc2ClearHalt(struct UsbHost* h, struct UsbDevice* d, unsigned endpoint)
{
    unsigned n;
    int r = usbDwc2Control(h, d, 2, 1, 0, (uint16_t)endpoint, 0, 0, &n);
    if (!r) { state_of(h, d)->toggle[!!(endpoint & 0x80)] = PID_DATA0; }   /* the device starts again at DATA0, so do we */
    return r;
}

/* Never waits for long. USB_OK: one report of a keyboard (protocol 1) or mouse (2). USB_BUSY: nothing new. */
int usbDwc2HidNext(struct UsbHost* h, unsigned* record, unsigned* protocol, uint8_t* report, unsigned* bytes)
{
    if (h->failed || !h->running) { return USB_IO; }
    for (unsigned i = 0; i < USB_PORTS; i++) {
        struct UsbDevice* d = &h->device[i];
        struct dev* v = &dw.dev[i];
        for (unsigned k = 0; d->connected && k < d->hid_count; k++) {
            unsigned n;
            if (now(h) < v->hid_due[k]) { continue; }
            v->hid_due[k] = now(h) + v->hid_ms[k] * 1000ull;
            int r = transfer(h, v, d->hid[k].endpoint & 15, 1, 3, &v->hid_toggle[k], d->report[k], d->hid[k].packet,
                             d->hid[k].packet, &n, HID_WAIT_MS);
            if (h->failed) { return USB_IO; }
            dw.count[0]++;
            if (r == USB_TIMEOUT) { dw.count[5]++; }
            if (r == USB_BUSY || r == USB_TIMEOUT) { continue; }
            if (r) {                                    /* usbDwc2Poll starts it again */
                d->connected = 0; h->errors++; dw.count[6]++;
                h->port_state[i].reason = (unsigned)r; h->port_state[i].step = USB_ENUM_HID; h->port_state[i].failures++;
                continue;
            }
            if (!n) { continue; }
            dw.count[1]++;
            h->io.acquire(h->io.context, d->report[k], sizeof(d->report[k]));
            usbCopy(report, d->report[k], n);
            *record = i; *protocol = d->hid[k].protocol; *bytes = n;
            return USB_OK;
        }
    }
    return USB_BUSY;
}

/* The device answers at address 0 after its port was reset; v->speed and the tt fields are set.
   Gives it its address and makes a hub, a keyboard or mouse, or a disk ready. */
static int configure(struct UsbHost* h, unsigned record)
{
    struct UsbDevice* d = &h->device[record];
    struct UsbPortState* s = &h->port_state[record];
    struct dev* v = &dw.dev[record];
    uint8_t b[512], hid_interface[2] = {0, 0}, hid_interval[2] = {0, 0};
    unsigned n, kind = 0, hub = 0, hids = 0;
    v->address = 0; v->packet0 = v->speed == HIGH ? 64 : 8;
    v->toggle[0] = v->toggle[1] = PID_DATA0;
    d->speed = v->speed == HIGH ? 3 : v->speed == FULL ? 1 : 2;   /* as the xHCI host numbers them */
    s->step = USB_ENUM_DEVICE8;
    int r = control(h, v, 0x80, 6, 0x100, 0, b, 8, &n);
    if (r) { return r; }
    if (n < 8 || (b[7] != 8 && b[7] != 16 && b[7] != 32 && b[7] != 64)) { return USB_PROTOCOL; }
    v->packet0 = b[7];
    s->step = USB_ENUM_ADDRESS;
    r = control(h, v, 0, 5, (uint16_t)(record + 1), 0, 0, 0, &n);
    if (r) { return r; }
    v->address = (uint8_t)(record + 1);
    sleep_ms(h, 10);
    s->step = USB_ENUM_DEVICE18;
    r = control(h, v, 0x80, 6, 0x100, 0, b, 18, &n);
    if (r) { return r; }
    if (n < 18) { return USB_PROTOCOL; }
    d->vendor = usbLe16(b + 8); d->product = usbLe16(b + 10); d->device_class = b[4];
    s->step = USB_ENUM_CONFIG9;
    r = control(h, v, 0x80, 6, 0x200, 0, b, 9, &n);
    if (r) { return r; }
    unsigned total = usbLe16(b + 2);
    if (n < 9 || total < 9) { return USB_PROTOCOL; }
    if (total > sizeof(b)) { total = sizeof(b); }
    s->step = USB_ENUM_CONFIG_FULL;
    r = control(h, v, 0x80, 6, 0x200, 0, b, total, &n);
    if (r) { return r; }
    d->configuration = b[5];
    /* Interfaces: bulk-only mass storage with the SCSI command set (8/6/0x50), a hub (9), boot keyboards and
       mice (3/1/1 and 3/1/2, up to two: a wireless receiver carries both).
       Limit: boot protocol only, as in the xHCI host; a device with a keyboard and a disk is a keyboard. */
    d->ep_in = d->ep_out = 0;
    for (unsigned at = 0; at + 2 <= n && b[at] >= 2 && at + b[at] <= n; at += b[at]) {
        if (b[at + 1] == 4 && b[at] >= 9) {
            kind = 0;
            if (b[at + 5] == 8 && b[at + 6] == 6 && b[at + 7] == 0x50 && !(d->ep_in && d->ep_out)) {
                kind = 1; d->interface = b[at + 2]; d->ep_in = d->ep_out = 0;
            } else if (b[at + 5] == 9) { hub = 1; }
            else if (b[at + 5] == 3 && b[at + 6] == 1 && (b[at + 7] == 1 || b[at + 7] == 2) && !b[at + 3] && hids < 2) {
                kind = 2; d->hid[hids].protocol = b[at + 7]; hid_interface[hids] = b[at + 2];
            }
        } else if (b[at + 1] == 5 && b[at] >= 7 && kind == 1 && (b[at + 3] & 3) == 2) {
            const unsigned size = usbLe16(b + at + 4) & 0x7ff;
            if (b[at + 2] & 0x80) { if (!d->ep_in) { d->ep_in = b[at + 2]; d->packet_in = size; } }
            else if (!d->ep_out) { d->ep_out = b[at + 2]; d->packet_out = size; }
        } else if (b[at + 1] == 5 && b[at] >= 7 && kind == 2 && (b[at + 3] & 3) == 3 && (b[at + 2] & 0x80)) {
            const unsigned size = usbLe16(b + at + 4) & 0x7ff;
            if (size && size <= sizeof(d->report[0]) && (b[at + 2] & 15)) {
                d->hid[hids].endpoint = b[at + 2]; d->hid[hids].packet = size; hid_interval[hids] = b[at + 6];
                hids++;
            }
            kind = 0;
        }
    }
    const int storage = !hub && !hids;
    if (storage && (!d->ep_in || !d->ep_out || !d->packet_in || !d->packet_out || USB_IO_BYTES % d->packet_in)) {
        return USB_UNSUPPORTED;
    }
    s->step = USB_ENUM_SET_CONFIG;
    r = control(h, v, 0, 9, (uint16_t)d->configuration, 0, 0, 0, &n);
    if (r) { return r; }
    if (hub) {
        s->step = USB_ENUM_HUB_DESCRIPTOR;
        r = control(h, v, 0xa0, 6, 0x2900, 0, b, 9, &n);
        if (r) { return r; }
        if (n < 7 || !b[2]) { return USB_PROTOCOL; }
        const unsigned ports = b[2] > 15 ? 15 : b[2], power_ms = b[5] * 2 < 100 ? 100 : b[5] * 2;
        for (unsigned i = 1; i <= ports; i++) {
            s->step = USB_ENUM_PORT_POWER;
            r = control(h, v, 0x23, 3, 8, (uint16_t)i, 0, 0, &n);
            if (r) { return r; }
        }
        s->step = USB_ENUM_POWER_GOOD;
        sleep_ms(h, power_ms);
        d->device_class = 9; d->hub_power_ms = power_ms; d->hub_ports = ports;
    } else if (hids) {
        for (unsigned k = 0; k < hids; k++) {
            s->step = USB_ENUM_HID;
            r = control(h, v, 0x21, 0x0b, 0, hid_interface[k], 0, 0, &n);   /* SET_PROTOCOL: boot */
            if (r && r != USB_STALL) { return r; }
            r = control(h, v, 0x21, 0x0a, 0, hid_interface[k], 0, 0, &n);   /* SET_IDLE 0: a report only on a change */
            if (r && r != USB_STALL) { return r; }
            /* bInterval: milliseconds, or 2^(n-1) microframes at high speed */
            unsigned ms = hid_interval[k];
            if (v->speed == HIGH) { ms = ms > 7 ? HID_MAX_MS : ((1u << (ms ? ms - 1 : 0)) + 7) / 8; }
            v->hid_ms[k] = ms < HID_MIN_MS ? HID_MIN_MS : ms > HID_MAX_MS ? HID_MAX_MS : ms;
            v->hid_toggle[k] = PID_DATA0; v->hid_due[k] = 0;
        }
        d->device_class = 3; d->hid_count = hids;
    } else {
        s->step = USB_ENUM_MAX_LUN;
        b[0] = 0;                                       /* into the large buffer: GCC 15 misreads a one byte target */
        r = control(h, v, 0xa1, 0xfe, 0, (uint16_t)d->interface, b, 1, &n);
        if (r == USB_STALL) { b[0] = 0; }               /* allowed: one unit */
        else if (r) { return r; }
        d->max_lun = b[0] > 15 ? 0 : b[0];
        d->device_class = 8; d->configured = 1;
    }
    d->connected = 1; d->generation++;
    return USB_OK;
}

/* The device of this record and everything behind it is gone. keep: its place on the hub stays taken. */
static void retire(struct UsbHost* h, unsigned record, int keep)
{
    struct UsbDevice* d = &h->device[record];
    const unsigned parent = d->parent, hub_port = d->hub_port; const uint32_t generation = d->generation + 1;
    for (unsigned i = 1; i < USB_PORTS; i++) { if (h->device[i].parent == record + 1) { retire(h, i, 0); } }
    usbZero(d, sizeof(*d)); usbZero(&dw.dev[record], sizeof(dw.dev[record]));
    d->generation = generation; d->port = 1;
    if (keep) { d->parent = parent; d->hub_port = hub_port; }
    else { usbZero(&h->port_state[record], sizeof(h->port_state[record])); }
}

static void attempt_failed(struct UsbHost* h, unsigned record, int r)
{
    struct UsbPortState* s = &h->port_state[record];
    const unsigned step = s->step;
    retire(h, record, 1);
    s->step = step; s->reason = (unsigned)r; s->failures++; s->attempts++;
    if (r == USB_UNSUPPORTED || s->attempts >= USB_ENUM_TRIES) { s->state = USB_ENUM_FAILED; }
    else { s->state = USB_ENUM_BACKOFF; s->retry_at = now(h) + 1000000; }
}

/* Reset the port of the controller; USB_OK with the speed of the device in its record */
static int root_reset(struct UsbHost* h)
{
    h->port_state[0].step = USB_ENUM_ROOT_RESET;
    port(h, PORT_RESET, 0);
    sleep_ms(h, 60);
    port(h, 0, PORT_RESET);
    sleep_ms(h, 20);
    h->resets++;
    const uint32_t status = rd(h, HPRT);
    if (!(status & PORT_ENABLED)) { return USB_IO; }
    port(h, PORT_ENABLE_CHANGE | PORT_CONNECT_CHANGE, 0);
    usbZero(&dw.dev[0], sizeof(dw.dev[0]));
    dw.dev[0].speed = (status >> 17) & 3;
    wr(h, HFIR, dw.dev[0].speed == HIGH ? 7500 : 60000);   /* one (micro)frame of the 60 MHz PHY clock */
    return USB_OK;
}

/* Ports of one hub: what came, what went, and one start attempt per device that is due */
static int poll_hub(struct UsbHost* h, unsigned hr)
{
    const struct dev* hv = &dw.dev[hr];
    for (unsigned p = 1; p <= h->device[hr].hub_ports; p++) {
        uint8_t b[4]; unsigned n, child = 0;
        int r = control(h, hv, 0xa3, 0, 0, (uint16_t)p, b, 4, &n);
        if (r || n != 4) { return r ? r : USB_PROTOCOL; }
        uint32_t status = usbLe32(b);
        for (unsigned bit = 16; bit <= 20; bit++) {
            if (status & (1u << bit)) { r = control(h, hv, 0x23, 1, (uint16_t)bit, (uint16_t)p, 0, 0, &n); if (r) { return r; } }
        }
        for (unsigned i = 1; i < USB_PORTS; i++) {
            if (h->device[i].parent == hr + 1 && h->device[i].hub_port == p) { child = i; }
        }
        if (child && (!(status & 1) || (status & (1u << 16)))) { retire(h, child, 0); child = 0; h->changes++; }
        if (!(status & 1)) { continue; }
        if (!child) {
            /* Limit: USB_PORTS records for the whole tree; a device beyond that waits until one leaves */
            for (unsigned i = 1; i < USB_PORTS && !child; i++) { if (!h->device[i].parent) { child = i; } }
            if (!child) { continue; }
            h->device[child].parent = hr + 1; h->device[child].hub_port = p; h->device[child].port = 1;
            struct UsbPortState* fresh = &h->port_state[child];
            usbZero(fresh, sizeof(*fresh));
            fresh->present = 1; fresh->state = USB_ENUM_PENDING; fresh->step = USB_ENUM_CHILD_DEBOUNCE;
            fresh->retry_at = now(h) + 100000;          /* a stable attach before the reset */
            h->changes++;
            continue;
        }
        struct UsbDevice* d = &h->device[child];
        struct UsbPortState* s = &h->port_state[child];
        if (s->state == USB_ENUM_READY) {
            if (d->connected) { continue; }
            retire(h, child, 1);                        /* it stopped answering: start it again */
            s->state = USB_ENUM_BACKOFF; s->retry_at = now(h) + 1000000;
            continue;
        }
        if (s->state == USB_ENUM_FAILED || now(h) < s->retry_at) { continue; }
        s->step = USB_ENUM_CHILD_RESET;
        r = control(h, hv, 0x23, 3, 4, (uint16_t)p, 0, 0, &n);
        if (r) { return r; }
        for (unsigned i = 0; i < 20; i++) {
            sleep_ms(h, 10);
            r = control(h, hv, 0xa3, 0, 0, (uint16_t)p, b, 4, &n);
            if (r || n != 4) { return r ? r : USB_PROTOCOL; }
            status = usbLe32(b);
            if (!(status & 0x10)) { break; }
        }
        r = control(h, hv, 0x23, 1, 20, (uint16_t)p, 0, 0, &n);
        if (r) { return r; }
        sleep_ms(h, 10);
        if ((status & 0x13) != 3) { r = USB_IO; }       /* connected, enabled, reset over */
        else {
            struct dev* v = &dw.dev[child];
            usbZero(v, sizeof(*v));
            v->speed = status & (1u << 9) ? LOW : status & (1u << 10) ? HIGH : FULL;
            if (v->speed != HIGH) {
                if (hv->speed == HIGH) { v->tt_address = hv->address; v->tt_port = (uint8_t)p; }
                else { v->tt_address = hv->tt_address; v->tt_port = hv->tt_port; }
            }
            r = configure(h, child);
        }
        if (h->failed) { return r; }
        if (!r) { s->state = USB_ENUM_READY; s->reason = 0; s->step = USB_ENUM_NONE; continue; }
        (void)control(h, hv, 0x23, 1, 1, (uint16_t)p, 0, 0, &n);   /* port off: nothing may stay at address 0 */
        attempt_failed(h, child, r);
    }
    return USB_OK;
}

int usbDwc2Poll(struct UsbHost* h)
{
    if (h->failed || !h->running) { return USB_ABSENT; }
    struct UsbDevice* d = &h->device[0];
    struct UsbPortState* s = &h->port_state[0];
    uint32_t status = rd(h, HPRT);
    if (status & PORT_CONNECT_CHANGE) { port(h, PORT_CONNECT_CHANGE, 0); h->changes++; }
    if (!(status & PORT_CONNECTED) || (dw.state == READY && !(status & PORT_ENABLED))) {
        if (d->connected || dw.state != IDLE) { retire(h, 0, 0); }   /* gone: every unit disappears for the guest */
        dw.state = IDLE; dw.tries = 0;
        return USB_OK;
    }
    switch (dw.state) {
    case IDLE:
        dw.state = DEBOUNCE; dw.at = now(h) + 100000;
        s->present = 1; s->state = USB_ENUM_PENDING; s->step = USB_ENUM_DEBOUNCE;
        break;
    case BACKOFF:
    case DEBOUNCE: {
        if (now(h) < dw.at) { break; }
        int r = root_reset(h);
        if (!r) { r = configure(h, 0); }
        if (h->failed) { return r; }
        if (!r) {
            dw.state = READY; dw.tries = 0;
            s->state = USB_ENUM_READY; s->reason = 0; s->step = USB_ENUM_NONE;
        } else {
            attempt_failed(h, 0, r);
            s->present = 1; s->attempts = ++dw.tries;
            if (r == USB_UNSUPPORTED || dw.tries >= USB_ENUM_TRIES) { dw.state = FAILED; s->state = USB_ENUM_FAILED; }
            else { dw.state = BACKOFF; dw.at = now(h) + 1000000; s->state = USB_ENUM_BACKOFF; }
        }
        break;
    }
    case READY:
        if (!d->connected) {                            /* a keyboard or hub which stopped answering: start again */
            retire(h, 0, 1);
            dw.state = BACKOFF; dw.at = now(h) + 1000000;
            s->present = 1; s->state = USB_ENUM_BACKOFF;
        }
        break;
    default: break;                                     /* FAILED until it is unplugged */
    }
    if (now(h) >= dw.hubs_at) {
        dw.hubs_at = now(h) + HUB_POLL_US;
        for (unsigned i = 0; i < USB_PORTS; i++) {
            if (!h->device[i].hub_ports || !h->device[i].connected) { continue; }
            int r = poll_hub(h, i);
            if (h->failed) { return r; }
            if (r) {                                    /* its own port starts the hub again */
                h->device[i].connected = 0; h->errors++;
                h->port_state[i].reason = (unsigned)r; h->port_state[i].step = USB_ENUM_PORT_STATUS; h->port_state[i].failures++;
            }
        }
    }
    return USB_OK;
}
