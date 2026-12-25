/* SPDX-License-Identifier: MPL-2.0 */
#include "config.h"
#if PPC_BOARD && PPC_USB
#include "usb_xhci.h"
#if PPC_USB_DWC2
#include "usb_dwc2.h"   /* the other host controller behind the same entry points */
#endif

// xHCI 1.2b chapters 4-6. Single owner; one outstanding TD/command. All waits
// use elapsed time and a stuck-clock guard, not a CPU-speed-dependent poll limit.
#define TYPE(n) ((uint32_t)(n) << 10)
#define IOC (1u << 5)
#define PORT_CHANGES (0x7fu << 17)
static uint32_t rd(struct UsbHost* h, unsigned r) { return h->io.read(h->io.context, r); }
static void wr(struct UsbHost* h, unsigned r, uint32_t v) { h->io.write(h->io.context, r, v); }
static void wr64(struct UsbHost* h, unsigned r, uint64_t v)
{
    wr(h, r, (uint32_t)v); wr(h, r + 4, (uint32_t)(v >> 32));
}
static uint64_t dma(struct UsbHost* h, const void* p, size_t n) { return h->io.dma(h->io.context, p, n); }
static void publish(struct UsbHost* h, void* p, size_t n) { h->io.publish(h->io.context, p, n); }
static void acquire(struct UsbHost* h, void* p, size_t n) { h->io.acquire(h->io.context, p, n); }
const char* usbEnumStepName(unsigned step)
{
    static const char* const names[] = {"none", "root-debounce", "root-reset", "root-reset-recovery",
        "enable-slot", "address-device", "get-device-8", "evaluate-ep0", "get-device-18",
        "get-config-9", "get-config-full", "hub-validate", "set-configuration", "get-hub-descriptor",
        "configure-hub-slot", "port-power", "power-good-wait", "get-port-status", "clear-port-change",
        "child-reset", "child-reset-wait", "child-reset-recovery", "configure-bulk", "get-max-lun", "child-debounce",
        "configure-hid"};
    return step < sizeof(names)/sizeof(*names) ? names[step] : "unknown";
}
static void step(struct UsbHost* h, unsigned stage, unsigned detail)
{
    h->enum_step=stage; h->enum_detail=detail; h->completion_code=0; h->command_type=0;
}
/* A fast Pi can execute millions of polls before the specified interval.
 * Only a clock which does not move for 10M consecutive polls trips this guard. */
