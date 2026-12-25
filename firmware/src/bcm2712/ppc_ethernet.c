/*
 * RP1 GEM, queue zero. PPC owns APWF. Optional PMW1 shares only TX.
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef GEM_TEST
#include "config.h"
#endif
#if PPC_BOARD && PI5_ETH
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifndef GEM_TEST
#include "bcm2712_rp1.h"
#include "devicetree.h"
#define GEM_BASE (BCM2712_RP1_BAR1_VA + 0x100000)
#define fence() __asm__ volatile("dsb sy" ::: "memory")
#endif
extern void *PPCMMUHostAddress(uint32_t ea, int write);

enum {
    NCR = 0, NCFGR = 4, NSR = 8, USRIO = 12, DMACFG = 16, TSR = 20,
    RBQP = 24, TBQP = 28, RSR = 32, ISR = 36, IDR = 44, MAN = 52,
    SA1 = 0x88, MID = 0xfc, DCFG6 = 0x294, TXHIGH = 0x4c8, RXHIGH = 0x4d4,
    MPE = 16, RUN = MPE | 12, KICK = 1 << 9,
    CONFIG = (2 << 21) | (5 << 18) | (1 << 17), /* 128-bit, MDC /96, strip CRC */
    NRX = 256, NTX = 32, STRIDE = 2048, MAX_FRAME = 1514,
    RX_READY = 1, RX_WRAP = 2, RX_COMPLETE = 3 << 14,
    TX_LAST = 1 << 15, TX_WRAP = 1 << 30, TX_FREE = 1u << 31
};

/* Upper MiB of the existing uncached window. Never DMA to a guest address. */
struct desc { uint32_t addr, ctl, high, reserved; };
struct pool {
    struct desc rx[NRX], tx[NTX], parked[2];
    uint8_t input[NRX][STRIDE] __attribute__((aligned(128)));
    uint8_t output[NTX][STRIDE];
};
#include "ppc_usb_layout.h"
_Static_assert(sizeof(struct pool) <= PI5_USB1_PA - 0x3e100000u && sizeof(struct desc) == 16, "GEM DMA layout");
#define POOL_PA 0x3e100000u
#define DMA(member) (BCM2712_RP1_AXI_HOST_DRAM_BASE + POOL_PA + offsetof(struct pool, member))
#define pool_va ((struct pool *)BCM2712_PA_TO_UNCACHED_KVA(POOL_PA))
#define get(reg) rd32le(GEM_BASE + (reg))
#define put(reg, val) wr32le(GEM_BASE + (reg), (val))
#define load(field) rd32le((uintptr_t)&(field))
#define store(field, val) wr32le((uintptr_t)&(field), (val))

static uint8_t mac[6];
static uint32_t rx, tx, buffer, length, result, mode;
static uint64_t next_poll;
/* The HDMI core samples these independently, never touching the controller. */
static uint32_t speed, sent, received, ipv4, stage;
static uint32_t hw_tx, hw_rx, hw_crc, hw_drop, hw_tsr, hw_rsr;
#define publish(field, val) __atomic_store_n(&(field), (val), __ATOMIC_RELAXED)
#define sample(field) __atomic_load_n(&(field), __ATOMIC_RELAXED)

/* For the monitor port: bit 0 cable link, bit 1 the guest has an address (as on the Pi 4) */
uint32_t pi5_eth_link(void) { return (sample(speed) ? 1 : 0) | (sample(ipv4) ? 2 : 0); }

static bool station(const of_property_t *p)
{
    if (!p || p->op_length != 6) return false;
    const uint8_t *a = p->op_value;
    if ((a[0] & 1) || !(a[0] | a[1] | a[2] | a[3] | a[4] | a[5])) return false;
    for (unsigned i = 0; i < 6; i++) mac[i] = a[i];
    return true;
}

