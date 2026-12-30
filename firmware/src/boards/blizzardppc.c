/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Model of the Blizzard PPC accelerator board (phase5), enough of it for its own firmware and AmigaOS 4:

    0x44000000-0x4bffffff   128MB of board memory: RAM of the Pi (at 0x04000000 on hardware), not handled here
    0x00f00000-0x00f3ffff   flash, firmware code (mapped read-only for the 68k)
    0x00f40000-0x00f5ffff   flash while the SCSI controller is held in reset; else a 53C710 with an empty bus
    0x00f60000-0x00f6ffff   registers, one per 8 bytes, repeated every 0x100 bytes, byte access only
    0xfff00000-0xfff7ffff   both CPUs: the last 512KB of board memory (the one before it with MapROM on)

    Original board model, checked against observed register and memory-map behavior on the test bench.

    The PPC core is driven the way the test bench of ppc_bridge.h drives it: this file writes the control words
    (run, reset, interrupt line, memory regions) into a page of its own which PPC_Bridge.cpp reads.
*/

#include "config.h"

#if PPC_BOARD

#include <stdint.h>
#include "ramblack.h"
#include "support.h"
#include "mmu.h"
#include "M68k.h"
#include "cache.h"
#include "ppc_bridge.h"
#include "ppc_diagnostics.h"
#include "devicetree.h"
#include "boards.h"
#include "bppc_z3.h"

/*
    Board RAM starts at 0x40000000. BPPC_RAM_SIZE selects the capacity.
    The tested OS4 setup requires this base; relocating RAM to 0x44000000 failed
    during boot. Alternate capacities require separate boot validation.
*/
#define RAM_BASE    0x40000000u
#define RAM_SIZE    BPPC_RAM_SIZE
#define CARD_SIZE   (RAM_SIZE - BPPC_Z3_RAM)    /* what the board itself has; the rest is a Zorro III memory board */
#define MAP_SIZE    0x00080000u
/* Test bench: the SCSI controller (and its interrupt bit) is served by the emulator on the bus */
#ifndef BPPC_SCSI_ON_BUS
#define BPPC_SCSI_ON_BUS PISTORM_BRIDGE
#endif
#ifndef NO_SCSI_VALUE
#define NO_SCSI_VALUE 0x00000000u       /* what the place of the SCSI controller reads as */
#endif
#define KERNEL(pa)  ((uint8_t *)(0xffffff9000000000ULL + (pa)))
/*
    Where the memory of the board is in the RAM of the Pi. On hardware: below 1GB, at the address the firmware of the
    Pi makes of an Amiga address when it drops its two upper bits. 68k drivers (brcm-emmc.device, mailbox.resource)
    hand the firmware buffers by their Amiga address; with the memory at its own address above 1GB the answers went
    elsewhere and the driver waited forever. The test bench and BCM2712 SDMA use the actual board
    address. On BCM2712 the low alias would also overwrite the boot firmware.
*/
#if PISTORM_BRIDGE || defined(BCM2712)
#define RAM_HOST    RAM_BASE
#else
#define RAM_HOST    0x00000000u     /* the emulator has moved itself to the top of the RAM by then */
/*
    Except for 0x00e00000-0x00ffffff of the Pi: the copies of the Kickstart (0xe00000, 0xf80000) and of the flash
    (0xf00000) live there by their Amiga addresses. That part of the board memory is elsewhere in the RAM of the Pi
    (free with this board: Emu68 hands none of its RAM to the Amiga). Same split in aarch64/start.c.
*/
#define HOLE_START  0x40e00000u
#define HOLE_END    0x41000000u
#define HOLE_HOST   BPPC_HOLE_HOST              /* right behind the memory of the board */
#endif
/* an address in the memory of the board; a pointer is good to the end of its part (the ends of the hole) */
#ifdef HOLE_START
#define BOARD_RAM(a) KERNEL((a) >= HOLE_START && (a) < HOLE_END ? (a) - HOLE_START + HOLE_HOST : (a) - RAM_BASE + RAM_HOST)
#else
#define BOARD_RAM(a) KERNEL((a) - RAM_BASE + RAM_HOST)
#endif

enum { REG_RESET, REG_IRQ, REG_WAITSTATE, REG_SHADOW, REG_LOCK, REG_INT, REG_IPL_EMU, REG_INT_LVL };

#define RESET_PPC       0x10
#define RESET_M68K      0x08
#define RESET_AMIGA     0x04
#define RESET_SCSI      0x01
#define IRQ_SCSI        0x01    /* REG_IRQ: 0 = the SCSI controller requests an interrupt */
#define IRQ_SCSI_EN     0x02    /* REG_IRQ: 0 = and it reaches the 68k as INT2 */
#define IRQ_PPC_1       0x08
#define IRQ_PPC_2       0x10
#define SHADOW_SELF     0x40
#define SHADOW_FLASH    0x04
#define INT_MASTER      0x01    /* 1: the 68k gets the interrupts of the Amiga, 0: the PPC */
#define INT_NO_IPL      0x02    /* 0: the interrupt level is emulated for the PPC */
#define IPL_DISABLE     0x40
#define IPL_M68K        0x38
#define IPL_PPC         0x07

extern struct M68KState *__m68k_state;
extern unsigned int (*ps_read_8)(unsigned int address);
extern unsigned int (*ps_read_16)(unsigned int address);
extern unsigned int (*ps_read_32)(unsigned int address);
extern void (*ps_write_8)(unsigned int address, unsigned int data);
extern void (*ps_write_16)(unsigned int address, unsigned int data);
extern void (*ps_write_32)(unsigned int address, unsigned int data);

uint32_t bppc_page[BR_REGIONS + 3 * 8];         /* control words for the PPC core, see ppc_bridge.h */
volatile uint8_t bppc_int2;                     /* INT2 of the board to the 68k is asserted */
volatile uint8_t bppc_m68k_halt;                /* the 68k is held in reset */
volatile uint8_t bppc_m68k_reset;               /* the 68k has to restart from its reset vector */
volatile uint8_t bppc_amiga_reset;              /* the whole Amiga has to be reset (done by the 68k core) */

static uint8_t io[8];
static uint8_t lock_step, maprom, maprom_applied, flash_unlocked, amiga_ipl;
/*
    Master enable of the Amiga interrupts (INTENA bit 14) as the PPC guest set it, and as the chipset has it. AmigaOS 4
    clears and sets the bit in every Disable()/Enable(); each write is a cycle on the bus of the Amiga (measured: 3.3 us
    of the 4.7 us of a Disable()). While the PPC handles the interrupts (the 68k does not run) the bit is kept here:
    the chipset stays enabled, the level is hidden from the PPC while the guest has it off. See BPPCBus().
*/
static volatile uint8_t inten = 1, inten_chip;
static uint8_t sd_reset_pending;                /* board_lock: latest REG_RESET release wins */
enum { PORT_IRQ_NET = 1, PORT_IRQ_SD = 2 };
static uint32_t port_irq_causes;               /* shared PORTS line, independent retained causes */
static uint32_t port_irqs(void) { return __atomic_load_n(&port_irq_causes, __ATOMIC_ACQUIRE); }
static uint8_t kickstart[MAP_SIZE];             /* the Kickstart as loaded, to undo MapROM (the boot image is freed) */
static volatile uint8_t board_lock;
#ifdef BCM2712
/* Only expose RTG when the Pi 5 actually has a usable display. */
static uint8_t port_off[2] = { 1, 1 };
#else
static uint8_t port_off[2];                     /* HDMI port, network port switched off */
#endif
volatile int rc_mouse_x, rc_mouse_y, rc_mouse_button;    /* remote control: counts still to move, left button down */
int bppc_trace;                                 /* print every register access (/emu68/blizzard-ppc-trace) */

#if PPC_V3D_PREPARE
void BPPCPrepareGraphics(void)
{
    extern unsigned rtg3dV3dPrepare(void);
    if (port_off[0]) return;
    uint64_t start, end;
    __asm__ volatile("isb; mrs %0, CNTPCT_EL0" : "=r"(start) :: "memory");
    const unsigned result = rtg3dV3dPrepare();
    __asm__ volatile("isb; mrs %0, CNTPCT_EL0" : "=r"(end) :: "memory");
    const uint32_t elapsed = (uint32_t)(end - start);
#ifdef BCM2712
    kprintf("[RTG] Pi 5 V3D prepare result=%d ticks=%d\n", result, elapsed);
#else
    kprintf("[RTG] V3D prepare result=%d ticks=%d\n", result, elapsed);
#endif
}
#endif