static int clockStuck(struct UsbHost* h, uint64_t* last, unsigned* still)
{
    uint64_t now=h->io.micros(h->io.context);
    if(now!=*last) { *last=now; *still=0; return 0; }
    return ++*still>10000000u;
}
static int delay(struct UsbHost* h, unsigned us)
{
    uint64_t start=h->io.micros(h->io.context),last=start; unsigned still=0;
    for(;;) {
        if(h->io.micros(h->io.context)-start>=us) return USB_OK;
        if(clockStuck(h,&last,&still)) { h->timeouts++; return USB_TIMEOUT; }
        h->io.relax(h->io.context);
    }
}
static int waitBits(struct UsbHost* h, unsigned r, uint32_t mask, uint32_t bits, unsigned us)
{
    uint64_t start=h->io.micros(h->io.context),last=start; unsigned still=0;
    for(;;) {
        if((rd(h,r)&mask)==bits) return USB_OK;
        if(h->io.micros(h->io.context)-start>=us || clockStuck(h,&last,&still)) break;
        h->io.relax(h->io.context);
    }
    h->timeouts++; return USB_TIMEOUT;
}
int usbHostStop(struct UsbHost* h)
{
#if PPC_USB_DWC2
    if (usbDwc2Owns(h)) { return usbDwc2Stop(h); }
#endif
    wr(h, h->op, rd(h, h->op) & ~1u);
    int r = waitBits(h, h->op + 4, 1, 1, 100000);
    h->running = 0;
    // DMA memory stays resident even when halt cannot be confirmed.
    if (r) { h->failed = 1; }
    return r;
}
static int fatal(struct UsbHost* h, int r)
{
    h->errors++; h->last_error = (unsigned)r; h->failed = 1;
    (void)usbHostStop(h);
    return r;
}
static void ringInit(struct UsbHost* h, struct UsbRing* r)
{
    usbZero(r, sizeof(*r)); r->cycle = 1;
    publish(h, r->trb, sizeof(r->trb));
}
static uint64_t enqueue(struct UsbHost* h, struct UsbRing* r, uint64_t p, uint32_t s, uint32_t c)
{
    // The last TRB is a Link with Toggle Cycle. No ring reuse before completion.
    if (r->next == USB_RING_TRBS - 1) {
        uint8_t* t = r->trb[r->next];
        usbPutLe64(t, dma(h, r->trb, sizeof(r->trb)));
        usbPutLe32(t + 8, 0); usbPutLe32(t + 12, TYPE(6) | 2 | r->cycle);
        publish(h, t, 16); r->next = 0; r->cycle ^= 1;
    }
    uint8_t* t = r->trb[r->next++];
    usbPutLe64(t, p); usbPutLe32(t + 8, s); usbPutLe32(t + 12, c | r->cycle);
    publish(h, t, 16);
    return dma(h, t, 16);
}
static int event(struct UsbHost* h, uint8_t out[16])
{
    uint8_t* t = h->events[h->event_next];
    acquire(h, t, 16);
    if ((usbLe32(t + 12) & 1) != h->event_cycle) { return 0; }
    usbCopy(out, t, 16);
    if (++h->event_next == USB_RING_TRBS) { h->event_next = 0; h->event_cycle ^= 1; }
    wr64(h, h->runtime + 0x38, dma(h, h->events[h->event_next], 16) | 8); // ERDP, EHB
    if (((usbLe32(out + 12) >> 10) & 63) == 34) {
        unsigned port = usbLe32(out) >> 24;
        if (port && port <= h->ports) { h->dirty |= 1u << (port - 1); }
    }
    return 1;
}
/* The report of a keyboard or mouse may finish while another transfer or a command is awaited. */
static int hidEvent(struct UsbHost* h, const uint8_t* e)
{
    uint64_t p = usbLe64(e); uint32_t s = usbLe32(e + 8), slot = usbLe32(e + 12) >> 24;
    for (unsigned i = 0; i < USB_PORTS; i++) {
        struct UsbDevice* d = &h->device[i];
        for (unsigned k = 0; d->slot == slot && k < d->hid_count; k++) {
            if (d->hid[k].pending != p) { continue; }
            unsigned residue = s & 0xffffff;
            d->hid[k].pending = 0; d->hid[k].done = 1; d->hid[k].code = s >> 24;
            d->hid[k].bytes = residue > d->hid[k].packet ? 0 : d->hid[k].packet - residue;
            return 1;
        }
    }
    return 0;
}
static int completion(struct UsbHost* h, unsigned type, unsigned slot, unsigned endpoint,
                      const uint64_t* pointers, unsigned n, unsigned port, uint32_t* result,
                      unsigned* completed_slot)
{
    uint64_t start=h->io.micros(h->io.context),last=start; unsigned still=0;
    uint8_t e[16];
    for (;;) {
        if (rd(h, h->op + 4) & ((1u << 2) | (1u << 12))) { return fatal(h, USB_IO); }
        if (port) {
            uint32_t port_state = rd(h, h->op + 0x400 + 16 * (port - 1));
            struct UsbDevice* device = &h->device[port - 1];
            if (!(port_state & 1) || ((device->configured || device->hub_ports || device->hid_count) && (port_state & (1u << 17)))) {
                h->dirty |= 1u << (port - 1); device->configured = device->connected = 0;
                return USB_ABSENT;
            }
        }
        if (event(h, e)) {
            uint32_t c = usbLe32(e + 12), s = usbLe32(e + 8);
            unsigned et = (c >> 10) & 63;
            if (et == 34) { continue; }
            int match = 0;
            for (unsigned i = 0; i < n; i++) { match |= usbLe64(e) == pointers[i]; }
            if (et != type || !match || (slot && c >> 24 != slot) ||
                (type == 32 && ((c >> 16) & 31) != endpoint)) {
                if (et != 32 || !hidEvent(h, e)) { h->stale_events++; }
                continue;
            }
            *result = s; h->completion_code=s>>24;
            if (completed_slot) { *completed_slot = c >> 24; }
            switch (s >> 24) {
                case 1: case 13: return USB_OK;
                case 6: h->stalls++; return USB_STALL;
                case 4: /* USB transaction error: retire this device, not controller DMA. */
                    if (type==32) for (unsigned i=0;i<USB_PORTS;i++) {
                        struct UsbDevice* d=&h->device[i];
                        if (d->slot!=slot) continue;
                        d->connected=d->configured=0;
                        if(!d->parent) h->dirty|=1u<<(d->port-1);
                        h->errors++;h->last_error=USB_IO;return USB_ABSENT;
                    }
                    return fatal(h,USB_IO);
                default:
                    /* A completed rejected command has no outstanding DMA TD.
                     * Let enumeration disable its slot and retry with backoff. */
                    if(type==33) return USB_IO;
                    return fatal(h, USB_IO);
            }
        }
        if (h->io.micros(h->io.context) - start >= 1000000 || clockStuck(h,&last,&still)) { break; }
        h->io.relax(h->io.context);
    }
    h->timeouts++;
    // Do not recycle buffers/rings after an unacknowledged transfer or command.
    return fatal(h, USB_TIMEOUT);
}
static int command(struct UsbHost* h, unsigned type, unsigned slot, unsigned ep,
                   uint64_t pointer, unsigned* new_slot)
{
    if (h->failed || !h->running) { return USB_IO; }
    h->completion_code=0; h->command_type=type;
    uint64_t p = enqueue(h, &h->command, pointer, 0, TYPE(type) | slot << 24 | ep << 16);
    uint32_t result = 0;
    h->commands++; wr(h, h->doorbell, 0);
    int r = completion(h, 33, slot, 0, &p, 1, 0, &result, new_slot);
    if (!r && (result >> 24) != 1) { return fatal(h, USB_PROTOCOL); }
    return r;
}
#if PI5_USB
/* Exercise both ring cycle bits without addressing a device. */
int usbHostCheckRings(struct UsbHost* h)
{
    for (unsigned i=0; i<2*USB_RING_TRBS+1; ++i) {
        int rc=command(h,23,0,0,0,NULL); /* xHCI No Op Command */
        if (rc) return rc;
    }
    return USB_OK;
}
#endif
int usbHostInit(struct UsbHost* h, const struct UsbPlatform* io)
{
    if (!h || !io || !io->read || !io->write || !io->dma || !io->publish || !io->acquire ||
        !io->micros || !io->relax || io->mmio_bytes < 0x20) { return USB_RANGE; }
    for (size_t off=0;off<sizeof(*h);off+=4096) {
        size_t n=sizeof(*h)-off; if(n>4096)n=4096;
        usbZero((uint8_t*)h+off,n); io->relax(io->context);
    }
    h->io = *io;
    uint32_t cap = rd(h, 0), hcs = rd(h, 4), hcc = rd(h, 16);
    h->op = cap & 255; h->ports = hcs >> 24; h->slots = hcs & 255;
    h->context_bytes = hcc & 4 ? 64 : 32;
    h->doorbell = rd(h, 0x14) & ~3u; h->runtime = rd(h, 0x18) & ~31u;
    /* Doorbell and runtime blocks may sit anywhere that does not overlap the operational or port registers
       (VL805: DBOFF 0x100, RTSOFF 0x200, between the operational block at 0x20 and the ports at op+0x400). */
    #define USB_OVERLAP(a, an, b, bn) ((a) < (b) + (bn) && (b) < (a) + (an))
    unsigned port_base = h->op + 0x400, port_bytes = 16 * h->ports, db_bytes = 4 * (USB_PORTS + 1), rt_bytes = 0x40;
    if (h->op < 0x20 || (h->op & 3) || (cap >> 16) < 0x100 || !h->ports || h->ports > USB_PORTS || !h->slots ||
        h->doorbell < h->op || h->runtime < h->op || h->doorbell > 0x10000 || h->runtime > 0x10000 ||
        port_base + port_bytes > io->mmio_bytes || h->doorbell + db_bytes > io->mmio_bytes ||
        h->runtime + rt_bytes > io->mmio_bytes ||
        USB_OVERLAP(h->doorbell, db_bytes, h->op, 0x40) || USB_OVERLAP(h->runtime, rt_bytes, h->op, 0x40) ||
        USB_OVERLAP(h->doorbell, db_bytes, port_base, port_bytes) || USB_OVERLAP(h->runtime, rt_bytes, port_base, port_bytes) ||
        USB_OVERLAP(h->doorbell, db_bytes, h->runtime, rt_bytes) ||
        !(rd(h, h->op + 8) & 1)) { return USB_UNSUPPORTED; }
    #undef USB_OVERLAP
    if (usbHostStop(h)) { return USB_TIMEOUT; }
    if (waitBits(h, h->op + 4, 1u << 11, 0, 1000000)) { return USB_TIMEOUT; }
    h->resets++;wr(h, h->op, 2);
    if (waitBits(h, h->op, 2, 0, 1000000) ||
        waitBits(h, h->op + 4, 1u << 11, 0, 1000000)) { return USB_TIMEOUT; }
    // Reject unsupported ownership/capabilities instead of claiming arbitrary firmware controllers.
    uint64_t address = dma(h, h, sizeof(*h));
    if (!address || (address & 65535) || (!(hcc & 1) &&
        (address > UINT32_MAX || sizeof(*h) - 1 > UINT32_MAX - address))) { return USB_RANGE; }
    unsigned scratch = ((rd(h, 8) >> 27) & 31) | ((rd(h, 8) >> 21) & 31) << 5;
    if (scratch > USB_SCRATCHPADS) { return USB_UNSUPPORTED; }
    for (unsigned i = 0; i < scratch; i++) {
        usbPutLe64(h->scratch_array + 8 * i, dma(h, h->scratch[i], 4096));
    }
    if (scratch) { usbPutLe64(h->dcbaa, dma(h, h->scratch_array, sizeof(h->scratch_array))); }
    ringInit(h, &h->command); h->event_cycle = 1;
    usbPutLe64(h->erst, dma(h, h->events, sizeof(h->events)));
    usbPutLe32(h->erst + 8, USB_RING_TRBS);
    publish(h, h, sizeof(*h));
    wr64(h, h->op + 0x30, dma(h, h->dcbaa, sizeof(h->dcbaa)));
    wr64(h, h->op + 0x18, dma(h, h->command.trb, sizeof(h->command.trb)) | 1);
    wr(h, h->runtime + 0x20, 0); // interrupts disabled; worker consumes events
    wr(h, h->runtime + 0x28, 1);
    wr64(h, h->runtime + 0x30, dma(h, h->erst, sizeof(h->erst)));
    wr64(h, h->runtime + 0x38, dma(h, h->events, sizeof(h->events)));
    wr(h, h->op + 0x38, h->slots < USB_PORTS ? h->slots : USB_PORTS);
    wr(h, h->op, 1);
    if (waitBits(h, h->op + 4, 1, 0, 100000)) { return fatal(h, USB_TIMEOUT); }
    h->running = 1; h->dirty = (1u << h->ports) - 1;
    if (hcc & 8) {
        for (unsigned i = 0; i < h->ports; i++) { wr(h, h->op + 0x400 + 16 * i, 1u << 9); }
    }
    return USB_OK;
}
static int hubStatus(struct UsbHost*,struct UsbDevice*,unsigned,uint32_t*);
static int connected(struct UsbHost* h, struct UsbDevice* d)
{
    uint32_t p = rd(h, h->op + 0x400 + 16 * (d->port - 1));
    if (!(p & 1) || ((d->configured || d->hub_ports || d->hid_count) && (p & (1u << 17)))) {
        h->dirty |= 1u << (d->port - 1); d->configured = d->connected = 0;
        return 0;
    }
    if(d->parent) {
        uint32_t status;
        if(hubStatus(h,&h->device[d->parent-1],d->hub_port,&status) || !(status&1) || (status&(1u<<16))) {
            d->configured=d->connected=0;return 0;
        }
    }
    return 1;
}
static void endpointContext(uint8_t*, unsigned, unsigned, unsigned, uint64_t);
static unsigned dci(unsigned endpoint) { return (endpoint & 15) * 2 + !!(endpoint & 0x80); }
static int resetEndpoint(struct UsbHost* h, struct UsbDevice* d, unsigned ep, struct UsbRing* ring)
{
    int r = command(h, 14, d->slot, ep, 0, 0);
    if (r) { return r; }
    // Skip every TRB of the failed TD, including the status stage of a control transfer.
    uint64_t next = dma(h, ring->trb[ring->next], 16) | ring->cycle;
    return command(h, 16, d->slot, ep, next, 0);
}
/* Not inlined: GCC 15 loses the bound of the copy below inside its callers and reports an overflow */
__attribute__((noinline))
int usbControl(struct UsbHost* h, struct UsbDevice* d, uint8_t type, uint8_t request,
               uint16_t value, uint16_t index, void* data, unsigned size, unsigned* actual)
{
#if PPC_USB_DWC2
    if (usbDwc2Owns(h)) { return usbDwc2Control(h, d, type, request, value, index, data, size, actual); }
#endif
    if (!actual) { return USB_RANGE; }
    *actual = 0;
    if (h->failed || !h->running || !d->connected) { return USB_ABSENT; }
    if (!connected(h, d)) { return USB_ABSENT; }
    if (size > 4096 || (size && !data)) { return USB_RANGE; }
    h->completion_code=0; h->command_type=0;
    int in = !!(type & 0x80);
    uint64_t setup = type | (uint64_t)request << 8 | (uint64_t)value << 16 |
                     (uint64_t)index << 32 | (uint64_t)size << 48;
    uint64_t pointers[3]; unsigned n = 0;
    struct UsbRing* ring = &d->ring[0];
    if (size) {
        if (!in) { usbCopy(h->data, data, size); } else { usbZero(h->data, size); }
        publish(h, h->data, size);
    }
    pointers[n++] = enqueue(h, ring, setup, 8, TYPE(2) | (1u << 6) | (size ? (in ? 3u : 2u) << 16 : 0));
    if (size) {
        pointers[n++] = enqueue(h, ring, dma(h, h->data, size), size, TYPE(3) | 4 | (in ? 1u << 16 : 0));
    }
    pointers[n++] = enqueue(h, ring, 0, 0, TYPE(4) | IOC | ((!size || !in) ? 1u << 16 : 0));
    wr(h, h->doorbell + d->slot * 4, 1); h->transfers++;
    uint32_t result = 0;
    int r = completion(h, 32, d->slot, 1, pointers, n, d->port, &result, 0);
    if (r == USB_STALL) {
        int reset = resetEndpoint(h, d, 1, ring);
        if(!reset) { h->completion_code=6; h->command_type=0; }
        return reset ? reset : r;
    }
    if (r) { return r; }
    unsigned residue = result & 0xffffff;
    if (residue > size) { return fatal(h, USB_PROTOCOL); }
    // A short data stage has a distinct event; still wait for status completion.
    if ((result >> 24) == 13) {
        uint32_t status;
        r = completion(h, 32, d->slot, 1, &pointers[n - 1], 1, d->port, &status, 0);
        if (r) { return r; }
    }
    *actual = size - residue;
    if (in && size) { acquire(h, h->data, size); usbCopy(data, h->data, *actual); }
    return USB_OK;
}
int usbBulk(struct UsbHost* h, struct UsbDevice* d, int in, void* data, unsigned size, unsigned* actual)
{
#if PPC_USB_DWC2
    if (usbDwc2Owns(h)) { return usbDwc2Bulk(h, d, in, data, size, actual); }
#endif
    if (!actual) { return USB_RANGE; }
    *actual = 0;
    if (h->failed || !h->running || !d->configured) { return USB_ABSENT; }
    if (!connected(h, d)) { return USB_ABSENT; }
    if (!size || size > USB_IO_BYTES || !data) { return USB_RANGE; }
    if (in) { usbZero(h->data, size); } else { usbCopy(h->data, data, size); }
    publish(h, h->data, size);
    unsigned ep = dci(in ? d->ep_in : d->ep_out);
    uint64_t p = enqueue(h, &d->ring[in ? 1 : 2], dma(h, h->data, size), size, TYPE(1) | IOC | 4);
    wr(h, h->doorbell + d->slot * 4, ep); h->transfers++;
    uint32_t result;
    int r = completion(h, 32, d->slot, ep, &p, 1, d->port, &result, 0);
    if (r == USB_STALL) { d->halted |= 1u << ep; }
    if (r) { return r; }
    if ((result & 0xffffff) > size) { return fatal(h, USB_PROTOCOL); }
    *actual = size - (result & 0xffffff);
    if (in) { acquire(h, h->data, size); usbCopy(data, h->data, *actual); }
    return USB_OK;
}
int usbClearHalt(struct UsbHost* h, struct UsbDevice* d, unsigned endpoint)
{
#if PPC_USB_DWC2
    if (usbDwc2Owns(h)) { return usbDwc2ClearHalt(h, d, endpoint); }
#endif
    unsigned n;
    int r = usbControl(h, d, 2, 1, 0, (uint16_t)endpoint, 0, 0, &n);
    if (r) { return r; }
    unsigned ep = dci(endpoint);
    if (!(d->halted & (1u << ep))) {
        // ClearFeature also resets the USB data toggle. A running xHC endpoint
        // cannot accept Reset Endpoint. Stop it, then drop/add its context to
        // reset the host sequence state as well (BOT reset recovery).
        r = command(h, 15, d->slot, ep, 0, 0);
        if (r) { return fatal(h, r); }
        struct UsbRing* ring = &d->ring[endpoint & 0x80 ? 1 : 2];
        ringInit(h, ring);
        usbZero(d->input, sizeof(d->input));
        usbPutLe32(d->input, 1u << ep); usbPutLe32(d->input + 4, 1 | 1u << ep);
        acquire(h,d->output,h->context_bytes);
        usbCopy(d->input+h->context_bytes,d->output,h->context_bytes);
        usbPutLe32(d->input+h->context_bytes+12,0);
        int in = !!(endpoint & 0x80);
        endpointContext(d->input + (ep + 1) * h->context_bytes, in ? 6 : 2,
                        in ? d->packet_in : d->packet_out, in ? d->burst_in : d->burst_out,
                        dma(h, ring->trb, sizeof(ring->trb)));
        publish(h, d->input, sizeof(d->input));
        r = command(h, 12, d->slot, 0, dma(h, d->input, sizeof(d->input)), 0);
        return r ? fatal(h, r) : USB_OK;
    }
    r = resetEndpoint(h, d, ep, &d->ring[endpoint & 0x80 ? 1 : 2]);
    if (!r) { d->halted &= ~(1u << ep); }
    return r;
}
static void endpointContext(uint8_t* p, unsigned type, unsigned packet, unsigned burst, uint64_t ring)
{
    usbPutLe32(p + 4, 3u << 1 | type << 3 | burst << 8 | packet << 16);
    usbPutLe64(p + 8, ring | 1);
    usbPutLe32(p + 16, type == 4 ? 8 : packet);
}
static int descriptor(struct UsbHost* h, struct UsbDevice* d, unsigned type, void* p, unsigned bytes,
                      unsigned* actual)
{
    return usbControl(h, d, 0x80, 6, (uint16_t)(type << 8), 0, p, bytes, actual);
}
static void hidQueue(struct UsbHost* h, struct UsbDevice* d, unsigned k)
{
    usbZero(d->report[k], sizeof(d->report[k])); publish(h, d->report[k], sizeof(d->report[k]));
    d->hid[k].pending = enqueue(h, &d->ring[1 + k], dma(h, d->report[k], d->hid[k].packet),
                                d->hid[k].packet, TYPE(1) | IOC | 4);
    wr(h, h->doorbell + d->slot * 4, dci(d->hid[k].endpoint)); h->transfers++;
}
/* Boot keyboards and mice: interface class 3, subclass 1, protocol 1 or 2, alternate 0, with an
 * interrupt IN endpoint. Up to two per device (a wireless receiver carries both).
 * USB_UNSUPPORTED: no such interface, the caller goes on to mass storage.
 * Limit: boot protocol only, no LEDs, no hub inside a keyboard; report descriptors when needed. */