static bool address(void)
{
    of_node_t *aliases = dt_find_node("/aliases");
    of_property_t *path = aliases ? dt_find_property(aliases, "ethernet0") : NULL;
    of_node_t *n = path && path->op_length ? dt_find_node(path->op_value) : NULL;
    if (n && (station(dt_find_property(n, "local-mac-address")) ||
              station(dt_find_property(n, "mac-address")))) return true;
    /* Firmware may leave the DT slot blank. Try the bootloader's station address. */
    uint32_t lo = get(SA1), hi = get(SA1 + 4);
    uint8_t a[] = {lo, lo >> 8, lo >> 16, lo >> 24, hi, hi >> 8};
    of_property_t p = {.op_value = a, .op_length = 6};
    return station(&p);
}

static bool wait_bit(unsigned reg, unsigned mask, unsigned want)
{
    uint64_t start = bcm2712_cntpct();
    do {
        if ((get(reg) & mask) == want) return true;
    } while (bcm2712_cntpct() - start < bcm2712_cntfrq() / 500);
    return false;
}

/* Clause 22 PHY address: 1 in both Pi 5 DTBs, 0 in the Compute Module 5 DTBs. Chosen by the ID probe at start. */
static unsigned phy_address = 1;
static int mdio(unsigned reg, int data)
{
    if (!wait_bit(NSR, 4, 4)) return -1;
    put(MAN, (data < 0 ? 0x60000000u : 0x50000000u | (unsigned)data) |
             (phy_address << 23) | (reg << 18) | (2 << 16));
    if (!wait_bit(NSR, 4, 4)) return -1;
    return get(MAN) & 0xffff;
}

static unsigned negotiate(void)
{
    int status = mdio(1, -1); /* clear latched link loss */
    if (status < 0 || (status = mdio(1, -1)) < 0 || status == 0xffff ||
        (status & 0x24) != 0x24) return 0;
    int a = mdio(9, -1), b = mdio(10, -1);
    if (a < 0 || b < 0 || a == 0xffff || b == 0xffff) return 0;
    if ((a << 2) & b & 0xc00) return 1024 | (((a << 2) & b & 0x800) ? 2 : 0);
    a = mdio(4, -1);
    b = mdio(5, -1);
    if (a < 0 || b < 0 || a == 0xffff || b == 0xffff) return 0;
    unsigned common = a & b;
    /* Internal bit 16 distinguishes 10-half from a disconnected cable. */
    return common & 256 ? 3 : common & 128 ? 1 : common & 64 ? 2 : common & 32 ? 65536 : 0;
}

static void poll_link(void)
{
    uint64_t now = bcm2712_cntpct();
    if (now < next_poll) return;
    next_poll = now + bcm2712_cntfrq() / 4;
    /* Read-to-clear packet counters. Only the PPC owner reads these registers. */
    publish(hw_tx, sample(hw_tx) + get(0x108));
    publish(hw_rx, sample(hw_rx) + get(0x158));
    publish(hw_crc, sample(hw_crc) + get(0x190));
    publish(hw_drop, sample(hw_drop) + get(0x1a0) + get(0x1a4));
    publish(hw_tsr, get(TSR) & 0x1ff);
    publish(hw_rsr, get(RSR) & 0xf);
    unsigned m = negotiate();
    if (mode == m) return;
    if (!m) publish(ipv4, 0);
    mode = m;
    put(NCFGR, CONFIG | (m & 1027));
    publish(speed, !m ? 0 : (m & 1024) ? 1000 : (m & 1) ? 100 : 10);
}

static void descriptor(struct desc *d, uint64_t address, uint32_t control)
{
    store(d->high, address >> 32);
    store(d->reserved, 0);
    store(d->ctl, control);
    store(d->addr, (uint32_t)address);
}