static uint32_t bus(uint32_t addr, int size, int write, uint32_t value);
uint32_t SDPort(uint32_t offset, int size, int write, uint32_t value);
void SDInit(int selftest);
void SDQuiesce(void);
void SDResume(void);
void SDWholeCard(int allow);
int SDIRQLevel(void);
int SDRequestReset(void);
int SDCanResume(void);
uint32_t RTGPort(uint32_t offset, int size, int write, uint32_t value);
int RTGFrame(void);
void RTGReset(void);
uint32_t WiFiPort(uint32_t offset, int size, int write, uint32_t value);
int WiFiService(void);

#if PPC_BRIDGE_ORDERED
static inline uint32_t get(int word) { return LE32(__atomic_load_n(&bppc_page[word], __ATOMIC_ACQUIRE)); }
/* Publish fields before BR_EVENT_SEQ even when the PPC polls before SEV. */
static inline void put(int word, uint32_t value) { __atomic_store_n(&bppc_page[word], LE32(value), __ATOMIC_RELEASE); }
#else
static inline uint32_t get(int word) { return LE32(bppc_page[word]); }
static inline void put(int word, uint32_t value) { bppc_page[word] = LE32(value); }
#endif

#if PPC_ENGINE_OWN
void ppc_own_kick(void);        /* the engine of src/ppc chains its blocks: an event has to reach its event word */
#else
/*
    INT.BOARD of the PPC, once it runs. Set after the event is published: translated code looks at INT64 at the end of
    each unit and in each turn of a loop, and the main loop then at the events. An event is not lost, the flag is
    cleared before the control words are read.
*/
volatile uint8_t *ppc_board_event;
static inline void ppc_own_kick(void)
{
    volatile uint8_t *flag = __atomic_load_n(&ppc_board_event, __ATOMIC_ACQUIRE);

    if (flag)
        __atomic_store_n(flag, 1, __ATOMIC_RELEASE);
}
#endif

static void event(void)
{
    put(BR_EVENT_SEQ, get(BR_EVENT_SEQ) + 1);
    ppc_own_kick();
    asm volatile("dsb ishst; sev" ::: "memory");
}

/* Memory the PPC reaches directly; everything else comes to BPPCBus() */
static void regions(void)
{
    static const uint32_t fixed[][3] = {
#if BPPC_EXTRA_RAM
        /* PPC only: the extra memory goes in front of the last megabyte of the board, which moves up behind it */
        { RAM_BASE, RAM_SIZE - 2 * MAP_SIZE, RAM_BASE },
        { RAM_BASE + RAM_SIZE - 2 * MAP_SIZE, BPPC_EXTRA_RAM, BPPC_EXTRA_VA },
        { RAM_BASE + RAM_SIZE - 2 * MAP_SIZE + BPPC_EXTRA_RAM, 2 * MAP_SIZE, RAM_BASE + RAM_SIZE - 2 * MAP_SIZE },
#else
        { RAM_BASE, RAM_SIZE, RAM_BASE },       /* third word: where it is in the address space of the 68k */
#endif
        { 0x00f00000, 0x00040000, 0x00f00000 },
        { 0x00f80000, 0x00080000, 0x00f80000 },
    };
    int n = 0;

    put(BR_MAP_SEQ, get(BR_MAP_SEQ) + 1);
    for (unsigned i=0; i < sizeof(fixed) / sizeof(fixed[0]); i++, n++)
        for (int k=0; k < 3; k++)
            put(BR_REGIONS + 3 * n + k, fixed[i][k]);
    put(BR_REGIONS + 3 * n, 0xfff00000);
    put(BR_REGIONS + 3 * n + 1, MAP_SIZE);
    put(BR_REGIONS + 3 * n + 2, RAM_BASE + CARD_SIZE - (maprom ? 2 : 1) * MAP_SIZE);
    put(BR_REGION_COUNT, n + 1);
    put(BR_MAP_SEQ, get(BR_MAP_SEQ) + 1);
    put(BR_EVENT_SEQ, get(BR_EVENT_SEQ) + 1);       /* the PPC looks at the map only after an event */
    ppc_own_kick();

    /* The 68k sees the same alias: the two CPUs pass their messages through it */
    mmu_map(RAM_HOST + CARD_SIZE - (maprom ? 2 : 1) * MAP_SIZE, 0xfff00000, MAP_SIZE, MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);
}

/* Interrupt lines of both CPUs from the registers and the level of the Amiga */
static void rethink(void)
{
    const int m68k_master = io[REG_INT] & INT_MASTER;
    const int emulated = !(io[REG_INT] & INT_NO_IPL);
    const int disabled = io[REG_IPL_EMU] & IPL_DISABLE;
    const int ppc_mask = ~io[REG_IPL_EMU] & IPL_PPC;
    int ext = 0, level;

    if (!m68k_master)
    {
        /* The PPC handles the interrupts of the Amiga: it reads the level, inverted, from the register */
        const int ipl = !inten ? 0 : port_irqs() && amiga_ipl < 2 ? 2 : amiga_ipl;
        io[REG_IPL_EMU] = (io[REG_IPL_EMU] & ~IPL_M68K) | ((ipl << 3) ^ IPL_M68K);
        ext = emulated && !disabled && ipl > ppc_mask;
        level = 0;
    }
    else
    {
        /* The 68k handles them and passes requests on by clearing level bits of REG_INT_LVL */
        if (emulated && !disabled)
            for (int i = ppc_mask; i < 7; i++)
                ext |= !(io[REG_INT_LVL] & (1 << i));
        level = amiga_ipl;
    }

    /* PPC to 68k: both request bits low is INT2, which the system finds in INTREQR (vectors.c) */
    bppc_int2 = !(io[REG_IRQ] & (IRQ_PPC_1 | IRQ_PPC_2));
#if !BPPC_SCSI_ON_BUS
    bppc_int2 |= !(io[REG_IRQ] & (IRQ_SCSI | IRQ_SCSI_EN));
#endif
    if (bppc_int2 && level < 2)
        level = 2;

    if (__m68k_state) {
        __m68k_state->INTF.IPL = level;
        if (level)
            asm volatile("sev");
    }

    if (get(BR_EXT_IRQ) != (uint32_t)ext) {
#if PPC_IRQ_TIMING
        __atomic_store_n(&ppc_ext_edge, ext ? ppcIrqClock() : 0, __ATOMIC_RELEASE);
#endif
        put(BR_EXT_IRQ, ext);
#if PPC_IRQ_LAT
        if (ext && !ppc_irq_lat.raised) {
            uint64_t t; asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t));
            ppc_irq_lat.raised = t;
        }
#endif
        event();
    }
}

#if BPPC_OS4_HEAPS
#include "os4_heaps.h"

static uint32_t guest_get32(uint32_t a) { const uint8_t *m = BOARD_RAM(a); return ((uint32_t)m[0] << 24) | (m[1] << 16) | (m[2] << 8) | m[3]; }
static void guest_put32(uint32_t a, uint32_t v) { uint8_t *m = BOARD_RAM(a); m[0] = v >> 24; m[1] = v >> 16; m[2] = v >> 8; m[3] = v; }
static uint32_t os4_sum(uint32_t sum, uint32_t a)
{
    const uint32_t w = guest_get32(a);
    for (int k = 24; k >= 0; k -= 8) sum = (sum ^ (w >> k & 0xff)) * 16777619u;
    return sum;
}

/*
    Called when the PPC is started: the heap ranges of os4_heaps.h go into the loaded kernel, and the free memory in
    its boot information grows by BPPC_EXTRA_RAM. Only for the kernel the sum names, and only while the boot
    information still ends at the last megabyte of the board: a second start finds the words changed and leaves all
    of it alone.
*/
static void os4_heaps(void)
{
    const unsigned n = sizeof os4_word / sizeof os4_word[0];
    uint32_t sum = 0x811c9dc5u, end = 0;

    for (unsigned i = 0; i < sizeof os4_check / sizeof os4_check[0]; i++) sum = os4_sum(sum, os4_check[i]);
    for (unsigned i = 0; i < n; i++) sum = os4_sum(sum, os4_word[i].addr);
    if (sum != OS4_SUM) return;
    for (uint32_t k = 52; k <= 68; k += 4) end += guest_get32(OS4_BOOT_AREA + k);
    if (end != RAM_BASE + RAM_SIZE - 2 * MAP_SIZE) return;
    for (unsigned i = 0; i < n; i++) guest_put32(os4_word[i].addr, os4_word[i].value);
    guest_put32(OS4_BOOT_AREA + 68, guest_get32(OS4_BOOT_AREA + 68) + BPPC_EXTRA_RAM);
    kprintf("[BPPC] AmigaOS 4.1 heaps: %d words replaced, %d MiB added\n", n, BPPC_EXTRA_RAM >> 20);
}
#endif