static int hidConfigure(struct UsbHost* h, struct UsbDevice* d, const uint8_t* desc, unsigned length)
{
    unsigned ctx = h->context_bytes, count = 0, open = 0, highest = 0, n;
    uint8_t interface[2] = {0, 0}, interval[2] = {0, 0}; uint32_t add = 1;
    for (unsigned i = 9; i < length;) {
        unsigned len = desc[i], type = i + 1 < length ? desc[i + 1] : 0;
        if (len < 2 || len > length - i) { return USB_PROTOCOL; }
        if (type == 4 && len >= 9) {
            open = count < 2 && !desc[i + 3] && desc[i + 5] == 3 && desc[i + 6] == 1 &&
                   (desc[i + 7] == 1 || desc[i + 7] == 2);
            if (open) { d->hid[count].protocol = desc[i + 7]; interface[count] = desc[i + 2]; }
        } else if (open && type == 5 && len >= 7 && (desc[i + 3] & 3) == 3 && (desc[i + 2] & 0x80)) {
            unsigned packet = usbLe16(desc + i + 4) & 0x7ff;
            if (!packet || packet > sizeof(d->report[0]) || !(desc[i + 2] & 15)) { return USB_UNSUPPORTED; }
            d->hid[count].endpoint = desc[i + 2]; d->hid[count].packet = packet; interval[count] = desc[i + 6];
            count++; open = 0;
        }
        i += len;
    }
    if (!count) { return USB_UNSUPPORTED; }
    usbZero(d->input, sizeof(d->input));
    for (unsigned k = 0; k < count; k++) {
        unsigned e = dci(d->hid[k].endpoint), b = interval[k] ? interval[k] : 1, period = 3;
        uint8_t* p = d->input + (e + 1) * ctx;
        add |= 1u << e; if (e > highest) { highest = e; }
        endpointContext(p, 7, d->hid[k].packet, 0, dma(h, d->ring[1 + k].trb, sizeof(d->ring[1 + k].trb)));
        /* Interval is 2^n * 125 us. High speed gives n+1; low and full speed give milliseconds. */
        if (d->speed == 3) { period = b > 16 ? 15 : b - 1; }
        else { while (period < 10 && (1u << (period - 2)) <= b) { period++; } }
        usbPutLe32(p, period << 16);
        usbPutLe32(p + 16, d->hid[k].packet | d->hid[k].packet << 16); /* average TRB length, max ESIT payload */
    }
    usbPutLe32(d->input + 4, add);
    acquire(h, d->output, sizeof(d->output));
    usbCopy(d->input + ctx, d->output, ctx);
    usbPutLe32(d->input + ctx + 12, 0);
    usbPutLe32(d->input + ctx, d->route | d->speed << 20 | highest << 27);
    usbPutLe32(d->input + ctx + 4, d->port << 16);
    publish(h, d->input, sizeof(d->input));
    step(h, USB_ENUM_HID, count);
    int r = command(h, 12, d->slot, 0, dma(h, d->input, sizeof(d->input)), 0);
    if (r) { return r; }
    step(h, USB_ENUM_SET_CONFIG, 0);
    r = usbControl(h, d, 0, 9, d->configuration, 0, 0, 0, &n);
    if (r) { return r; }
    for (unsigned k = 0; k < count; k++) {
        step(h, USB_ENUM_HID, 0x100 | interface[k]);
        r = usbControl(h, d, 0x21, 0x0b, 0, interface[k], 0, 0, &n); /* SET_PROTOCOL: boot */
        if (r) { return r; }
        /* SET_IDLE 0: a report only when something changes. Mice may refuse it. */
        r = usbControl(h, d, 0x21, 0x0a, 0, interface[k], 0, 0, &n);
        if (r && r != USB_STALL) { return r; }
    }
    d->device_class = 3; d->hid_count = count;
    for (unsigned k = 0; k < count; k++) { hidQueue(h, d, k); }
    return USB_OK;
}
static int enumerate(struct UsbHost* h, struct UsbDevice* d)
{
    uint8_t desc[4096]; unsigned n, slot, ctx = h->context_bytes;
    if (!d->parent) {
    unsigned preg = h->op + 0x400 + 16 * (d->port - 1);
    uint32_t p = rd(h, preg);
    // USB connect debounce: a stable attach for 100 ms before port reset.
    // No OS/guest calls here; the platform's relax hook remains the worker yield point.
    step(h,USB_ENUM_DEBOUNCE,0);
    uint64_t debounce=h->io.micros(h->io.context),last=debounce; unsigned still=0;
    for (;;) {
        p=rd(h,preg);
        if(!(p&1) || (p&(1u<<17))) { h->dirty|=1u<<(d->port-1); return USB_ABSENT; }
        if(h->io.micros(h->io.context)-debounce>=100000) break;
        if(clockStuck(h,&last,&still)) { h->timeouts++; return USB_TIMEOUT; }
        h->io.relax(h->io.context);
    }
    step(h,USB_ENUM_ROOT_RESET,0);
    // Preserve PP only. PED and change bits are write-one semantics, not an RMW value.
    wr(h, preg, (p & (1u << 9)) | PORT_CHANGES | (1u << 4));
    if (waitBits(h, preg, 1u << 4, 0, 200000)) { return USB_TIMEOUT; }
    p = rd(h, preg);
    if (!(p & 1)) { return USB_ABSENT; }
    d->speed = (p >> 10) & 15;
    if (!(p & 2) || d->speed < 1 || d->speed > 4) { return USB_UNSUPPORTED; }
    step(h,USB_ENUM_ROOT_RECOVERY,0);
    int recovery=delay(h,10000); if(recovery) return recovery;
    }
    step(h,USB_ENUM_ENABLE_SLOT,0);
    int r = command(h, 9, 0, 0, 0, &slot);
    if (r) { return r; }
    if (!slot || slot > USB_PORTS) { return fatal(h, USB_PROTOCOL); }
    d->slot = slot; d->connected = 1;
    for (unsigned i = 0; i < 3; i++) { ringInit(h, &d->ring[i]); }
    usbZero(d->input, sizeof(d->input)); usbZero(d->output, sizeof(d->output));
    usbPutLe64(h->dcbaa + slot * 8, dma(h, d->output, sizeof(d->output)));
    publish(h, d->output, sizeof(d->output)); publish(h, h->dcbaa, sizeof(h->dcbaa));
    usbPutLe32(d->input + 4, 3);
    usbPutLe32(d->input + ctx, d->route | d->speed << 20 | 1u << 27);
    usbPutLe32(d->input + ctx + 4, d->port << 16);
    /* Low and full speed behind a hub: the transaction translator is the nearest high speed hub upstream. */
    if(d->parent && (d->speed==1 || d->speed==2)) usbPutLe32(d->input+ctx+8,d->tt);
    unsigned packet = d->speed == 4 ? 512 : d->speed == 3 ? 64 : 8;
    endpointContext(d->input + 2 * ctx, 4, packet, 0, dma(h, d->ring[0].trb, sizeof(d->ring[0].trb)));
    publish(h, d->input, sizeof(d->input));
    step(h,USB_ENUM_ADDRESS,0);
    r = command(h, 11, slot, 0, dma(h, d->input, sizeof(d->input)), 0);
    if (r) { return r; }
    step(h,USB_ENUM_DEVICE8,0);
    r = descriptor(h, d, 1, desc, 8, &n);
    if (r || n != 8 || desc[1] != 1 || desc[0] != 18) { return r ? r : USB_PROTOCOL; }
    unsigned ep0 = d->speed == 4 ? (desc[7] == 9 ? 512 : 0) : desc[7];
    if (ep0 != 8 && ep0 != 16 && ep0 != 32 && ep0 != 64 && ep0 != 512) { return USB_PROTOCOL; }
    if ((d->speed == 3 && ep0 != 64) || (d->speed != 4 && ep0 == 512)) { return USB_PROTOCOL; }
    if (packet != ep0) {
        usbPutLe32(d->input + 4, 2);
        endpointContext(d->input + 2 * ctx, 4, ep0, 0, dma(h, d->ring[0].trb, sizeof(d->ring[0].trb)));
        publish(h, d->input, sizeof(d->input));
        step(h,USB_ENUM_EP0_CONTEXT,0);
        r = command(h, 13, slot, 0, dma(h, d->input, sizeof(d->input)), 0);
        if (r) { return r; }
    }
    step(h,USB_ENUM_DEVICE18,0);
    r = descriptor(h, d, 1, desc, 18, &n);
    if (r || n != 18) { return r ? r : USB_PROTOCOL; }
    d->device_class = desc[4]; d->hub_protocol=desc[6];
    d->vendor = usbLe16(desc + 8); d->product = usbLe16(desc + 10);
    step(h,USB_ENUM_CONFIG9,0);
    r = descriptor(h, d, 2, desc, 9, &n);
    if (r || n != 9 || desc[0] != 9 || desc[1] != 2) { return r ? r : USB_PROTOCOL; }
    unsigned length = usbLe16(desc + 2);
    if (length < 9 || length > sizeof(desc) || !desc[5]) { return USB_UNSUPPORTED; }
    step(h,USB_ENUM_CONFIG_FULL,0);
    r = descriptor(h, d, 2, desc, length, &n);
    if (r || n != length) { return r ? r : USB_PROTOCOL; }
    d->configuration = desc[5];
    if(d->device_class==9) {
        step(h,USB_ENUM_HUB_VALIDATE,0);
        /* High and full speed hubs, at a root port or behind another hub; the route string has five tiers.
         * Limit: SuperSpeed hubs are declined on purpose. A hub that is never configured leaves its
         * downstream ports unpowered, so a USB 3 device behind it falls back to the USB 2.0 half of the same
         * hub, which is served. That is what the USB 3 specification describes; not verified on hardware.
         * Add the SuperSpeed hub class (Set Hub Depth, its port status format) when 5 Gbit/s behind a hub matters. */
        if((d->speed!=1 && d->speed!=3) || d->hub_protocol>2 || d->route>>16) return USB_UNSUPPORTED;
        /* EP0-only hub: validate the alt-zero status-change descriptor but
         * do not configure its interrupt endpoint or submit interrupt TDs.
         * GET_PORT_STATUS supplies all change information needed here. */
        unsigned status_endpoint=0; int hub_interface=0;
        for(unsigned off=9;off<length;) {
            unsigned len=desc[off],type=off+1<length?desc[off+1]:0;
            if(len<2 || len>length-off) return USB_PROTOCOL;
            if(type==4) {
                if(len<9) return USB_PROTOCOL;
                if(hub_interface) break;
                hub_interface=desc[off+3]==0 && desc[off+5]==9 && desc[off+4]==1;
                if(hub_interface) d->interface=desc[off+2];
            } else if(type==5 && hub_interface) {
                if(len<7 || !(desc[off+2]&0x80) || !(desc[off+2]&15) || (desc[off+2]&0x70) ||
                   (desc[off+3]&3)!=3 || !usbLe16(desc+off+4) || usbLe16(desc+off+4)>1024 ||
                   !desc[off+6] || desc[off+6]>16 || status_endpoint) return USB_PROTOCOL;
                status_endpoint=desc[off+2];
            }
            off+=len;
        }
        if(!status_endpoint) return USB_UNSUPPORTED;
        step(h,USB_ENUM_SET_CONFIG,0);
        r=usbControl(h,d,0,9,(uint16_t)d->configuration,0,0,0,&n);if(r)return r;
        step(h,USB_ENUM_HUB_DESCRIPTOR,0);
        r=usbControl(h,d,0xa0,6,0x2900,0,desc,9,&n);
        if(r || n!=9 || desc[1]!=0x29 || desc[0]<9 || !desc[2] || desc[2]>15)
            return r?r:USB_UNSUPPORTED;
        unsigned ports=desc[2],think=(usbLe16(desc+3)>>5)&3,power_ms=desc[5]*2;
        d->hub_power_ms=power_ms; d->hub_think=think;
        acquire(h,d->output,ctx);usbZero(d->input,sizeof(d->input));
        usbCopy(d->input+ctx,d->output,ctx);usbPutLe32(d->input+ctx+12,0);usbPutLe32(d->input+4,1);
        usbPutLe32(d->input+ctx,usbLe32(d->input+ctx)|(1u<<26));
        usbPutLe32(d->input+ctx+4,usbLe32(d->input+ctx+4)|ports<<24);
        usbPutLe32(d->input+ctx+8,think<<16);publish(h,d->input,sizeof(d->input));
        /* xHCI 1.x initializes Hub/TTT/MTT/ports on Configure Endpoint, not
         * Evaluate Context. Interface alt zero uses the single TT mode. */
        step(h,USB_ENUM_HUB_CONTEXT,0);
        r=command(h,12,slot,0,dma(h,d->input,sizeof(d->input)),0);if(r)return r;
        for(unsigned i=1;i<=ports;i++) {
            step(h,USB_ENUM_PORT_POWER,i);
            r=usbControl(h,d,0x23,3,8,(uint16_t)i,0,0,&n);if(r)return r;
        }
        step(h,USB_ENUM_POWER_GOOD,power_ms);
        r=delay(h,power_ms*1000);if(r)return r;
        d->hub_ports=ports;return USB_OK;
    }
    r = hidConfigure(h, d, desc, length);
    if (r != USB_UNSUPPORTED) { return r; }
    int selected = 0, found = 0; unsigned last_ep = 0, companions = 0;
    for (unsigned i = 9; i < length;) {
        unsigned len = desc[i], type = i + 1 < length ? desc[i + 1] : 0;
        if (len < 2 || len > length - i) { return USB_PROTOCOL; }
        if (type == 4) {
            if (len < 9) { return USB_PROTOCOL; }
            if (selected) { break; }
            if (!found) { step(h, USB_ENUM_CONFIG_FULL, 0x01000000u | desc[i + 3] << 24 >> 24 << 16 | desc[i + 5] << 8 | desc[i + 6] << 4 | (desc[i + 7] & 15)); }
            selected = !desc[i + 3] && desc[i + 5] == 8 && desc[i + 6] == 6 && desc[i + 7] == 0x50;
            if (selected) { d->device_class = 8; d->interface = desc[i + 2]; found = 1; }
            last_ep = 0;
        } else if (selected && type == 5 && len >= 7 && (desc[i + 3] & 3) != 2) {
            /* Bulk-Only uses the two bulk endpoints; some sticks also list an interrupt endpoint
               (a CBI leftover, e.g. JetFlash 1307:0165 has 0x83 interrupt IN). Ignore it. */
            last_ep = 0;
        } else if (selected && type == 5) {
            if (len < 7 || (desc[i + 3] & 3) != 2 || !(desc[i + 2] & 15) || (desc[i + 2] & 0x70)) {
                step(h, USB_ENUM_CONFIG_FULL, 0x02000000u | desc[i + 2] << 8 | desc[i + 3]);
                return USB_UNSUPPORTED;
            }
            unsigned ep = desc[i + 2], packet_size = usbLe16(desc + i + 4);
            if (!packet_size || packet_size > (d->speed == 4 ? 1024u : d->speed == 3 ? 512u : 64u)) {
                return USB_PROTOCOL;
            }
            if (ep & 0x80) {
                if (d->ep_in) { step(h, USB_ENUM_CONFIG_FULL, 0x03000000u | ep); return USB_UNSUPPORTED; }
                d->ep_in = ep; d->packet_in = packet_size;
            } else {
                if (d->ep_out) { step(h, USB_ENUM_CONFIG_FULL, 0x04000000u | ep); return USB_UNSUPPORTED; }
                d->ep_out = ep; d->packet_out = packet_size;
            }
            last_ep = ep;
        } else if (selected && type == 48) {
            if (len < 6 || !last_ep || desc[i + 2] > 15 || desc[i + 3]) { return USB_UNSUPPORTED; }
            if (last_ep & 0x80) { d->burst_in = desc[i + 2]; companions |= 1; }
            else { d->burst_out = desc[i + 2]; companions |= 2; }
            last_ep = 0;
        }
        i += len;
    }
    if (!found || !d->ep_in || !d->ep_out || (d->speed == 4 && companions != 3)) {
        if (found) { step(h, USB_ENUM_CONFIG_FULL, 0x05000000u | d->ep_in << 8 | d->ep_out); }
        return USB_UNSUPPORTED;
    }
    unsigned in = dci(d->ep_in), out = dci(d->ep_out), highest = in > out ? in : out;
    usbZero(d->input, sizeof(d->input));
    usbPutLe32(d->input + 4, 1 | 1u << in | 1u << out);
    acquire(h, d->output, sizeof(d->output));
    usbCopy(d->input + ctx, d->output, ctx);
    usbPutLe32(d->input+ctx+12,0);
    usbPutLe32(d->input + ctx, d->route | d->speed << 20 | highest << 27);
    usbPutLe32(d->input + ctx + 4, d->port << 16);
    endpointContext(d->input + (in + 1) * ctx, 6, d->packet_in, d->burst_in,
                    dma(h, d->ring[1].trb, sizeof(d->ring[1].trb)));
    endpointContext(d->input + (out + 1) * ctx, 2, d->packet_out, d->burst_out,
                    dma(h, d->ring[2].trb, sizeof(d->ring[2].trb)));
    publish(h, d->input, sizeof(d->input));
    step(h,USB_ENUM_BULK_CONTEXT,0);
    r = command(h, 12, slot, 0, dma(h, d->input, sizeof(d->input)), 0);
    if (r) { return r; }
    step(h,USB_ENUM_SET_CONFIG,0);
    r = usbControl(h, d, 0, 9, d->configuration, 0, 0, 0, &n);
    if (r) { return r; }
    step(h,USB_ENUM_MAX_LUN,0);
    r = usbControl(h, d, 0xa1, 0xfe, 0, (uint16_t)d->interface, desc, 1, &n);
    if (r == USB_STALL) { d->max_lun = 0; }
    else if (r || n != 1 || desc[0] > 15) { return r ? r : USB_PROTOCOL; }
    else { d->max_lun = desc[0]; }
    d->configured = 1;
    return USB_OK;
}
static int retire(struct UsbHost* h,struct UsbDevice* d)
{
    if(d->slot) {
        int r=command(h,10,d->slot,0,0,0);if(r)return fatal(h,r);
        usbPutLe64(h->dcbaa+d->slot*8,0);publish(h,h->dcbaa,sizeof(h->dcbaa));
    }
    unsigned generation=d->generation+1;
    usbZero(d,sizeof(*d));d->generation=generation;return 0;
}
static int hubStatus(struct UsbHost* h,struct UsbDevice* hub,unsigned port,uint32_t* status)
{
    uint8_t b[4];unsigned n;
    int r=usbControl(h,hub,0xa3,0,0,(uint16_t)port,b,4,&n);
    if(r || n!=4)return r?r:USB_PROTOCOL;
    *status=usbLe32(b);return 0;
}
static int hubReset(struct UsbHost* h,struct UsbDevice* hub,unsigned port,unsigned* speed)
{
    unsigned n;uint32_t status;
    step(h,USB_ENUM_CHILD_DEBOUNCE,port);
    int r=delay(h,100000);if(r)return r;
    step(h,USB_ENUM_PORT_STATUS,port);
    r=hubStatus(h,hub,port,&status);if(r)return r;
    if(!(status&1) || (status&(1u<<16)))return USB_ABSENT;
    step(h,USB_ENUM_CHILD_RESET,port);
    r=usbControl(h,hub,0x23,3,4,(uint16_t)port,0,0,&n);if(r)return r;
    uint64_t start=h->io.micros(h->io.context);
    for(;;) {
        step(h,USB_ENUM_CHILD_RESET_WAIT,port);
        r=hubStatus(h,hub,port,&status);if(r)return r;
        if(!(status&1))return USB_ABSENT;
        if(!(status&16) && (status&2)) {
            *speed=status&(1u<<10)?3:status&(1u<<9)?2:1;
            step(h,USB_ENUM_PORT_CHANGE,port);
            r=usbControl(h,hub,0x23,1,20,(uint16_t)port,0,0,&n);if(r)return r;
            step(h,USB_ENUM_CHILD_RECOVERY,port);
            r=delay(h,10000);if(r)return r;
            return USB_OK;
        }
        if(h->io.micros(h->io.context)-start>=200000) {
            h->completion_code=0;h->timeouts++;return USB_TIMEOUT;
        }
        /* Bound status request rate as well as elapsed time. delay also
         * detects a stalled clock without depending on CPU speed. */
        step(h,USB_ENUM_CHILD_RESET_WAIT,port);
        r=delay(h,1000);if(r)return r;
    }
}
static void observe(struct UsbHost* h,unsigned record,unsigned present,unsigned changed)
{
    struct UsbPortState* p=&h->port_state[record];
    if(p->present==present && !(present && changed))return;
    p->present=present;p->attachment++;p->attempts=0;p->retry_at=0;
    p->state=present?USB_ENUM_PENDING:USB_ENUM_OFF;
    h->changes++;
}
static int retryDue(struct UsbHost* h,struct UsbPortState* p)
{
    return p->present && (p->state==USB_ENUM_PENDING ||
        (p->state==USB_ENUM_BACKOFF && h->io.micros(h->io.context)>=p->retry_at));
}
static void failed(struct UsbHost* h,unsigned record,int result)
{
    struct UsbPortState* p=&h->port_state[record];
    /* Freeze diagnostics BEFORE Disable Slot or stall recovery can overwrite
     * the failing operation's completion record. */
    p->step=h->enum_step;p->detail=h->enum_detail;p->cc=h->completion_code;p->command=h->command_type;
    p->reason=(unsigned)result;p->failures++;
    /* A declined hub (SuperSpeed, too deep) stays declined: no further resets until it is plugged in again. */
    int declined=result==USB_UNSUPPORTED && h->enum_step==USB_ENUM_HUB_VALIDATE;
    p->state=h->failed || declined || p->attempts>=USB_ENUM_TRIES?USB_ENUM_FAILED:USB_ENUM_BACKOFF;
    p->retry_at=h->io.micros(h->io.context)+1000000;
    h->errors++;h->last_error=(unsigned)result;
}
static int discard(struct UsbHost* h,struct UsbDevice* d)
{
    /* Keep identity/topology for diagnostics while its DMA objects are retired. */
    unsigned port=d->port,parent=d->parent,hp=d->hub_port,speed=d->speed,cls=d->device_class;
    unsigned power=d->hub_power_ms,think=d->hub_think;
    uint16_t vendor=d->vendor,product=d->product;uint32_t status=d->hub_status;
    int r=retire(h,d);if(r)return r;
    d->port=port;d->parent=parent;d->hub_port=hp;d->speed=speed;d->device_class=cls;
    d->vendor=vendor;d->product=product;d->hub_status=status;d->hub_power_ms=power;d->hub_think=think;
    return 0;
}
/* Every descendant: a hub's own children go before it. The tree is at most five hubs deep. */
static int retireChildren(struct UsbHost* h,unsigned parent,int disconnected)
{
    for(unsigned i=h->ports;i<USB_PORTS;i++) if(i!=parent && h->device[i].parent==parent+1) {
        int r=retireChildren(h,i,disconnected);if(r)return r;
        r=disconnected?retire(h,&h->device[i]):discard(h,&h->device[i]);if(r)return r;
        if(disconnected)observe(h,i,0,0);
        else if(h->port_state[i].present) {h->port_state[i].state=USB_ENUM_PENDING;h->port_state[i].attempts=0;}
    }
    return 0;
}
/* The record of the device on a hub port, or USB_PORTS. Records come from the pool after the root ports.
 * The port of the first hub keeps the record it always had (root ports + port - 1), so storage unit
 * numbers behind the Pi 4 internal hub stay where they were.
 * Limit: when the pool is empty the device is not enumerated until another one leaves; raise
 * USB_PORTS (and with it the storage unit table) when more devices at once are wanted. */
