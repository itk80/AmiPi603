/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Ethernet of the Raspberry Pi 4 (GENET v5 with a BCM54213PE on MDIO address 1) on the ARM side of the emulator:
    one receive and one transmit ring of the controller (the default ones, number 16), polled, one frame at a time.
    Written from the register layout of the controller; no interrupts, no checksum offload, no flow control.
*/

#include <stdint.h>
#include "support.h"
#include "mmu.h"
#include "address_space.h"
#include "ppc_diagnostics.h"

#define GENET_PHYS      0xfd580000UL
#define MAP_PHYS        0xfd400000UL            /* the 2MB block the controller is in... */
/*
    ...is mapped here: behind the 24MB of peripherals at 0xf2000000 and inside the range the address trees of the PPC
    keep for the emulator (PPC_MMU.cpp, PIN_START..PIN_END). The guest sends from its own core, in a device handler
    which runs on the real mode tree; an address outside that range faults there for good. platform_init() gives the
    other peripherals their addresses from the top (address_space.c), GenetMap() reserves this one.
*/
#define MAP_VIRT        0xf3800000UL
#define GENET           (MAP_VIRT + (GENET_PHYS - MAP_PHYS))

enum {
    SYS_PORT_CTRL = 0x04, SYS_RBUF_FLUSH_CTRL = 0x08, EXT_RGMII_OOB_CTRL = 0x8c, RBUF_CTRL = 0x300, RBUF_TBUF_SIZE_CTRL = 0x3b4,
    UMAC_CMD = 0x808, UMAC_MAC0 = 0x80c, UMAC_MAC1 = 0x810, UMAC_MAX_FRAME_LEN = 0x814, UMAC_TX_FLUSH = 0xb34,
    UMAC_MIB_CTRL = 0xd80, UMAC_MDIO_CMD = 0xe14,
    RX_DESC = 0x2000, RX_RING = 0x3000, RX_DMA = 0x3040, TX_DESC = 0x4000, TX_RING = 0x5000, TX_DMA = 0x5040,
    /* ring registers; the transmit ring has producer and consumer index the other way round */
    RDMA_WRITE_PTR = 0x00, RDMA_PROD_INDEX = 0x08, RDMA_CONS_INDEX = 0x0c, DMA_RING_BUF_SIZE = 0x10, DMA_START_ADDR = 0x14,
    DMA_END_ADDR = 0x1c, DMA_MBUF_DONE_THRESH = 0x24, RDMA_XON_XOFF_THRESH = 0x28, RDMA_READ_PTR = 0x2c,
    TDMA_READ_PTR = 0x00, TDMA_CONS_INDEX = 0x08, TDMA_PROD_INDEX = 0x0c, TDMA_FLOW_PERIOD = 0x28, TDMA_WRITE_PTR = 0x2c,
    DMA_RING_CFG = 0x00, DMA_CTRL = 0x04, DMA_SCB_BURST_SIZE = 0x0c,
};
enum { DESCS = 256, BUF = 2048, RING = 16, CMD_TX_EN = 1, CMD_RX_EN = 2, CMD_SW_RESET = 1 << 13, CMD_LCL_LOOP_EN = 1 << 15 };

void get_board_mac(uint8_t *mac);

static uint8_t rx_buffers[DESCS * BUF] __attribute__((aligned(4096)));
static uint8_t tx_buffer[BUF] __attribute__((aligned(4096)));
static uint32_t rx_index, tx_index;
static uint8_t started;
uint8_t genet_mac[6];

static inline uint32_t rd(uint32_t reg) { return rd32le(GENET + reg); }
static inline void wr(uint32_t reg, uint32_t value) { wr32le(GENET + reg, value); }

static uint64_t now_us(void)
{
    uint64_t count, freq;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(count));
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    return count / (freq / 1000000);
}

static void delay(uint64_t us)
{
    const uint64_t end = now_us() + us;
    while (now_us() < end) asm volatile("yield");
}

/* Address of the PHY on the MDIO bus: 1 on the Pi 4 Model B, 0 on the Compute Module 4. Found by GenetStart(). */
static uint8_t phy = 1, phy_found;