static void ppc_run(int run, int reset)
{
#if BPPC_OS4_HEAPS
    if (run) os4_heaps();
#endif
    if (run) SDResume();                       /* software only, never waits under board_lock */
    if (reset)
        put(BR_RESET_SEQ, get(BR_RESET_SEQ) + 1);
    put(BR_RUN, run);
    event();
}

#if BPPC_Z3_RAM
static int z3_ppc_at;
static int z3_ppc(uint32_t addr, int size, int write, uint32_t value, uint32_t *out);
#endif
static void reset(int hard)
{
    if (hard) {
        for (int i=0; i < 8; i++)
            io[i] = 0x7f;
        maprom = 0;
    }
    __atomic_store_n(&sd_reset_pending, 0, __ATOMIC_RELEASE);
#if BPPC_Z3_RAM
    z3_ppc_at = 0;
#endif
    io[REG_RESET] = 0x7f;
    io[REG_IRQ] = 0x7f;
    io[REG_IPL_EMU] = 0x40;
    io[REG_LOCK] = 0x01;
    lock_step = flash_unlocked = 0;
    bppc_m68k_halt = 0;
    inten = 1;          /* nothing hidden until the guest writes INTENA */
    ppc_run(0, 0);
    regions();
    rethink();
}

static uint8_t reg_read(int reg)
{
    switch (reg)
    {
        case REG_RESET:     return io[reg] & 0x1f;
#if BPPC_SCSI_ON_BUS
        case REG_IRQ:       return (io[reg] & 0x3e) | (bus(0x00f60008, 1, 0, 0) & 0x01);
#else
        case REG_IRQ:       return io[reg] & 0x3f;
#endif
        case REG_SHADOW:    return io[reg] | 0x08;
        case REG_LOCK:      return (io[reg] & 0x01) | 0x18 | (maprom ? 0x04 : 0);      /* 0x08: this is a Blizzard PPC */
        case REG_INT:       return io[reg] | 0x50;
        case REG_IPL_EMU:   return io[reg] | ((io[REG_INT] & INT_MASTER) ? IPL_M68K : 0);
        case 8:             return CARD_SIZE >> 24;     /* 0x40, not of the real board: memory in units of 16MB, for a ROM of our own */
        default:            return reg < 8 ? io[reg] : 0;
    }
}

static void reg_write(uint32_t offset, uint8_t v, int from_ppc)
{
    const int reg = (offset & 0xff) >> 3;
    const uint8_t old = reg < 8 ? io[reg] : 0;

    switch (offset & 0xff)
    {
        case 0x12:  maprom = 1; regions(); return;
        case 0x13:  maprom = 0; regions(); return;
        case 0x92:  if (v == 0x42) flash_unlocked = 1; return;
        case 0x93:  flash_unlocked = 0; return;
    }

    if (reg >= 8)
        return;

    if (reg == REG_LOCK)
    {
        /* The unlock sequence 0x60, 0x5x, 0x3x, 0x7x; the third step opens REG_SHADOW and the flash */
        static const uint8_t magic[] = { 0x60, 0x50, 0x30, 0x70 };

        if (lock_step < 4 && (lock_step ? (v & 0xf0) : v) == magic[lock_step]) {
            if (++lock_step == 3)
                flash_unlocked = 1;
        }
        else
            lock_step = 0;

        /* Bit 0, ownership of the bus */
        if ((v & 0x81) == 0x01) {
            io[reg] &= ~0x01;
        }
        else if (v == 0x81)
            io[reg] |= 0x01;
        return;
    }

    if (reg == REG_SHADOW && lock_step != 3)
        v &= 0x82;                                  /* locked: one bit only can change */

    if (v & 0x80)
        io[reg] |= v & 0x7f;
    else
        io[reg] &= ~v;

    switch (reg)
    {
        case REG_RESET:
        {
            uint8_t fixed = 0;

            /* With SELF_RESET set a CPU can reset the other one only, and nobody the Amiga */
            if (io[REG_SHADOW] & SHADOW_SELF)
                fixed = RESET_AMIGA | (from_ppc ? RESET_PPC : RESET_M68K);
            io[reg] = (io[reg] & ~fixed) | (old & fixed);

#if BPPC_SCSI_ON_BUS
            if ((old ^ io[reg]) & RESET_SCSI)
                bus(0x00f60000, 1, 1, (io[reg] & RESET_SCSI) ? 0x81 : 0x01);
#endif
            if ((old ^ io[reg]) & RESET_PPC) {
                if (__atomic_load_n(&sd_reset_pending, __ATOMIC_ACQUIRE) || SDRequestReset()) {
                    __atomic_store_n(&sd_reset_pending, 1, __ATOMIC_RELEASE);
                    ppc_run(0, 0);
                    if (__m68k_state) __m68k_state->INTF.RESET = 1;
                    event();                 /* core 0 services both held and running 68k */
                }
                else ppc_run(!!(io[reg] & RESET_PPC), io[reg] & RESET_PPC);
            }

            if ((old ^ io[reg]) & RESET_M68K) {
                bppc_m68k_halt = !(io[reg] & RESET_M68K);
                if (!bppc_m68k_halt)
                    bppc_m68k_reset = 1;
                if (__m68k_state)
                    __m68k_state->INTF.RESET = 1;
            }

            if (!(io[reg] & RESET_AMIGA)) {
                io[reg] |= RESET_AMIGA;
                ppc_run(0, 0);
                bppc_amiga_reset = 1;
                if (__m68k_state)
                    __m68k_state->INTF.RESET = 1;
            }
            break;
        }

        case REG_SHADOW:
            if ((old ^ io[reg]) & SHADOW_FLASH)
                flash_unlocked = !(io[reg] & SHADOW_FLASH);
            break;

#if BPPC_SCSI_ON_BUS
        case REG_IRQ:
            if ((old ^ io[reg]) & 0x02)
                bus(0x00f60008, 1, 1, (io[reg] & 0x02) ? 0x82 : 0x02);
            rethink();
            break;
#endif
        case REG_IPL_EMU:
            io[reg] = (io[reg] & ~IPL_M68K) | (old & IPL_M68K);
            __attribute__((fallthrough));
#if !BPPC_SCSI_ON_BUS
        case REG_IRQ:
#endif
        case REG_INT:
        case REG_INT_LVL:
            rethink();
            break;
    }
}

static uint32_t bus(uint32_t addr, int size, int write, uint32_t value)
{
    if (write) {
        switch (size) {
            case 1: ps_write_8(addr, value); break;
            case 2: ps_write_16(addr, value); break;
            default: ps_write_32(addr, value); break;
        }
        return 0;
    }

    switch (size) {
        case 1: return ps_read_8(addr);
        case 2: return ps_read_16(addr);
        default: return ps_read_32(addr);
    }
}

#if !BPPC_SCSI_ON_BUS
/*
    SCSI controller (NCR 53C710) with an empty bus. The firmware of the board always starts the controller and waits for
    its interrupt, so "nothing answers here" hangs the boot. This runs the SCRIPTS far enough to report a selection
    timeout for every target. Registers are kept by their little-endian numbers; the Amiga sees them at number ^ 3.
    no data phases - add them when a SCSI device is emulated here.
*/
enum { SIEN = 0x03, SFBR = 0x08, SBCL = 0x0b, DSTAT = 0x0c, SSTAT0 = 0x0d, DSA = 0x10, CTEST2 = 0x16, TEMP = 0x1c, ISTAT = 0x21, DSP = 0x2c, DSPS = 0x30, DIEN = 0x39 };
static uint8_t ncr[64];
static int ncr_waiting;                 /* SCRIPTS stopped in WAIT RESELECT, SIGP continues them */

/* Where a piece of the PPC's memory is in the Pi's memory, by the rows of regions(); 0 if it is not there in one piece */
static uint64_t ram_host(uint32_t a)
{
#if BPPC_EXTRA_RAM
    const uint32_t top = RAM_BASE + RAM_SIZE - 2 * MAP_SIZE;

    if (a >= top)
        return a - top < BPPC_EXTRA_RAM ? BPPC_EXTRA_PA + (a - top) : (uint64_t)(BOARD_RAM(a - BPPC_EXTRA_RAM) - KERNEL(0));
#endif
    return (uint64_t)(BOARD_RAM(a) - KERNEL(0));
}

uint64_t BPPCRamHost(uint32_t address, uint32_t bytes)
{
    const uint64_t size = (uint64_t)RAM_SIZE + BPPC_EXTRA_RAM;

    if (!bytes || address < RAM_BASE || address - RAM_BASE >= size || bytes > size - (address - RAM_BASE))
        return 0;
    return ram_host(address + (bytes - 1)) - ram_host(address) == bytes - 1 ? ram_host(address) : 0;
}