int pi5_eth_init(void)
{
    publish(stage, 1);
    unsigned id = get(MID), caps = get(DCFG6);
    kprintf("[ETH] RP1 GEM MID=%08x DCFG6=%08x\n", id, caps);
    if (id == ~0u || ((id >> 16) & 0xfff) < 2 || !(caps & (1u << 23))) return 0;
    publish(stage, 2);
    if (!address()) return 0;
    publish(stage, 3);
    put(IDR, ~0u);
    put(NCR, get(NCR) | (1u << 10));
    if (!wait_bit(TSR, 8, 0)) return 0;
    put(NCR, 32);
    put(RSR, ~0u);
    put(TSR, ~0u);
    (void)get(ISR);
    put(USRIO, 1);
    put(NCFGR, CONFIG);
    put(NCR, MPE);
    publish(stage, 4);
    int phy = mdio(2, -1);
    if (phy == 0 || phy == 0xffff) {            /* the bus answers, nobody at this address: the other board family */
        phy_address ^= 1;
        phy = mdio(2, -1);
    }
    if (phy <= 0 || phy == 0xffff) return 0;
    int bmcr = mdio(0, -1);
    if (bmcr < 0 || bmcr == 0xffff) return 0;
    if ((bmcr & 0x1c00) != 0x1000 && mdio(0, 0x1200) < 0) return 0;

    struct pool *p = pool_va;
    for (unsigned i = 0; i < NRX; ++i)
        descriptor(&p->rx[i], DMA(input) + i * STRIDE + (i == NRX-1 ? RX_WRAP : 0), 0);
    for (unsigned i = 0; i < NTX; ++i)
        descriptor(&p->tx[i], DMA(output) + i * STRIDE, TX_FREE | (i == NTX-1 ? TX_WRAP : 0));
    descriptor(&p->parked[0], DMA(input) | RX_READY | RX_WRAP, 0);
    descriptor(&p->parked[1], DMA(output), TX_FREE | TX_WRAP);
    fence();
    put(DMACFG, (1u << 30) | ((STRIDE / 64) << 16) | 0x710);
    put(RXHIGH, DMA(rx) >> 32);
    put(TXHIGH, DMA(tx) >> 32);
    put(RBQP, (uint32_t)DMA(rx));
    put(TBQP, (uint32_t)DMA(tx));
    for (unsigned q = 1; q < 8; q++) {
        if (!(caps & (1u << q))) continue;
        put(0x440 + 4 * (q-1), (uint32_t)DMA(parked[1]));
        put(0x480 + 4 * (q-1), (uint32_t)DMA(parked[0]));
    }
    for (unsigned i = 0; i < 8; i++) put(SA1 + 4*i, 0);
    put(SA1, mac[0] | mac[1] << 8 | mac[2] << 16 | (uint32_t)mac[3] << 24);
    put(SA1 + 4, mac[4] | mac[5] << 8);
    rx = tx = mode = 0;
    next_poll = 0;
    publish(speed, 0);
    poll_link();
    put(NCR, RUN);
    publish(stage, 5);
    return 1;
}

/* A frame covers at most two guest pages. Resolve both before changing either. */
static bool transfer(uint8_t *frame, unsigned n, bool to_guest)
{
    if (!n || buffer > 0xffffffffu - (n - 1)) return false;
    unsigned split = 4096 - (buffer & 4095);
    if (split > n) split = n;
    uint8_t *a = PPCMMUHostAddress(buffer, to_guest);
    uint8_t *b = split == n ? a : PPCMMUHostAddress(buffer + split, to_guest);
    if (!a || !b) return false;
    for (unsigned i = 0; i < n; ++i) {
        uint8_t *g = i < split ? a + i : b + (i - split);
        if (to_guest) *g = frame[i];
        else frame[i] = *g;
    }
    return true;
}

/* Only the guest's own source IPv4 address, never the payload. */
static void source_ip(const uint8_t *f, unsigned n)
{
    if (n < 34 || f[12] != 8) return;
    for (unsigned i = 0; i < 6; i++) if (f[6+i] != mac[i]) return;
    if (f[13] == 0 && (f[14] >> 4) == 4) f += 26;
    else if (f[13] == 6 && f[16] == 8 && !f[17] && f[18] == 6 && f[19] == 4) f += 28;
    else return;
    if (f[0] && f[0] < 224)
        publish(ipv4, (uint32_t)f[0] << 24 | f[1] << 16 | f[2] << 8 | f[3]);
}

#if PI5_WATCH_HOST
#include "ppc_watch.h"
#endif