static int mdio(int reg, int write, uint32_t value)
{
    const uint64_t end = now_us() + 100000;

    wr(UMAC_MDIO_CMD, (write ? 1 << 26 : 1 << 27) | (phy << 21) | (reg << 16) | (value & 0xffff));
    wr(UMAC_MDIO_CMD, rd(UMAC_MDIO_CMD) | (1 << 29));
    while (rd(UMAC_MDIO_CMD) & (1 << 29))
        if (now_us() > end)
            return -1;
    return rd(UMAC_MDIO_CMD) & 0xffff;
}

/* 1 if the cable is in and the speed is agreed; the MAC is set to that speed */
int GenetLink(void)
{
    static int shown = -1;
    int up, speed = 0;

    if (!started || !phy_found)     /* an empty address reads as all ones, which would look like a link */
        return 0;
    mdio(1, 0, 0);
    up = (mdio(1, 0, 0) & 0x24) == 0x24;                /* link up, negotiation complete */
    if (up) {
        const int mode = (mdio(0x19, 0, 0) >> 8) & 7;   /* what both ends can do: 1000, 100 or 10 Mbit/s */
        speed = mode >= 6 ? 2 : mode == 5 || mode == 3 ? 1 : 0;
        wr(EXT_RGMII_OOB_CTRL, (rd(EXT_RGMII_OOB_CTRL) & ~((1u << 5) | (1u << 16))) | (1 << 4) | (1 << 6));
        /* pause frames are not offered to the other end (register 4), so none is obeyed or sent */
        wr(UMAC_CMD, (rd(UMAC_CMD) & ~(3u << 2)) | (speed << 2) | (1u << 8) | (1u << 28));
    }
    if (up != shown) {
        shown = up;
        kprintf("[ETH] link %s%s\n", up ? "up, " : "down", !up ? "" : speed == 2 ? "1000 Mbit/s" : speed == 1 ? "100 Mbit/s" : "10 Mbit/s");
    }
    return up;
}