static uint32_t ncr_get32(int reg) { return ncr[reg] | (ncr[reg + 1] << 8) | (ncr[reg + 2] << 16) | ((uint32_t)ncr[reg + 3] << 24); }
static void ncr_put32(int reg, uint32_t v) { for (int i = 0; i < 4; i++) ncr[reg + i] = v >> (8 * i); }
/* The controller is driven by the PPC and gets the addresses of the PPC: the same layout as regions() */
#if BPPC_EXTRA_RAM
#define NCR_RAM_SIZE (RAM_SIZE + BPPC_EXTRA_RAM)
static uint8_t *ncr_ram(uint32_t a)
{
    const uint32_t top = RAM_BASE + RAM_SIZE - 2 * MAP_SIZE;
    return a < top ? BOARD_RAM(a) : a - top < BPPC_EXTRA_RAM ? KERNEL(BPPC_EXTRA_PA + (a - top)) : BOARD_RAM(a - BPPC_EXTRA_RAM);
}
#else
#define NCR_RAM_SIZE RAM_SIZE
#define ncr_ram(a) BOARD_RAM(a)
#endif
static int ncr_in_ram(uint32_t a, uint32_t n) { return a >= RAM_BASE && n <= NCR_RAM_SIZE && a - RAM_BASE <= NCR_RAM_SIZE - n; }
static uint32_t ncr_mem32(uint32_t a) { return ((uint32_t)*ncr_ram(a) << 24) | (*ncr_ram(a + 1) << 16) | (*ncr_ram(a + 2) << 8) | *ncr_ram(a + 3); }

static void ncr_irq(void)
{
    ncr[ISTAT] = (ncr[ISTAT] & ~0x03) | ((ncr[SSTAT0] & ncr[SIEN]) ? 0x02 : 0) | ((ncr[DSTAT] & ncr[DIEN] & 0x7f) ? 0x01 : 0);
    io[REG_IRQ] = (io[REG_IRQ] & ~IRQ_SCSI) | ((ncr[ISTAT] & 0x03) ? 0 : IRQ_SCSI);
    rethink();
}

static void ncr_run(void)
{
    uint32_t pc = ncr_get32(DSP);

    ncr_waiting = 0;
    for (int steps = 0; steps < 4096; steps++)
    {
        if (!ncr_in_ram(pc, 12))
            break;
        const uint32_t op = ncr_mem32(pc), arg = ncr_mem32(pc + 4);
        const int code = (op >> 27) & 7;

        if ((op >> 30) == 3)            /* memory move: count, source, destination */
        {
            const uint32_t n = op & 0xffffff, dst = ncr_mem32(pc + 8);
            if (!ncr_in_ram(arg, n))
                break;
            if (ncr_in_ram(dst, n))
                for (uint32_t i = 0; i < n; i++) *ncr_ram(dst + i) = *ncr_ram(arg + i);
            else if ((dst & 0xffffffc0) == 0x00f40000 && (dst & 0x3f) + n <= 64)
                for (uint32_t i = 0; i < n; i++) ncr[((dst + i) & 0x3f) ^ 3] = *ncr_ram(arg + i);
            else
                break;
            pc += 12;
        }
        else if ((op >> 30) == 2)       /* jump, call, return, interrupt; phase compares are false on an empty bus */
        {
            const int taken = (op & 0x00070000) ? !(op & 0x00080000) : !!(op & 0x00080000);
            pc += 8;
            if (!taken)
                continue;
            if (code == 3) {
                ncr_put32(DSPS, arg); ncr_put32(DSP, pc);
                ncr[DSTAT] |= 0x04;     /* SIR */
                ncr_irq();
                return;
            }
            if (code == 2) {            /* RETURN; the chip keeps the return address of CALL in TEMP */
                pc = ncr_get32(TEMP);
                continue;
            }
            if (code == 1)
                ncr_put32(TEMP, pc);
            pc = (op & 0x00800000) ? pc + arg : arg;
        }
        else if ((op >> 30) == 1)
        {
            const uint32_t alt = (op & 0x04000000) ? pc + 8 + arg : arg;
            pc += 8;
            if (code == 0) {            /* SELECT: nobody answers */
                ncr_put32(DSP, pc);
                ncr[SSTAT0] |= 0x20;    /* STO */
                ncr_irq();
                return;
            }
            if (code == 2) {            /* WAIT RESELECT: nobody will, SIGP takes the alternative address */
                if (ncr[ISTAT] & 0x20) { pc = alt; continue; }
                ncr_put32(DSP, alt);
                ncr_waiting = 1;
                return;
            }
            if (code >= 5) {            /* register operation: SFBR to register, register to SFBR, register in place */
                const int reg = (op >> 16) & 0x3f, src = code == 5 ? SFBR : reg, dst = code == 6 ? SFBR : reg;
                const uint8_t data = op >> 8, a = ncr[src];
                switch ((op >> 24) & 7) {
                    case 0: ncr[dst] = data; break;
                    case 1: ncr[dst] = a << 1; break;
                    case 2: ncr[dst] = a | data; break;
                    case 3: ncr[dst] = a ^ data; break;
                    case 4: ncr[dst] = a & data; break;
                    case 5: ncr[dst] = a >> 1; break;
                    default: ncr[dst] = a + data; break;        /* no carry, ADC is ADD */
                }
                if (src == CTEST2)
                    ncr[ISTAT] &= ~0x20;        /* reading CTEST2 clears SIGP */
            }
        }
        else
            break;
    }
    ncr_put32(DSP, pc);
    ncr[DSTAT] |= 0x01;                 /* IID: an instruction this model does not know */
    ncr_irq();
}

static uint32_t ncr_access(uint32_t offset, int size, int write, uint32_t value)
{
    uint32_t result = 0;
    int start = 0;

    while (bb_take(&board_lock,0))
        asm volatile("yield");
    for (int i = 0; i < size; i++)
    {
        const int reg = ((offset + i) & 0x3f) ^ 3;
        const uint8_t byte = value >> (8 * (size - 1 - i));

        if (!write) {
            /* SBCL reads the control lines of the bus (none active; written, it is the clock divider), DSTAT has DFE set */
            result = (result << 8) | (reg == SBCL ? 0 : reg == DSTAT ? ncr[reg] | 0x80 : ncr[reg]);
            if (reg == DSTAT || reg == SSTAT0) { ncr[reg] = 0; ncr_irq(); }
            if (reg == CTEST2) ncr[ISTAT] &= ~0x20;
        }
        else if (reg == ISTAT) {
            if (byte & 0x40) {          /* software reset */
                for (int k = 0; k < 64; k++) ncr[k] = 0;
                ncr_waiting = 0;
            }
            ncr[ISTAT] = (ncr[ISTAT] & 0x03) | (byte & 0xa0);
            if (byte & 0x80) ncr[DSTAT] |= 0x10;        /* ABRT */
            ncr_irq();
            if ((byte & 0x20) && ncr_waiting) start = 1;
        }
        else if (reg != DSTAT && reg != SSTAT0) {
            ncr[reg] = byte;
            if (reg == SIEN || reg == DIEN) ncr_irq();
            if (reg == DSP + 3) start = 1;
        }
    }
    if (start)
        ncr_run();
    bb_drop(&board_lock,0);
    return result;
}
#endif