static unsigned send_frame(void)
{
    struct pool *p = pool_va;
    if (!mode || length < 14 || length > MAX_FRAME || !(load(p->tx[tx].ctl) & TX_FREE)) return 2;
    fence();
    uint8_t *f = p->output[tx];
    if (!transfer(f, length, false)) return 1;
    source_ip(f, length);
#if PI5_WATCH_HOST && !PI5_CONSOLE_MAC
    watchLearn(f, length);
#endif
    unsigned n = length;
    while (n < 60) f[n++] = 0;
    fence();
    store(p->tx[tx].ctl, n | TX_LAST | (tx == NTX-1 ? TX_WRAP : 0));
    fence();
    put(NCR, RUN | KICK);
    tx = (tx + 1) % NTX;
    publish(sent, sample(sent) + 1);
    return 0;
}

static unsigned receive_frame(void)
{
    struct pool *p = pool_va;
    length = 0;
    for (unsigned i = 0; i < NRX; ++i) {
        struct desc *d = &p->rx[rx];
        unsigned addr = load(d->addr);
        if (!(addr & RX_READY)) break;
        fence();
        unsigned ctl = load(d->ctl), n = ctl & 0x1fff;
        if ((ctl & RX_COMPLETE) == RX_COMPLETE && n >= 14 && n <= MAX_FRAME) {
            if (!transfer(p->input[rx], n, true)) return 1;
            length = n;
            publish(received, sample(received) + 1);
        }
        fence();
        store(d->addr, addr & ~RX_READY);
        rx = (rx + 1) % NRX;
        if (length) break;
    }
    return 0;
}

uint32_t pi5_eth_port(uint32_t offset, int size, int write, uint32_t value)
{
    if (size != 4) return 0;
    switch (offset & 0xfc) {
        case 0x00: return 0x41505746;
        case 0x04:
            if (sample(stage) != 6) return 0;
#if PI5_WATCH_HOST
            publish(watch_polls,sample(watch_polls)+1);
#endif
            poll_link();
            return 1 | (mode ? 2 : 0) | ((load(pool_va->rx[rx].addr) & RX_READY) ? 16 : 0);
        case 0x08: return (uint32_t)mac[0] << 24 | mac[1] << 16 | mac[2] << 8 | mac[3];
        case 0x0c: return (uint32_t)mac[4] << 24 | mac[5] << 16;
        case 0x10: if (write) buffer = value; return buffer;
        case 0x14: if (write) length = value; return length;
        case 0x18:
            if (!write) return result;
            result = 2;
            if (value == 1 && sample(stage) >= 5) {
                publish(stage, 6);
                poll_link();
                result = 0;
            } else if (sample(stage) == 6) {
                if (value == 2) {
#if PI5_WATCH_HOST
                    if (__atomic_test_and_set(&watch_busy,__ATOMIC_ACQUIRE)) return result;
#endif
                    result = send_frame();
#if PI5_WATCH_HOST
                    __atomic_clear(&watch_busy,__ATOMIC_RELEASE);
#endif
                }
                if (value == 3) result = receive_frame();
            }
            return result;
        case 0x1c: return 1; /* VBlank polling, no radio or PORTS interrupts */
        default: return 0;
    }
}

static char *number(char *p, const char *label, unsigned n)
{
    while (*label) *p++ = *label++;
    char digits[10];
    unsigned count = 0;
    do { digits[count++] = '0' + n % 10; n /= 10; } while (n);
    while (count) *p++ = digits[--count];
    return p;
}

void pi5_eth_status(char line[96], char detail[96])
{
    unsigned ip = sample(ipv4);
    char *p = number(line, "ETH stage ", sample(stage));
    p = number(p, "  Mbps ", sample(speed));
    p = number(p, "  TX ", sample(sent));
    p = number(p, " RX ", sample(received));
    for (int i = 3; i >= 0; --i) p = number(p, i == 3 ? "  IP " : ".", (ip >> (i*8)) & 255);
    *p = 0;
    p = number(detail, "GEM TX ", sample(hw_tx));
    p = number(p, " RX ", sample(hw_rx));
    p = number(p, " CRC ", sample(hw_crc));
    p = number(p, " DROP ", sample(hw_drop));
    p = number(p, " TSR ", sample(hw_tsr));
    p = number(p, " RSR ", sample(hw_rsr));
    *p = 0;
}
#endif