/*
    What the controller start needs from a quiet machine, done at boot before the other cores run: the registers in
    the address space (the mapping splits a block the other cores use) and the address of the board (a question to
    the firmware of the Pi, whose mailbox the other cores share). The guest starts the controller later, from the
    core that also copies its screen; doing both only then stopped the boot on hardware whenever "rc" was not set.
*/
void GenetMap(void)
{
    static uint8_t mapped;

    if (mapped)
        return;
    if (addressSpaceAllocFixed(MAP_VIRT, 0x200000, "GENET") == AS_INVALID)
        kprintf("[ETH] %08x is in use by another peripheral, the network will not work\n", (uint32_t)MAP_VIRT);
    mmu_map(MAP_PHYS, MAP_VIRT, 0x200000, MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    get_board_mac(genet_mac);
    mapped = 1;
}

/* Bring the controller up. 0 if it is there; the link may come later */
int GenetStart(void)
{
    if (started)
        return 0;

    GenetMap();
#if PPC_RC_LATE
    kprintf("[ETH] diagnostic: registers mapped\n");
#endif
    if ((rd(0) >> 24 & 15) != 6) {
        kprintf("[ETH] no GENET v5 controller (revision register %08x)\n", rd(0));
        return -1;
    }

    wr(SYS_RBUF_FLUSH_CTRL, 2); delay(10);
    wr(SYS_RBUF_FLUSH_CTRL, 0); delay(10);
    wr(UMAC_CMD, 0);
    wr(UMAC_CMD, CMD_SW_RESET | CMD_LCL_LOOP_EN); delay(10);
    wr(UMAC_CMD, 0);
    wr(UMAC_MIB_CTRL, 7);
    wr(UMAC_MIB_CTRL, 0);
    wr(UMAC_MAX_FRAME_LEN, 1536);
    wr(RBUF_CTRL, rd(RBUF_CTRL) | 2);                   /* two bytes in front of each frame: the IP header is aligned */
    wr(RBUF_TBUF_SIZE_CTRL, 1);
    wr(SYS_PORT_CTRL, 3);                               /* external gigabit PHY */

    wr(UMAC_MAC0, (genet_mac[0] << 24) | (genet_mac[1] << 16) | (genet_mac[2] << 8) | genet_mac[3]);
    wr(UMAC_MAC1, (genet_mac[4] << 8) | genet_mac[5]);

    wr(TX_DMA + DMA_CTRL, 0);
    wr(RX_DMA + DMA_CTRL, 0);
    wr(UMAC_TX_FLUSH, 1); delay(10);
    wr(UMAC_TX_FLUSH, 0);

    wr(RX_DMA + DMA_SCB_BURST_SIZE, 8);
    wr(RX_RING + DMA_START_ADDR, 0);
    wr(RX_RING + RDMA_READ_PTR, 0);
    wr(RX_RING + RDMA_WRITE_PTR, 0);
    wr(RX_RING + DMA_END_ADDR, DESCS * 3 - 1);
    rx_index = rd(RX_RING + RDMA_PROD_INDEX) & 0xffff;
    wr(RX_RING + RDMA_CONS_INDEX, rx_index);
    wr(RX_RING + DMA_RING_BUF_SIZE, (DESCS << 16) | BUF);
    wr(RX_RING + RDMA_XON_XOFF_THRESH, (5 << 16) | (DESCS >> 4));
    wr(RX_DMA + DMA_RING_CFG, 1 << RING);
    for (int i = 0; i < DESCS; i++) {
        wr(RX_DESC + 12 * i + 4, mmu_virt2phys((uintptr_t)&rx_buffers[i * BUF]));
        wr(RX_DESC + 12 * i + 8, 0);
        wr(RX_DESC + 12 * i, (BUF << 16) | 0x8000);
    }

    wr(TX_DMA + DMA_SCB_BURST_SIZE, 8);
    wr(TX_RING + DMA_START_ADDR, 0);
    wr(TX_RING + TDMA_READ_PTR, 0);
    wr(TX_RING + TDMA_WRITE_PTR, 0);
    wr(TX_RING + DMA_END_ADDR, DESCS * 3 - 1);
    tx_index = rd(TX_RING + TDMA_CONS_INDEX) & 0xffff;
    wr(TX_RING + TDMA_PROD_INDEX, tx_index);
    wr(TX_RING + DMA_MBUF_DONE_THRESH, 1);
    wr(TX_RING + TDMA_FLOW_PERIOD, 0);
    wr(TX_RING + DMA_RING_BUF_SIZE, (DESCS << 16) | BUF);
    wr(TX_DMA + DMA_RING_CFG, 1 << RING);

    /*
        Nothing here waits for an interrupt, so nothing may be held back for one: a frame is reported when it is in
        (threshold 1, no timeout), and the energy saving of the buffers and of the MAC (EEE) is off. What the
        firmware left in these registers is said once.
    */
    kprintf("[ETH] found: rx threshold %08x, rx timeout %08x, EEE %08x, energy rbuf %08x tbuf %08x\n",
            rd(RX_RING + DMA_MBUF_DONE_THRESH), rd(RX_DMA + 0x6c), rd(0x864), rd(0x39c), rd(0x694));
    wr(RX_RING + DMA_MBUF_DONE_THRESH, 1);
    wr(RX_DMA + 0x6c, 0);
    wr(0x864, 0);
    wr(0x39c, 0);
    wr(0x694, 0);

    wr(RX_DMA + DMA_CTRL, (1 << (RING + 1)) | 1);
    wr(TX_DMA + DMA_CTRL, (1 << (RING + 1)) | 1);

    /*
        Timing of the RGMII lines, as the board is wired ("rgmii-rxid"): the PHY delays the receive clock, the
        controller the transmit clock. After a boot from the network the bootloader has left this set up; after a
        boot from the SD card nobody has, and frames go out but none comes in.
    */
    wr(EXT_RGMII_OOB_CTRL, (rd(EXT_RGMII_OOB_CTRL) & ~(1u << 16)) | (1 << 6));
    /* Which address answers with an identifier. Booted from the network the boot loader has set the PHY up and
       the wrong address went unnoticed; booted from the card a Compute Module 4 had no network at all. */
    phy_found = 0;
    for (int a = 1; a >= 0 && !phy_found; a--) {
        int id;
        phy = a;
        id = mdio(2, 0, 0);
        phy_found = id > 0 && id != 0xffff;
    }
    kprintf(phy_found ? "[ETH] PHY at address %d\n" : "[ETH] no PHY answers at address 1 or 0\n", phy);
    mdio(0x18, 1, 0x7007);                              /* auxiliary control, shadow 7 (misc) */
    mdio(0x18, 1, 0x8007 | (mdio(0x18, 0, 0) & 0x7ff8) | 0x0100);       /* receive clock skew on */
    mdio(0x1c, 1, 0x03 << 10);                          /* shadow 3: clock control */
    mdio(0x1c, 1, 0x8000 | (0x03 << 10) | (mdio(0x1c, 0, 0) & 0x03ff & ~0x0200));     /* no transmit delay in the PHY */

    mdio(4, 1, 0x01e1);                                 /* offer 10 and 100 Mbit/s, half and full duplex... */
    mdio(9, 1, 0x0200);                                 /* ...and 1000 full duplex */
    mdio(0, 1, 0x1200);                                 /* negotiate */
    wr(UMAC_CMD, rd(UMAC_CMD) | CMD_TX_EN | CMD_RX_EN);
    started = 1;
    kprintf("[ETH] controller up, address %02x:%02x:%02x:%02x:%02x:%02x\n", genet_mac[0], genet_mac[1], genet_mac[2],
            genet_mac[3], genet_mac[4], genet_mac[5]);
    return 0;
}

/* A frame to the wire. 0 if the controller took it */
int GenetSend(const uint8_t *data, uint32_t length)
{
    uint32_t slot;
    uint64_t end;

    static uint32_t sending; // Zero or owner core + 1. The guest and RC send from different cores.
    int result = 0;
    uint64_t core;
    asm volatile("mrs %0, MPIDR_EL1" : "=r"(core));
    const uint32_t owner = (core & 3) + 1;

    if (!started || length < 14 || length > 1514)
        return -1;
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sending, &expected, owner, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            break;
        }
#if PPC_BOARD
        // Only a terminally faulted owner may be replaced. It cannot resume or touch the TX buffer again.
        if ((ppcHostFaults() & (1u << (expected - 1))) &&
            __atomic_compare_exchange_n(&sending, &expected, owner, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            // The dead owner may have advanced tx_index before publishing the descriptor. Hardware is truth.
            tx_index = rd(TX_RING + TDMA_PROD_INDEX) & 0xffff;
            break;
        }
#endif
        asm volatile("yield");
    }
    // Never overwrite the shared buffer while a descriptor from a failed/timed-out sender is still in flight.
    end = now_us() + 100000;
    while ((rd(TX_RING + TDMA_CONS_INDEX) & 0xffff) != tx_index) {
        if (now_us() > end) {
            __atomic_store_n(&sending, 0, __ATOMIC_RELEASE);
            return -1;
        }
    }
    slot = tx_index % DESCS;
    end = now_us() + 100000;
    for (uint32_t i = 0; i < length; i++) tx_buffer[i] = data[i];
    for (; length < 60; length++) tx_buffer[length] = 0;
    arm_flush_cache((uintptr_t)tx_buffer, length);
    wr(TX_DESC + 12 * slot + 4, mmu_virt2phys((uintptr_t)tx_buffer));
    wr(TX_DESC + 12 * slot + 8, 0);
    wr(TX_DESC + 12 * slot, (length << 16) | (0x3f << 7) | 0x40 | 0x2000 | 0x4000);   /* whole frame, add the CRC */
    tx_index = (tx_index + 1) & 0xffff;
    wr(TX_RING + TDMA_PROD_INDEX, tx_index);
    while ((rd(TX_RING + TDMA_CONS_INDEX) & 0xffff) != tx_index)
        if (now_us() > end) {
            result = -1;
            break;
        }
    __atomic_store_n(&sending, 0, __ATOMIC_RELEASE);
    return result;
}

/* The oldest frame received, into data (1514 bytes). Its length, 0 if there is none */
uint32_t GenetReceive(uint8_t *data)
{
    while (started && (rd(RX_RING + RDMA_PROD_INDEX) & 0xffff) != rx_index)
    {
        const uint32_t slot = rx_index % DESCS;
        const uint32_t status = rd(RX_DESC + 12 * slot);
        uint32_t length = status >> 16;
        uint8_t *buf = &rx_buffers[slot * BUF];

        arm_dcache_invalidate((uintptr_t)buf, BUF);
        rx_index = (rx_index + 1) & 0xffff;
        wr(RX_RING + RDMA_CONS_INDEX, rx_index);
        if (length >= 2 + 14 && length <= 2 + 1518 && (status & 0x6000) == 0x6000 && !(status & 0x001f)) {
            length -= 2;
            if (length > 1514) length = 1514;           /* the CRC, if the controller left it in */
            for (uint32_t i = 0; i < length; i++) data[i] = buf[2 + i];
            return length;
        }
    }
    return 0;
}