/* Access to 0xf00000-0xf7ffff which is not served by mapped memory. Big-endian value at the address */
#if PPC_USB
extern uint32_t USBPort(uint32_t,int,int,uint32_t);
#endif
static uint32_t board_access(uint32_t addr, int size, int write, uint32_t value, int from_ppc)
{
    const uint32_t offset = addr & 0x7ffff;
    uint32_t result = 0;

    if (offset >= 0x70000)
    {
        /* /emu68/rtg-off, /emu68/net-off: the port is not there, the driver of the guest does not load */
        if (!from_ppc || ((offset & 0xff00) == 0x0100 && port_off[0]) || ((offset & 0xff00) == 0x0200 && port_off[1]))
            return 0;
#if PPC_USB
        /* One map on both Pis: 0000 SD, 0100 RTG, 0200 network, 0300 USB, 0400 monitor,
           0500 Pi 5 USB probe (diagnostic), 0600 Pi 5 temperature and fan. */
        if ((offset & 0xff00) == 0x0300) return USBPort(offset,size,write,value);
#endif
#ifdef BCM2712
#if PI5_RTG
        if ((offset & 0xff00) == 0x0100) return RTGPort(offset, size, write, value);
#endif
#if PI5_ETH
#if PI5_WIFI
        extern uint32_t pi5_net_port(uint32_t, int, int, uint32_t);
        if ((offset & 0xff00) == 0x0200) return pi5_net_port(offset, size, write, value);
#else
        extern uint32_t pi5_eth_port(uint32_t, int, int, uint32_t);
        if ((offset & 0xff00) == 0x0200) return pi5_eth_port(offset, size, write, value);
#endif
#endif
#if PI5_USB_PROBE
        extern uint32_t pi5_usb_probe(unsigned, int, int);
        if ((offset & 0xff00) == 0x0500) return pi5_usb_probe(offset, size, write);
#endif
        extern uint32_t Pi5SensorPort(uint32_t, int, int);
        if ((offset & 0xff00) == 0x0600) return Pi5SensorPort(offset, size, write);
        if ((offset & 0xff00) == 0x0400) { uint32_t MonitorPort(uint32_t, int, int, uint32_t); return MonitorPort(offset, size, write, value); }
        return (offset & 0xff00) ? 0 : SDPort(offset, size, write, value);
#else
        if ((offset & 0xff00) == 0x0400) { uint32_t MonitorPort(uint32_t, int, int, uint32_t); return MonitorPort(offset, size, write, value); }
        return (offset & 0xff00) == 0x0100 ? RTGPort(offset, size, write, value) :
               (offset & 0xff00) == 0x0200 ? WiFiPort(offset, size, write, value) : SDPort(offset, size, write, value);
#endif
    }

    if (offset >= 0x60000)
    {
        if (size != 1)
            return 0;
        while (bb_take(&board_lock,0))
            asm volatile("yield");
        if (write)
            reg_write(offset, value, from_ppc);
        else
            result = reg_read((offset & 0xff) >> 3);
        bb_drop(&board_lock,0);
        /* Test bench: the trace to compare with the reference model */
        if (bppc_trace)
            kprintf("[BPPC] %s %s %08x %02x\n", from_ppc ? "PPC" : "68k", write ? "BPUT" : "BGET", addr, write ? value : result);
        return result;
    }

#if BPPC_SCSI_ON_BUS
    /* Test bench: the SCSI controller of the board is a device of the emulator on the other side of the bus */
    if (offset >= 0x40000 && offset < 0x50000 && (io[REG_RESET] & RESET_SCSI))
        return bus(addr, size, write, value);
#endif

#if !BPPC_SCSI_ON_BUS
    if (offset >= 0x40000 && offset < 0x50000 && (io[REG_RESET] & RESET_SCSI)) {
        result = ncr_access(offset, size, write, value);
        if (bppc_trace)
            kprintf("[BPPC] %s SCSI %s%d %08x %x\n", from_ppc ? "PPC" : "68k", write ? "write" : "read", size, addr, write ? value : result);
        return result;
    }
#endif

    /* Flash. Writes (programming) are not supported; with the SCSI reset released nothing answers above 0x40000 */
    if (write) {
        static int shown;
        if (bppc_trace && shown++ < 40)
            kprintf("[BPPC] %s write%d %08x %x\n", from_ppc ? "PPC" : "68k", size, addr, value);
        return 0;
    }
    if (offset >= 0x40000 && (io[REG_RESET] & RESET_SCSI)) {
        static int shown;
        if (bppc_trace && shown++ < 40)
            kprintf("[BPPC] %s read%d %08x (no SCSI controller)\n", from_ppc ? "PPC" : "68k", size, addr);
        return NO_SCSI_VALUE & (0xffffffffu >> (32 - 8 * size));
    }
    for (int i=0; i < size; i++)
        result = (result << 8) | KERNEL(0x00f00000)[offset + i];

    return result;
}

static inline int on_board(uint32_t addr) { return (addr & 0xfff80000) == 0x00f00000; }

/* The 68k: 1 if the access was to the board */
int BPPCAccess68k(uint64_t *value, int size, uint32_t addr, int write)
{
    if (!on_board(addr) || size > 4)
        return 0;
    if (write)
        board_access(addr, size, 1, *value, 0);
    else
        *value = board_access(addr, size, 0, 0, 0);
    return 1;
}

#if PPC_PERF
/* Test bench: which addresses the PPC asks the board and the bus for (address | 1 for a write, and how often) */
uint32_t bppc_bus_hist[128][3], *bppc_bus_last;     /* [2]: ticks of the ARM timer, added by PPCBridgeIO() */
#endif

/* The PPC: board, or the bus of the Amiga */
#ifndef PPC_CHIP_KEEP
#define PPC_CHIP_KEEP 1
#endif
#if PPC_CHIP_KEEP
#include "chip_keep.h"
static uint32_t chip_read(uint32_t addr)
{
#if PI5_MMU_PROFILE
    extern void pi5_mmu_chip(uint32_t addr, int size, int write, uint32_t value);
    const uint32_t v = bus(addr, 4, 0, 0);
    pi5_mmu_chip(addr, 4, 0, v);
    return v;
#else
    return bus(addr, 4, 0, 0);
#endif
}
#endif