static unsigned childRecord(struct UsbHost* h,unsigned parent,unsigned port,int take)
{
    for(unsigned i=h->ports;i<USB_PORTS;i++)
        if(h->device[i].parent==parent+1 && h->device[i].hub_port==port)return i;
    if(!take)return USB_PORTS;
    for(unsigned n=0,i=h->ports+port-1;n<=USB_PORTS-h->ports;n++,i=h->ports+n-1) {
        if(i<USB_PORTS && !h->device[i].slot && !h->device[i].parent && !h->port_state[i].present)return i;
    }
    return USB_PORTS;
}
static int pollHub(struct UsbHost* h,unsigned parent)
{
    struct UsbDevice* hub=&h->device[parent];
    unsigned tier=0;for(uint32_t x=hub->route;x;x>>=4)tier++;
    for(unsigned port=1;port<=hub->hub_ports;port++) {
        uint32_t status=0;unsigned n;
        step(h,USB_ENUM_PORT_STATUS,port);
        int r=hubStatus(h,hub,port,&status);if(r)return r;
        int changed=!!(status&(1u<<16));
        for(unsigned bit=16;bit<=20;bit++) if(status&(1u<<bit)) {
            step(h,USB_ENUM_PORT_CHANGE,port);
            r=usbControl(h,hub,0x23,1,(uint16_t)bit,(uint16_t)port,0,0,&n);if(r)return r;
        }
        unsigned record=childRecord(h,parent,port,0);
        if(record==USB_PORTS) {
            if(!(status&1))continue;
            record=childRecord(h,parent,port,1);
            if(record==USB_PORTS)continue;
        }
        struct UsbDevice* d=&h->device[record];struct UsbPortState* ps=&h->port_state[record];
        observe(h,record,status&1,changed);
        if(!(status&1) || ((changed || !d->connected) && d->slot)) {
            int lost=d->slot && !d->connected && !changed && (status&1);
            r=retireChildren(h,record,1);if(r)return r;
            r=retire(h,d);if(r)return r;
            if(lost) { ps->state=USB_ENUM_BACKOFF;ps->retry_at=h->io.micros(h->io.context)+1000000; }
            if(!(status&1))continue; /* the record is free again */
        }
        d->parent=parent+1;d->hub_port=port;d->port=hub->port;d->hub_status=status;
        d->route=hub->route | (port>15?15:port)<<(4*tier);
        d->tt=hub->speed==3?hub->slot | port<<8:hub->tt;
        if(!retryDue(h,ps))continue;
        ps->attempts++;d->generation++;
        r=hubReset(h,hub,port,&d->speed);
        if(!r)r=enumerate(h,d);
        if(r) {
            if(r==USB_ABSENT && !h->failed)observe(h,record,0,0);
            else failed(h,record,r);
            if(h->failed)return r;
            int cleanup=discard(h,d);if(cleanup) {ps->state=USB_ENUM_FAILED;return cleanup;}
        } else ps->state=USB_ENUM_READY;
    }return 0;
}
static void drain(struct UsbHost* h)
{
    uint8_t e[16]; unsigned budget = USB_RING_TRBS;
    while (budget-- && event(h, e)) {
        unsigned type = (usbLe32(e + 12) >> 10) & 63;
        if (type != 34 && !(type == 32 && hidEvent(h, e))) { h->stale_events++; }
    }
}
int usbHidNext(struct UsbHost* h, unsigned* record, unsigned* protocol, uint8_t* report, unsigned* bytes)
{
#if PPC_USB_DWC2
    if (usbDwc2Owns(h)) { return usbDwc2HidNext(h, record, protocol, report, bytes); }
#endif
    if (!h->running || h->failed) { return USB_IO; }
    if (h->busy) { return USB_BUSY; }
    drain(h);
    for (unsigned i = 0; i < USB_PORTS; i++) {
        struct UsbDevice* d = &h->device[i];
        for (unsigned k = 0; k < d->hid_count; k++) {
            if (!d->hid[k].done) { continue; }
            d->hid[k].done = 0;
            if (d->hid[k].code != 1 && d->hid[k].code != 13) {
                /* Halted endpoint or a device that went away: usbHostPoll retires it and
                 * enumerates again after the backoff. */
                d->connected = 0; h->errors++;
                if (!d->parent) { h->dirty |= 1u << (d->port - 1); }
                continue;
            }
            acquire(h, d->report[k], sizeof(d->report[k]));
            usbCopy(report, d->report[k], d->hid[k].bytes);
            *record = i; *protocol = d->hid[k].protocol; *bytes = d->hid[k].bytes;
            hidQueue(h, d, k);
            return USB_OK;
        }
    }
    return USB_BUSY;
}
int usbHostPoll(struct UsbHost* h)
{
#if PPC_USB_DWC2
    if (usbDwc2Owns(h)) { return usbDwc2Poll(h); }
#endif
    if (!h->running || h->failed) { return USB_IO; }
    if (h->busy) { return USB_BUSY; }
    drain(h);
    for (unsigned i = 0; i < h->ports; i++) {
        struct UsbDevice* d=&h->device[i];struct UsbPortState* ps=&h->port_state[i];
#if PI5_USB
        /* The RP1 worker polls. Reconcile the connection even if the change
           event was lost or coalesced. Read only until a transition exists. */
        if (!(h->dirty & (1u << i))) {
            uint32_t status = rd(h,h->op+0x400+16*i);
            if ((status & 1) != ps->present || (status & (1u << 17)))
                h->dirty |= 1u << i;
        }
#endif
        if(!(h->dirty&(1u<<i)) && !retryDue(h,ps))continue;
        h->dirty&=~(1u<<i);
        uint32_t p=rd(h,h->op+0x400+16*i);
        wr(h,h->op+0x400+16*i,(p&(1u<<9)) | (p&PORT_CHANGES));
        int changed=!!(p&(1u<<17));
        observe(h,i,p&1,changed);
        if(!(p&1) || changed || (d->slot && !d->connected)) {
            int lost=d->slot && !d->connected && !changed && (p&1);
            int r=retireChildren(h,i,!(p&1) || changed);if(r)return r;
            r=retire(h,d);if(r)return r;
            if(lost) {ps->state=USB_ENUM_BACKOFF;ps->retry_at=h->io.micros(h->io.context)+1000000;}
        }
        d->port=i+1;
        if(!retryDue(h,ps))continue;
        ps->attempts++;d->generation++;
        int r=enumerate(h,d);
        if(r) {
            if(r==USB_ABSENT && !h->failed) {observe(h,i,0,0);h->dirty|=1u<<i;}
            else failed(h,i,r);
            if(h->failed)return r;
            int cleanup=discard(h,d);if(cleanup) {ps->state=USB_ENUM_FAILED;return cleanup;}
        } else {
            ps->state=USB_ENUM_READY;
#if PI5_USB
            /* The previous failed attachment must not poison a healthy one. */
            ps->reason=0;
#endif
        }
    }
    /* Hubs tier by tier, so that a hub is seen by its parent before it is asked about its own ports. */
    for(unsigned tier=0;tier<=5;tier++) for(unsigned i=0;i<USB_PORTS;i++) {
        struct UsbDevice* hub=&h->device[i];unsigned depth=0;
        if(!hub->hub_ports || h->port_state[i].state!=USB_ENUM_READY)continue;
        for(uint32_t x=hub->route;x;x>>=4)depth++;
        if(depth!=tier)continue;
        int r=pollHub(h,i);
        if(r) {
            if(h->failed)return r;
            /* Hub status/control failure: back off the parent too, so a failed
             * GET_PORT_STATUS cannot flood one line per 10ms poll. */
            failed(h,i,r);
            int cleanup=retireChildren(h,i,0);if(!cleanup)cleanup=discard(h,&h->device[i]);
            if(cleanup) {h->port_state[i].state=USB_ENUM_FAILED;return cleanup;}
        }
    }
    return USB_OK;
}
#endif