#if PPC_CHIP_LOG
#include "tlsf.h"
#endif
uint32_t BPPCBus(uint32_t addr, int size, int write, uint32_t value)
{
#if PPC_PERF
    {
        const uint32_t key = (addr & ~1u) | !!write;
        uint32_t *h = bppc_bus_hist[((addr >> 1) ^ (addr >> 9) ^ (addr >> 17) ^ write) & 127];
        if (h[0] != key) { h[0] = key; h[1] = h[2] = 0; }      /* a collision restarts the count */
        h[1]++;
        bppc_bus_last = h;
    }
#endif
    if (on_board(addr))
        return board_access(addr, size, write, value, 1);
#if BPPC_Z3_RAM
    if ((addr & 0xffff0000u) == 0x00e80000u) {
        uint32_t v;
        if (z3_ppc(addr, size, write, value, &v)) return v;
    }
#endif

    /*
        Serial output of the guest (SERDAT of Paula): the AmigaOS 4 kernel writes its debug output and its crash
        reports there. Copied to the console of the fork line by line; the write still goes to the Amiga.
    */
    if (write && (addr & 0x00fffffe) == 0x00dff030 && size <= 2) {
        static char line[160];
        static int fill;
        const char c = value & 0x7f;

        if (c == '\n' || fill == sizeof(line) - 1) {
            line[fill] = 0;
            kprintf("[OS4] %s\n", line);
            fill = 0;
        }
        else if (c >= ' ')
            line[fill++] = c;
    }

    /*
        DMACONR: AmigaOS 4 asks whether the blitter is busy before its drawing calls (measured: 12,700 reads a second
        while a window scrolls, each a cycle on the bus of the Amiga). While the 68k does not run, only a write of the
        PPC to DMACON or a blit it starts (BLTSIZE, BLTSIZH) changes the answer, apart from the blitter finishing: the
        value read last is given again until such a write, while the blitter was idle in it, for 20 ms at most.
        a copper list writing DMACON is seen up to 20 ms late; drop the cache if a program needs that.
    */
    if (!(io[REG_INT] & INT_MASTER) && (addr & 0x00fffffe) != 0x00dff09a && (addr & 0x00ffff00) == 0x00dff000) {
        static uint64_t dmaconr_at;
        static uint16_t dmaconr;
        static uint8_t dmaconr_valid;
        const uint32_t reg = addr & 0x00fffffe;

        if (write) {
            if (reg == 0x00dff096 || reg == 0x00dff058 || reg == 0x00dff05e || (size == 4 && (reg == 0x00dff094 || reg == 0x00dff056 || reg == 0x00dff05c)))
                dmaconr_valid = 0;
        }
        else if (reg == 0x00dff002 && size <= 2) {
            uint64_t now;
            asm volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
            if (!dmaconr_valid || now - dmaconr_at > 1080000) {
                dmaconr = bus(0x00dff002, 2, 0, 0);
                dmaconr_at = now;
                dmaconr_valid = !(dmaconr & 0x4000);        /* a busy blitter is asked again every time */
            }
            return size == 2 ? dmaconr : (addr & 1) ? dmaconr & 0xff : dmaconr >> 8;
        }
    }

#if PPC_CHIP_KEEP
    /* The bounds of the chip memory header, read by AmigaOS 4 in its memory calls: see chip_keep.h */
    if (addr < 0x00200000 && !(io[REG_INT] & INT_MASTER)) {
        static struct chip_keep kept[2];
        uint32_t v;
        uint64_t now;
        asm volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
        if (chip_keep_access(kept, addr, size, write, now, 1080000, chip_read, &v))
            return v;
    }
#endif

    /* INTENA: the master enable bit stays here while the PPC handles the interrupts, the other bits go to the chipset */
    if (write && size == 2 && (addr & 0x00ffffff) == 0x00dff09a) {
        if (io[REG_INT] & INT_MASTER) {
            /* the 68k handles the interrupts: the chipset gets everything */
            if (value & 0x4000) inten_chip = inten = !!(value & 0x8000);
        }
        else if (value & 0x4000) {
            const int on = !!(value & 0x8000);
            if (on && !inten_chip) inten_chip = 1;              /* enable the chipset once, with this write */
            else value &= ~0x4000u;                             /* the chipset keeps what it has */
            if (on != inten) {
                while (bb_take(&board_lock,0))
                    asm volatile("yield");
                inten = on;
                rethink();
                bb_drop(&board_lock,0);
            }
            if (!(value & 0x7fff))
                return 0;                                       /* nothing left for the chipset */
        }
    }
    if (!write && (addr & 0x00ffffff) == 0x00dff01c && (size == 2 || size == 4) && !(io[REG_INT] & INT_MASTER)) {
        /* INTENAR: the bit as the guest set it */
        const uint32_t bit = size == 2 ? 0x4000u : 0x40000000u;
        uint32_t v = bus(addr, size, 0, 0);
        v = inten ? v | bit : v & ~bit;
        return size == 4 && port_irqs() ? v | 0x0008 : v;
    }

    /*
        Interrupts of the network and SD ports: there is no wire from the Pi to INT2 of the Amiga.
        Put the request where the guest looks for it: level 2 in the level register (rethink()) and the PORTS bit of INTREQR here.
    */
    if (!write && port_irqs() && (addr & 0x00fffffc) == 0x00dff01c) {
        const uint32_t v = bus(addr, size, 0, 0);
        return size == 4 ? v | 0x0008 : (size == 2 && (addr & 2)) || (size == 1 && (addr & 3) == 3) ? v | 0x0008 : v;
    }

    if (!write && (rc_mouse_x | rc_mouse_y | rc_mouse_button))
    {
        /*
            Remote control, mouse of port 1 for the PPC guest: movement goes into the counters of JOY0DAT (low byte
            horizontal, high byte vertical), at most two counts per read so that the pointer acceleration of the
            guest stays out of it; the left button is bit 6 of CIA-A port A, low when pressed.
        */
        if ((addr & 0x00fffffe) == 0x00dff00a && size <= 2) {
            static uint8_t add_x, add_y;
            uint32_t v;
            if (rc_mouse_x) { const int d = rc_mouse_x > 0 ? (rc_mouse_x > 2 ? 2 : rc_mouse_x) : (rc_mouse_x < -2 ? -2 : rc_mouse_x); add_x += d; rc_mouse_x -= d; }
            if (rc_mouse_y) { const int d = rc_mouse_y > 0 ? (rc_mouse_y > 2 ? 2 : rc_mouse_y) : (rc_mouse_y < -2 ? -2 : rc_mouse_y); add_y += d; rc_mouse_y -= d; }
            v = bus(0x00dff00a, 2, 0, 0);
            v = (((v >> 8) + add_y) & 0xff) << 8 | ((v + add_x) & 0xff);
            return size == 2 ? v : (addr & 1) ? v & 0xff : v >> 8;
        }
        if ((addr & 0x00ffffff) == 0x00bfe001 && size == 1 && rc_mouse_button)
            return bus(addr, size, 0, 0) & ~0x40u;
    }

    /*
        Above the 24 bit bus of the A1200 there is only the memory of the board. An access that ends here goes to an
        address without memory: the guest believes in a memory layout this model does not have (kernel 53.89 did,
        hardware observation, 2026-12-06). The first ones are printed, the bus still gets the access as before.
    */
    if (addr >= 0x01000000) {
        static uint32_t count;
        if (count++ < 16)
            kprintf("[BPPC] WARNING: PPC %s address %08x, no memory there (#%d)\n", write ? "writes to" : "reads", addr, count);
    }
#if PPC_CHIP_LOG
    /* Diagnostics: the writes of the PPC to chip memory, the newest 512 thousand of them, for a dump of the memory of
       the Pi. Found by its first words "CHIPLOG!"; a record: time, address | size << 28, value, and what the memory
       holds once the bridge has confirmed the write (bench M5 only: chip memory is the Pi's memory at 0 there). */
    if (write && addr < 0x00200000) {
        static uint32_t *log;
        if (!log && (log = tlsf_malloc(tlsf, 16 + (16 << 19)))) { log[0] = 0x43484950; log[1] = 0x4c4f4721; log[2] = 0; }
        if (log) {
            uint32_t *r = log + 4 + 4 * (__atomic_fetch_add(&log[2], 1, __ATOMIC_RELAXED) & 0x7ffff);
            const volatile uint8_t *m = (const volatile uint8_t *)(0xffffff9000000000ULL + addr);
            uint64_t t;
            uint32_t back = 0;
            asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t));
            bus(addr, size, 1, value);
            for (int i = 0; i < size; i++) back = back << 8 | m[i];
            r[0] = t; r[1] = addr | (uint32_t)size << 28; r[2] = value; r[3] = back;
            return 0;
        }
    }
#endif
#if PI5_MMU_PROFILE
    if (addr < 0x00200000) {
        extern void pi5_mmu_chip(uint32_t addr, int size, int write, uint32_t value);
        const uint32_t v = bus(addr, size, write, value);
        pi5_mmu_chip(addr, size, write, write ? value : v);
        return v;
    }
#endif

    return bus(addr, size, write, value);
}

/* For the remote control: the registers of the board and the control words of the PPC core, 16 words */
void BPPCState(uint32_t *out)
{
    out[0] = (io[0] << 24) | (io[1] << 16) | (io[2] << 8) | io[3];
    out[1] = (io[4] << 24) | (io[5] << 16) | (io[6] << 8) | io[7];
    out[2] = get(BR_RUN);
    out[3] = get(BR_PAUSED);
    out[4] = get(BR_RESET_SEQ);
    out[5] = get(BR_EXT_IRQ);
    out[6] = (maprom << 24) | (bppc_m68k_halt << 16) | (bppc_int2 << 8) | amiga_ipl;
    out[7] = get(BR_EVENT_SEQ);
}

#if PPC_PERF
/* Run on the requesting core, before BPPCDump waits for board_lock or the PPC.
   No MMIO, no SD lock, and no console output while holding board_lock. */
static void irq_dump(void)
{
    void SDIRQSnapshot(uint32_t *out);
    uint32_t sd[4], causes = 0, ext = 0, seq = 0, ipl = 0, enabled = 0;
    uint32_t master = 0, mask = 0, levels = 0;
    const int valid = !__atomic_test_and_set(&board_lock, __ATOMIC_ACQUIRE);
    if (valid) {
        causes = port_irqs(); ext = get(BR_EXT_IRQ); seq = get(BR_EVENT_SEQ);
        ipl = amiga_ipl; enabled = inten;
        master = io[REG_INT]; mask = io[REG_IPL_EMU]; levels = io[REG_INT_LVL];
        bb_drop(&board_lock,0);
    }
    SDIRQSnapshot(sd);
    kprintf("[IRQ] board_valid=%d port_irq_causes=%x sd_irq=%x slot=%d gate=%x sd_lock=%d BR_EXT_IRQ=%d amiga_ipl=%d inten=%d regs=%02x/%02x/%02x event=%u\n",
            valid, causes, sd[0], sd[1], sd[2], sd[3], ext, ipl, enabled, master, mask, levels, seq);
}
#endif

/* Diagnostics: make the PPC core print its state on the console */
void BPPCDump(void)
{
#if PPC_PERF
    irq_dump();
#endif
    while (bb_take(&board_lock,0)) {
        if (ppcHostFaults()) { bb_cancel(); return; }
        asm volatile("yield");
    }
    put(BR_DUMP_SEQ, get(BR_DUMP_SEQ) + 1);
    event();
    bb_drop(&board_lock,0);
}

/* Remote control: a byte of the memory of the Amiga; the memory of the board directly, the rest over the bus */
uint8_t BPPCPeek(uint32_t a)
{
    extern unsigned int (*ps_read_8)(unsigned int address);
    return a >= RAM_BASE && a < RAM_BASE + RAM_SIZE ? *BOARD_RAM(a) : ps_read_8(a & 0x00ffffff);
}

/* The network port (boards/wifi_port.c) raises or drops its interrupt request */
void BPPCNetIRQ(int on)
{
    while (bb_take(&board_lock,0)) {
        if (ppcHostFaults()) { bb_cancel(); return; }
        asm volatile("yield");
    }
    if (on) __atomic_fetch_or(&port_irq_causes, PORT_IRQ_NET, __ATOMIC_RELEASE);
    else __atomic_fetch_and(&port_irq_causes, ~PORT_IRQ_NET, __ATOMIC_RELEASE);
    rethink();
    bb_drop(&board_lock,0);
}

/* SD callers release every SD lock first. Read the current cause here, never a saved level. */
#if PPC_PERF
/* Console command B: the loops of tests/ppcbench run natively on this ARM core, on memory of the guest (read only)
   and on buffers of the emulator. The ceiling for what a translated loop of the guest can reach. */
static uint32_t mem_bench_buf[2][1 << 20];
static uint32_t __attribute__((noinline)) mem_bench_read(const volatile uint32_t *p, uint32_t words)
{
    uint32_t sum = 0;
    for (uint32_t j = 0; j < words; j += 8) {
        sum += p[j] + p[j + 1] + p[j + 2] + p[j + 3];
        sum += p[j + 4] + p[j + 5] + p[j + 6] + p[j + 7];
    }
    return sum;
}
void BPPCMemBench(void)
{
    const uint32_t words = 1 << 20, reps = 64;
    volatile uint32_t *a = mem_bench_buf[0], *b = mem_bench_buf[1];
    uint64_t t[5], f;
    uint32_t sum = 0;
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t[0]));
    for (uint32_t r = 0; r < reps; r++) sum += mem_bench_read((const volatile uint32_t *)BOARD_RAM(RAM_BASE + 0x04000000), words);
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t[1]));
    for (uint32_t r = 0; r < reps; r++) for (uint32_t j = 0; j < words; j++) a[j] = r;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t[2]));
    for (uint32_t r = 0; r < reps; r++) sum += mem_bench_read(a, words);
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t[3]));
    for (uint32_t r = 0; r < reps; r++) for (uint32_t j = 0; j < words; j++) b[j] = a[j];
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t[4]));
    kprintf("[BPPC] ARM memory, 4 MB x %d, MB/s: read guest RAM %d, set %d, read %d, copy %d (sum %08x)\n", reps,
        (uint32_t)(4ull * reps * f / (t[1] - t[0])), (uint32_t)(4ull * reps * f / (t[2] - t[1])),
        (uint32_t)(4ull * reps * f / (t[3] - t[2])), (uint32_t)(4ull * reps * f / (t[4] - t[3])), sum);
}
#endif

void BPPCSDIRQ(void)
{
    while (bb_take(&board_lock,0)) asm volatile("yield");
    if (SDIRQLevel()) __atomic_fetch_or(&port_irq_causes, PORT_IRQ_SD, __ATOMIC_RELEASE);
    else __atomic_fetch_and(&port_irq_causes, ~PORT_IRQ_SD, __ATOMIC_RELEASE);
    rethink();
    bb_drop(&board_lock,0);
}

void BPPCSDClearLocked(void)
{
    __atomic_fetch_and(&port_irq_causes, ~PORT_IRQ_SD, __ATOMIC_RELEASE);
    rethink();
}

/* Core 0 only, outside board_lock, including at the entry with a running 68k. */
static void sd_reset_service(void)
{
    /* No lock for the look: this runs on every pass of the loop of core 0 while the 68k is held (the whole life
       of the PPC system), and taking and releasing board_lock there starves the test-and-set of the PPC core in
       BPPCSDIRQ/BPPCNetIRQ (A1200: a retire write of the card port took 0.8 ms on average, up to 16 ms). */
    if (!__atomic_load_n(&sd_reset_pending, __ATOMIC_ACQUIRE)) return;
    SDQuiesce();
    while (bb_take(&board_lock,0)) asm volatile("yield");
    if (__atomic_load_n(&sd_reset_pending, __ATOMIC_ACQUIRE) && SDCanResume()) {
        __atomic_store_n(&sd_reset_pending, 0, __ATOMIC_RELEASE);
        if (io[REG_RESET] & RESET_PPC) ppc_run(1, 1);
    }
    bb_drop(&board_lock,0);
}

/* Interrupt level of the Amiga changed (housekeeper) */
void BPPCSetIPL(int level)
{
    /* The running 68k clears RESET after returning from board service. Reassert a
       deferred release until serviced, even if a late worker finished in that window. */
    if (__atomic_load_n(&sd_reset_pending, __ATOMIC_ACQUIRE) && SDCanResume() && __m68k_state) {
        __m68k_state->INTF.RESET = 1;
        asm volatile("sev" ::: "memory");
    }
    if (level == amiga_ipl)
        return;
    while (bb_take(&board_lock,0)) {
        if (ppcHostFaults()) { bb_cancel(); return; }
        asm volatile("yield");
    }
    amiga_ipl = level;
    rethink();
    bb_drop(&board_lock,0);
}

/*
    On the 68k core, with the 68k stopped at an instruction boundary: wait while it is held in reset, reset the Amiga
    if asked to, bring the Kickstart area in line with MapROM. Returns 1 if the 68k has to restart from its vector.
*/
/* What the 68k core does for the PPC guest while the 68k is held: not 0 if there was something to do */
static int hold_work(void)
{
    sd_reset_service();
#ifndef BCM2712
    return RTGFrame() | WiFiService();
#elif PI5_RTG && PI5_WIFI
    return (port_off[0] ? 0 : RTGFrame()) | WiFiService();
#elif PI5_RTG
    return !port_off[0] && RTGFrame();
#else
    return 0;
#endif
}

#if USER_HOST
#include "user_host.h"
/* Between the system calls of the user host's program: the same work; not 0 when the hold is over */
static int hold_tick(void)
{
    hold_work();
    return !bppc_m68k_halt || bppc_amiga_reset;
}
#endif

int BPPCHold68k(void)
{
    extern void ps_send_reset(void);
    int restart = bppc_m68k_reset;

    sd_reset_service();
    /* While the 68k is held its core copies the screen of the PPC guest to the HDMI output and serves its network */
    while (bppc_m68k_halt && !bppc_amiga_reset) {
#if USER_HOST
        user_host_held(hold_tick);      /* the archive's program runs here when it is asked for */
#endif
        if (!hold_work())
            asm volatile("wfe");
    }
    sd_reset_service();
    if (restart || bppc_m68k_reset || bppc_amiga_reset)
        SDQuiesce();                          /* core 0, before board_lock and before releasing the 68k */
#if !defined(BCM2712) || PI5_RTG
    RTGReset();
#endif

    restart |= bppc_m68k_reset;
    bppc_m68k_reset = 0;

    if (bppc_amiga_reset) {
        bppc_amiga_reset = 0;
        while (bb_take(&board_lock,0))
            asm volatile("yield");
        reset(0);
        /* The PPC system took the interrupts of the Amiga for itself; the 68k which starts the machine again needs
           them back, or the Kickstart waits for ever in its dispatcher (warm restart of AmigaOS 4, A1200). */
        io[REG_INT] |= INT_MASTER;
        rethink();
        bb_drop(&board_lock,0);
        ps_send_reset();
        restart = 1;
    }

    if (restart) { extern volatile uint32_t rc_acc_left; rc_acc_left = 64; }

    if (restart && maprom != maprom_applied) {
        const uint8_t *src = maprom ? BOARD_RAM(RAM_BASE + CARD_SIZE - MAP_SIZE) : kickstart;

        maprom_applied = maprom;
        for (uint32_t i=0; i < MAP_SIZE; i++)
            KERNEL(0x00f80000)[i] = KERNEL(0x00e00000)[i] = src[i];
        cache_invalidate_all(ICACHE);
        kprintf("[BPPC] MapROM %s\n", maprom ? "on: Kickstart area from the end of board memory" : "off");
    }

    return restart;
}

/* The 68k RESET instruction: the board resets the CPU with the Amiga */
void BPPCResetInstruction(void)
{
    SDQuiesce();                              /* core 0, no board_lock; idempotent after do_reset() */
    kprintf("[BPPC] RESET instruction\n");
    while (bb_take(&board_lock,0))
        asm volatile("yield");
    reset(0);
    bb_drop(&board_lock,0);
    bppc_m68k_reset = 1;
    if (__m68k_state)
        __m68k_state->INTF.RESET = 1;
}

/*
    Zorro III: Kickstart gives the first board 0x40000000, which is the memory of this board (a real A1200 has no
    Zorro III). Boards without a driver take that range, so the ROM board of Emu68 lands behind it: one board for
    256 or 512MB, more for the sizes between (bppc_z3.h).
*/
static const uint16_t z3_hole_rom[32] = {
    0x8000, 0x0000,                             /* Zorro III, no ROM, not memory; the size code goes into the second word */
    (uint16_t)~0x2fff, (uint16_t)~0x0fff,       /* product 0x20 */
    (uint16_t)~0x3fff, (uint16_t)~0x0fff,       /* flags: Zorro III, extended size (code 4 = 256MB) */
    (uint16_t)~0x0fff, (uint16_t)~0x0fff,
    (uint16_t)~0x6fff, (uint16_t)~0xdfff, (uint16_t)~0x7fff, (uint16_t)~0x3fff,     /* manufacturer 0x6d73 */
    (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff,
    (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff,
    (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff,
    (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff,
    (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff, (uint16_t)~0x0fff,
};
static uint16_t z3_hole[5][32];

static void hole_map(struct ExpansionBoard *board);
static struct ExpansionBoard hole[4] = {
    { z3_hole[0], 0, 0, 1, 0, hole_map }, { z3_hole[1], 0, 0, 1, 0, hole_map },
    { z3_hole[2], 0, 0, 1, 0, hole_map }, { z3_hole[3], 0, 0, 1, 0, hole_map },
};
#if BPPC_Z3_RAM
static void z3ram_map(struct ExpansionBoard *board)
{
    kprintf("[BPPC] Zorro III memory board of %dMB at %08x%s\n", board->rom_size >> 20, board->map_base,
        board->map_base == RAM_BASE + CARD_SIZE ? "" : ": NOT where its memory is");
}
static struct ExpansionBoard z3ram = { z3_hole[4], BPPC_Z3_RAM, 0, 1, 1, z3ram_map };

/*
    AmigaOS 4 configures the boards again by itself, with accesses of the PPC, which go to the bus of the Amiga
    and not to the boards of the emulator: it saw none of them. Here the PPC gets the placeholders and then the
    memory board, this time as a memory board, in the configuration space of Zorro II (0x00e80000), before
    whatever is on the bus. z3_ppc_at: the board being configured, from the start again after a reset.
    Returns 0 when the access is for the bus.
*/
static int z3_ppc_at;
static int z3_ppc(uint32_t addr, int size, int write, uint32_t value, uint32_t *out)
{
    const uint32_t off = addr & 0xffff;
    struct ExpansionBoard *b;
    uint32_t want = RAM_BASE, base;
    int n = 0;

    while (n < 4 && hole[n].enabled) n++;
    if (z3_ppc_at > n) return 0;
    b = z3_ppc_at < n ? &hole[z3_ppc_at] : &z3ram;
    for (int i = 0; i < z3_ppc_at; i++) want += hole[i].rom_size;
    if (!write) {
        const uint8_t *rom = b->rom_file;
        uint32_t v = 0;
        for (int i = 0; i < size; i++) {
            uint8_t byte = off + i < 64 ? rom[off + i] : 0xff;
            if (off + i == 0 && b == &z3ram) byte |= 0x20;      /* er_Type: memory board */
            v = v << 8 | byte;
        }
        *out = v;
        return 1;
    }
    if (off == 0x44) {
        base = size == 1 ? value << 24 : size == 2 ? (value & 0xffff) << 16 : value & 0xffff0000u;
        kprintf("[BPPC] PPC: Zorro III %s of %dMB at %08x%s\n", b == &z3ram ? "memory board" : "placeholder",
            b->rom_size >> 20, base, base == want ? "" : ": NOT where its memory is");
        z3_ppc_at++;
    }
    else if (off == 0x4c || off == 0x4e) {
        kprintf("[BPPC] PPC: Zorro III board %d shut up\n", z3_ppc_at);
        z3_ppc_at++;
    }
    *out = 0;
    return 1;
}
#endif
/* in the Zorro II part of the list, to come before every Zorro III board; one array, the linker keeps its order */
static void * __attribute__((used, section(".boards.z2"))) _hole[] = { &hole[0], &hole[1], &hole[2], &hole[3],
#if BPPC_Z3_RAM
    &z3ram,
#endif
};

static void hole_map(struct ExpansionBoard *board)
{
    uint32_t want = RAM_BASE;

    for (struct ExpansionBoard *b = hole; b != board; b++) want += b->rom_size;
    kprintf("[BPPC] Zorro III placeholder of %dMB over the memory of the board at %08x%s\n", board->rom_size >> 20,
        board->map_base, board->map_base == want ? "" : ": NOT where the memory is, the ROM board may land inside it");
}

static void hole_init(void)
{
    uint32_t size[4];
    uint8_t code[4];
    int n = bppc_z3_parts(CARD_SIZE, size, code);

    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 32; k++) z3_hole[i][k] = z3_hole_rom[k];
        z3_hole[i][1] = (uint16_t)(code[i] << 12);
        hole[i].rom_size = size[i];
        hole[i].enabled = 1;
    }
#if BPPC_Z3_RAM
    /* the same board with product 0x21. Not a memory board for Kickstart: the OS 4 loader takes the last block of
       the memory list for the memory of this board (it put the kernel at 0x60000000, 2026-12-24). The PPC gets
       the board with the memory bit, see z3_ppc() */
    for (int k = 0; k < 32; k++) z3_hole[4][k] = z3_hole_rom[k];
    z3_hole[4][1] = (uint16_t)((__builtin_ctz(BPPC_Z3_RAM) - 24) << 12);
    z3_hole[4][3] = (uint16_t)~0x1fff;
#endif
}

void BPPCInit(const uint8_t *rom, const uint8_t *flash, int trace, int sd_selftest)
{
    hole_init();
#ifndef BCM2712
    port_off[0] = dt_find_property(dt_find_node("/emu68"), "rtg-off") != NULL;
    port_off[1] = dt_find_property(dt_find_node("/emu68"), "net-off") != NULL;
#elif PI5_RTG
    extern int pi5_rtg_ready(void);
    port_off[0] = !pi5_rtg_ready() || dt_find_property(dt_find_node("/emu68"), "rtg-off") != NULL;
    kprintf("[RTG] Pi 5 guest display %s\n", port_off[0] ? "off" : "ready");
#endif
#if defined(BCM2712) && PI5_ETH
    extern int pi5_eth_init(void);
    of_node_t *cfg = dt_find_node("/emu68");
#if PI5_WIFI
    /* the cable if config.txt asks for it, and the radio; one port for both (boards/wifi_port.c) */
    extern uint8_t pi5_net_cable;
    port_off[1] = !cfg || dt_find_property(cfg, "net-off");
    pi5_net_cable = !port_off[1] && dt_find_property(cfg, "ethernet") && pi5_eth_init();
    kprintf("[ETH] guest port %s, cable %s\n", port_off[1] ? "off" : "ready", pi5_net_cable ? "on" : "off");
#else
    port_off[1] = !cfg || dt_find_property(cfg, "net-off") ||
                  !dt_find_property(cfg, "ethernet") || !pi5_eth_init();
    kprintf("[ETH] guest port %s\n", port_off[1] ? "off" : "ready");
#endif
#endif
    bppc_trace = trace;
    for (uint32_t i=0; i < MAP_SIZE; i++)
        kickstart[i] = rom[i];
#if !PISTORM_BRIDGE
    /*
        Hardware: the memory of the board is RAM of the Pi with whatever the last run, the boot loader of the Pi
        or the network boot left in it. Start with it cleared, as the emulated Pi of the test bench does.
    */
    for (uint32_t at = RAM_BASE; at < RAM_BASE + RAM_SIZE; at += 8)
        *(uint64_t *)BOARD_RAM(at) = 0;
#if BPPC_EXTRA_RAM
    for (uint32_t at = 0; at < BPPC_EXTRA_RAM; at += 8)
        *(uint64_t *)KERNEL(BPPC_EXTRA_PA + at) = 0;
#endif
    /*
        The request buffer of the firmware mailbox was at 0x1000 of the Pi, which is 0x40001000 of the board memory
        now: a clock query at a card start or a change of the screen mode wrote into memory of the guest. It moves
        behind the board memory and its hole, still below 1GB as the firmware wants.
    */
#ifndef BCM2712
    {
        extern uint32_t *FBReq;
        FBReq = (uint32_t *)KERNEL(RAM_SIZE + 0x01000000u);
    }
#endif
#endif
    for (uint32_t i=0; i < 0x80000; i++)
        KERNEL(0x00f00000)[i] = flash[i];
    mmu_map(0x00f00000, 0x00f00000, 0x00040000, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
    put(BR_HID1, 0xc0000000);
#ifdef BPPC_HALT
    put(BR_HALT, BPPC_HALT);        /* test bench: stop the PPC at an exception from this address, with its registers */
#endif
    SDWholeCard(dt_find_property(dt_find_node("/emu68"), "sd-whole-card") != NULL);
    SDInit(sd_selftest);
    reset(1);
    kprintf("[BPPC] Blizzard PPC: flash at 0x00f00000, registers at 0x00f60000, RAM %08x-%08x\n", RAM_BASE, RAM_BASE + RAM_SIZE - 1);
}

#endif /* PPC_BOARD */
