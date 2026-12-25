/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    SD card for the PPC guest (AmigaOS 4) of the Blizzard PPC model.

    The 68k side reaches the card with its own driver (brcm-emmc.device in the ROM of the Emu68 board) which works
    on the registers of the controller. A PPC guest has no such driver, and AmigaOS 4 stops the 68k. So the card
    is driven here, on the ARM side, and the guest gets a register port in the address space of the board
    (0x00f70000, 32-bit big-endian accesses):

        0x00  write: command, 1 = read, 2 = write, done when the access returns. read: status of the last command
        0x04  first sector, relative to the drive
        0x08  number of sectors, 1..SD_MAX_SECTORS
        0x0c  buffer, an effective address of the guest
        0x10  read: size of the drive in sectors, 0 if there is none
        0x14  read: 'APSD'
        0x18  write: a number for the console (the driver reports the commands it gets, the first 200 are shown)
        0x1c  read: maximum sectors per command
        0x20  read: first missing guest address after ST_RETRY, otherwise 0
        0x24  CAPS: 0x53440100 | ASYNC_PIO (1) | COMPLETION_IRQ (2) | BOOT (4) | DISK_IN_COMMAND (16)
        0x28  REQUEST_ID: nonzero 31-bit ID; frozen until retirement
        0x2c  STATE: IDLE=0 PREPARING=1 QUEUED=2 RUNNING=3 DONE=4 COLLECTED=5 CLOSED=6
        0x30  DONE_ID; 0x34 RESULT: retained terminal record, independent of submission status
        0x38  IRQ: enable bit 0 (RW), pending bit 1 (RO)
        0x3c  RETIRE: matching ID; bit 31 discards an uncollected read
        0x40  EPOCH: session generation
        0x44  WAIT: read only, the STATE after up to SD_WAIT_US (600 us) spent here waiting for QUEUED/RUNNING to end
        0x48  PPC_SD_BOOT: read only, sectors of the first FAT partition of the card (0: none). A first sector with
              bit 31 set is in that partition instead of the drive; CAPS bit 2 says so.
        0x4c  PPC_SD_SLICES: read only, number (0..7) of further type 0x76 partitions after the first. 0x50 + 4 * (n - 1)
              gives the sectors of disk n. Commands 1, 2, 0x101 and 0x102 take the disk n in bits 16-31 (0: the drive
              and the boot partition); the first sector then counts from the start of that disk, all 32 bits of it, as
              in the units of brcm-sdhc.device. CAPS bit 4 says so.

    Commands 0x101/0x102 submit a read/write (status 8 accepted, 9 busy); 0x103 collects a successful read.
    SD_ASYNC=0 preserves the old port, including zero reads of the new registers.

    The drive is the first primary partition of type 0x76 of the card, the same thing brcm-emmc.device shows as
    its unit 1: a whole Amiga disk with its own RDB. Whole-card export without an MBR is opt-in.
    With PPC_SD_SLICES each further such partition is a drive of its own (own RDB), like the units of brcm-sdhc.device.
    With PPC_SD_BOOT the first FAT partition (the boot files of the Pi) is a second slice, see 0x48.

    The controller is the second SDHCI of the BCM2711 (EMMC2), polled, one command at a time.
    A Compute Module with eMMC has no card slot: when CMD8 gets no answer the eMMC bring-up is tried (CMD1,
    host-assigned address, SWITCH to four data lines, size from EXT_CSD), 25 MHz. Sector commands are the same.
    Commands 1/2 remain synchronous. Async PIO uses core 1 and a retained ARM-only bounce buffer; no DMA.
*/

#include "config.h"

#if PPC_BOARD

#include <stdint.h>
#include "support.h"

#ifdef BCM2712
#include "ppc_platform.h"
/* TTBR1 device mapping, independent of the current PPC translation root. */
#define EMMC PI5_SD_HOST
#else
#define EMMC        0xf2340000UL
#endif
enum { BLKSIZECNT = 0x04, ARG1 = 0x08, CMDTM = 0x0c, RESP0 = 0x10, DATA = 0x20, STATUS = 0x24, CONTROL0 = 0x28,
       CONTROL1 = 0x2c, INTERRUPT = 0x30, IRPT_MASK = 0x34, IRPT_EN = 0x38, CAPS = 0x40 };
enum { INT_CMD_DONE = 0x0001, INT_DATA_DONE = 0x0002, INT_WRITE_RDY = 0x0010, INT_READ_RDY = 0x0020, INT_ERROR = 0x8000 };

/* Commands: index, response type, CRC and index check, data and transfer mode bits */
#define CMD(i, bits)    (((uint32_t)(i) << 24) | (bits))
#define R_NONE  0x00000000
#define R1      0x001a0000
#define R1B     0x001b0000
#define R2      0x00090000
#define R3      0x00020000
#define READ1   0x003a0010
#define READN   0x003a0036      /* multiple blocks, block count, automatic CMD12 */
#define WRITE1  0x003a0000
#define WRITEN  0x003a0026

enum { ST_OK, ST_ABSENT, ST_RANGE, ST_IO, ST_RETRY, ST_TIMEOUT, ST_CARD, ST_PROTECTED, ST_ACCEPTED, ST_BUSY };
#define SD_RESET_WAIT_US 5000000             /* finish the accepted port access */
#define SD_RESET_CLEANUP_US 1000000          /* cancellation acknowledgement and controller cleanup */
#define CARD_READY_US 1000000                 /* hardware tuning: final write status / recovery state */
#define R1_ERRORS     0xfff9a008u              /* errors, locked, CSD overwrite, WP skip, erase reset, AKE */
#define R1_WP         ((1u << 26) | (1u << 15))
#define R1_READY_TRAN ((1u << 8) | (4u << 9))
#define RESET_LINES   ((1u << 25) | (1u << 26))
#ifndef SD_MAX_SECTORS
#define SD_MAX_SECTORS 128
#endif
#if SD_MAX_SECTORS < 8 || SD_MAX_SECTORS > 256
#error SD_MAX_SECTORS must be in 8..256
#endif
#ifndef SD_PRE_ERASE
#define SD_PRE_ERASE 0                    /* measured on the A1200: no gain for the writes of the file system */
#endif

#ifndef PPC_SD_BOOT
#define PPC_SD_BOOT 0
#endif
#ifndef PPC_SD_SLICES
#define PPC_SD_SLICES 1
#endif
#ifndef SD_ASYNC
#define SD_ASYNC 1
#endif

#ifndef SD_HIGH_SPEED
#define SD_HIGH_SPEED 1
#endif
#ifndef SD_READ_RECOVERY
#define SD_READ_RECOVERY 1         /* a failed read lowers the clock one step, down to 12.5 MHz */
#endif
#ifndef SD_HS_HZ
#define SD_HS_HZ 50000000
#endif

extern void *PPCMMUHostAddress(uint32_t ea, int write);
uint32_t get_clock_rate(uint32_t clock_id);

static uint32_t commands;                       /* reads and writes the guest asked for */
static uint32_t base_clock, drive_start, drive_size, reg_lba, reg_count, reg_buffer;
static _Atomic uint32_t status = ST_ABSENT;
static uint8_t tried, block_addressed, whole_card, pending, latched, multi_active;
static uint8_t high_speed, high_speed_failed, fallback_reported;
static uint8_t mmc, probing;                    /* eMMC of a Compute Module; a quiet CMD8 probe */
#if SD_READ_RECOVERY
/* Only a failed read may request these changes. Never change clocks
   in flight, replay a write or continue with unchecked media. */
static uint8_t slow_read_clock, read_stop_failed;
static void reduce_read_clock(void)
{
    if (high_speed) high_speed_failed = 1;
    else slow_read_clock = 1;
}
#endif
static uint8_t clock_refreshed;                 /* base_clock was read after the 68k driver had its turn */
static uint32_t rca, cid[4], io_error, active_cmd;
static const char *phase;
static uint32_t retry_address;
static uint8_t bounce[SD_MAX_SECTORS * 512];
static uint8_t scratch[512];                  /* CMD6/MBR must never overwrite a staged write */
static uint32_t published_size, published_lba;
static uint32_t boot_start, boot_size, published_boot;   /* PPC_SD_BOOT: the FAT partition */
#define SD_SLICES 7                                      /* PPC_SD_SLICES: the 0x76 partitions after the first */
#define SD_OP(command) ((command) & 0xffffu)
#define SD_DISK(command) ((command) >> 16)
static uint32_t slice_start[SD_SLICES], slice_size[SD_SLICES], published_slice[SD_SLICES], published_slices;

/* Fixed version-1 ABI. One retained slot; no guest pointer may cross QUEUED. */
enum { IDLE, PREPARING, QUEUED, RUNNING, DONE, COLLECTED, CLOSED };
#ifndef SD_WAIT_US
#define SD_WAIT_US 600      /* us, the longest stay in a read of WAIT (port 0x44) */
#endif
static uint32_t sd_state, worker_ready, init_ready, async_used, sd_irq, epoch = 1;
static uint32_t request_id, done_id, result, last_id;
static struct { uint32_t disk, lba, count, id, epoch; int write; } batch;
static uint8_t sd_copy_lock;
void BPPCSDIRQ(void);                          /* recomputes current cause under board_lock */
void BPPCSDClearLocked(void);                  /* SDResume already holds board_lock */
static void slot_lock(void)
{
    while (__atomic_test_and_set(&sd_copy_lock, __ATOMIC_ACQUIRE)) asm volatile("yield");
}
static void slot_unlock(void) { __atomic_clear(&sd_copy_lock, __ATOMIC_RELEASE); }
static uint32_t slot_state(void) { return __atomic_load_n(&sd_state, __ATOMIC_ACQUIRE); }
static void set_state(uint32_t state) { __atomic_store_n(&sd_state, state, __ATOMIC_RELEASE); }
static void wake_worker(void) { asm volatile("dsb ishst; sev" ::: "memory"); }
int SDIRQLevel(void) { return __atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE) == 3; }
#ifndef SD_TEST_POINT
#define SD_TEST_POINT(point)
#endif

/* The port runs on core 3; reset may arrive on core 0 or 2. CLOSED lasts until the next PPC release.
   BUSY covers even lazy initialization and guest copies. The MMIO lock never covers a polling wait:
   it lets a timed-out reset revoke controller access even if the port has not yet returned. */
enum { SD_USED = 1, SD_BUSY = 2, SD_WRITE = 4, SD_CLOSED = 8, SD_ABORT = 16, SD_QUIET = 32, SD_STUCK = 64, SD_RESET_REQUESTED = 128 };
static uint32_t sd_gate;
#define SD_DENIED (SD_CLOSED | SD_RESET_REQUESTED)
static uint8_t sd_mmio_lock;

static uint32_t gate(void) { return __atomic_load_n(&sd_gate, __ATOMIC_ACQUIRE); }
static void mmio_lock(void)
{
    while (__atomic_test_and_set(&sd_mmio_lock, __ATOMIC_ACQUIRE))
        asm volatile("yield");
}
static void mmio_unlock(void) { __atomic_clear(&sd_mmio_lock, __ATOMIC_RELEASE); }
static inline uint32_t rd(int reg)
{
    uint32_t value;
    mmio_lock();
    value = gate() & SD_ABORT ? 0 : rd32le(EMMC + reg);
    mmio_unlock();
    return value;
}
static inline void wr(int reg, uint32_t value)
{
    mmio_lock();
    if (!(gate() & SD_ABORT)) wr32le(EMMC + reg, value);
    mmio_unlock();
}

#ifdef SD_TEST
uint64_t now_us(void);                          /* tests/sd-host: time of the test */
#else
static uint64_t now_us(void)
{
    uint64_t count, freq;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(count));
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    return count / (freq / 1000000);
}
#endif

#if PPC_PERF
/* Test bench: where the time of a command goes, reads [0] and writes [1]: command, data, completion, whole command */
static uint32_t perf_us[2][4], perf_max[2], perf_n[2], perf_sectors[2];
static uint32_t async_us[7], async_max[7], async_n[7]; /* submit/preflight/copy/queue/card/collect/pickup */
static uint32_t pickup_slow[3];                 /* slow pickups: the guest's handler ran in time, ran late, never ran */
static uint64_t ack_at;
static uint32_t wake_seen, bridge_pc, bridge_msr;
uint64_t sd_vector_at;                           /* core 3 only: latest external exception entry, us */
static uint32_t wake_us[4], wake_max[4], wake_n[4], wake_slow[4]; /* bridge, ack, task, vector */
static uint32_t wait_n[2], wait_us[2];             /* completed, timed out */
/* Time marks of the driver (SD_TRACE_TIME: words 'ST' | stage 1..5): us between two marks in a row, by pair */
static uint32_t mark_hist[6][6][5], mark_us[6][6], mark_prev; static uint64_t mark_at;
#if SD_PORT_TIME
static uint32_t port_in[18][2][4], port_gap[18][2][4]; static uint64_t port_left;
#endif
static uint32_t slow_wake[3];                     /* last slow pickup: seen bits, bridge PC/MSR */
static uint32_t pickup_hist[5];                 /* <100 us, <300, <1000, <5000, longer */
static uint64_t queued_at, done_at;      /* pickup: from DONE to the RETIRE of the guest */
static void async_time(int point, uint64_t start)
{
    const uint32_t us = now_us() - start;
    async_us[point] += us; async_n[point]++;
    if (us > async_max[point]) async_max[point] = us;
}
static void wake_time(int point, uint64_t start, uint64_t end)
{
    const uint32_t us = end - start;
    wake_us[point] += us; wake_n[point]++;
    if (us >= 5000) wake_slow[point]++;
    if (us > wake_max[point]) wake_max[point] = us;
}

/* Core 3, with the PPC context already saved by PPCBridgeEvents. No guest reads. */
void SDWakeObserved(uint32_t pc, uint32_t msr)
{
    if (__atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE) != 3) return;
    slot_lock();
    if (slot_state() == DONE && !(wake_seen & 1)) {
        wake_seen |= 1; bridge_pc = pc; bridge_msr = msr;
        wake_time(0, done_at, now_us());
    }
    slot_unlock();
}

static uint32_t perf_hist[2][5];                /* successful commands, as for perf_n */

/* Diagnostic reads only: never wait for the worker or take ownership of the slot.
   These four atomic samples are not a transaction; repeat a dump to confirm a mismatch. */
void SDIRQSnapshot(uint32_t *out)
{
    out[0] = __atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE);
    out[1] = slot_state();
    out[2] = gate();
    out[3] = __atomic_load_n(&sd_copy_lock, __ATOMIC_ACQUIRE);
}

void SDPerf(void)
{
    uint32_t state = gate();
    /* Do not read/zero controller counters under a worker. Next idle dump collects them. */
    do { if (state & (SD_BUSY | SD_DENIED)) return; }
    while (!__atomic_compare_exchange_n(&sd_gate, &state, state | SD_BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    for (int w = 0; w < 2; w++) {
        if (perf_n[w])
            kprintf("[SD] time: %d %s, %d sectors, us each: command %d, data %d, completion %d, whole %d, longest %d; sectors 1/2-8/9-32/33-128/>128: %d/%d/%d/%d/%d\n",
                    perf_n[w], w ? "writes" : "reads", perf_sectors[w], perf_us[w][0] / perf_n[w], perf_us[w][1] / perf_n[w],
                    perf_us[w][2] / perf_n[w], perf_us[w][3] / perf_n[w], perf_max[w],
                    perf_hist[w][0], perf_hist[w][1], perf_hist[w][2], perf_hist[w][3], perf_hist[w][4]);
        for (int i = 0; i < 5; i++) perf_hist[w][i] = 0;
        perf_us[w][0] = perf_us[w][1] = perf_us[w][2] = perf_us[w][3] = perf_max[w] = perf_n[w] = perf_sectors[w] = 0;
    }
    for (int i = 0; i < 7; i++) {
        if (async_n[i]) kprintf("[SD] async us: %s n %d average %d longest %d\n",
            ((const char *[]) { "submit", "preflight", "copy", "queue", "card", "collect", "pickup" })[i],
            async_n[i], async_us[i] / async_n[i], async_max[i]);
        async_us[i] = async_n[i] = async_max[i] = 0;
    }
    if (pickup_hist[0] | pickup_hist[1] | pickup_hist[2] | pickup_hist[3] | pickup_hist[4])
        kprintf("[SD] async pickup <100/<300/<1000/<5000/longer us: %d/%d/%d/%d/%d\n", pickup_hist[0], pickup_hist[1], pickup_hist[2], pickup_hist[3], pickup_hist[4]);
    if (pickup_slow[0] | pickup_slow[1] | pickup_slow[2]) kprintf("[SD] async slow pickups: handler in time %d, late %d, never ran %d\n", pickup_slow[0], pickup_slow[1], pickup_slow[2]);
    for (int i = 0; i < 4; i++) {
        if (wake_n[i]) kprintf("[SD] wake us: %s n %d average %d longest %d slow %d\n",
            ((const char *[]) { "DONE->bridge", "DONE->ack", "ack->task", "DONE->vector" })[i],
            wake_n[i], wake_us[i] / wake_n[i], wake_max[i], wake_slow[i]);
        wake_n[i] = wake_us[i] = wake_max[i] = wake_slow[i] = 0;
    }
#if SD_PORT_TIME
    for (int i = 0; i < 18; i++) for (int w = 0; w < 2; w++) {
        uint32_t *c = port_in[i][w], *g = port_gap[i][w];
        if (c[0]) kprintf("[SD] port %02x %s: n %d, inside average %d longest %d over-1ms %d; before it average %d longest %d over-1ms %d\n",
            i * 4, w ? "write" : "read", c[0], c[1] / c[0], c[2], c[3], g[0] ? g[1] / g[0] : 0, g[2], g[3]);
        c[0] = c[1] = c[2] = c[3] = g[0] = g[1] = g[2] = g[3] = 0;
    }
#endif
    for (int i = 1; i < 6; i++) for (int j = 1; j < 6; j++) {
        uint32_t *h = mark_hist[i][j], n = h[0] + h[1] + h[2] + h[3] + h[4];
        if (n) kprintf("[SD] marks %d->%d: n %d average %d us, <100/<300/<1000/<5000/longer: %d/%d/%d/%d/%d\n",
            i, j, n, mark_us[i][j] / n, h[0], h[1], h[2], h[3], h[4]);
        h[0] = h[1] = h[2] = h[3] = h[4] = mark_us[i][j] = 0;
    }
    if (wait_n[0] | wait_n[1]) kprintf("[SD] WAIT: completed %d us %d, timed out %d us %d\n",
        wait_n[0], wait_us[0], wait_n[1], wait_us[1]);
    if (pickup_slow[0] | pickup_slow[1] | pickup_slow[2])
        kprintf("[SD] last slow wake: seen %x bridge PC %08x MSR %08x\n", slow_wake[0], slow_wake[1], slow_wake[2]);
    wait_n[0] = wait_n[1] = wait_us[0] = wait_us[1] = 0;
    pickup_slow[0] = pickup_slow[1] = pickup_slow[2] = 0;
    for (int i = 0; i < 5; i++) pickup_hist[i] = 0;
    __atomic_fetch_and(&sd_gate, ~SD_BUSY, __ATOMIC_RELEASE);
}
#define PERF(x) x
#else
#define PERF(x)
#endif

static void delay_us(uint64_t us)
{
    const uint64_t end = now_us() + us;
    while (now_us() < end && !(gate() & SD_ABORT))
        asm volatile("yield");
}

/* Wait until (register & mask) is non-zero (or zero, if !set). 0 on timeout */
static int wait(int reg, uint32_t mask, int set, uint64_t timeout_us)
{
    const uint64_t end = now_us() + timeout_us;

    do {
        if (gate() & SD_ABORT) return 0;
        if (!!(rd(reg) & mask) == !!set) return 1;
    } while (now_us() <= end);
    return 0;
}

/* Record the first failure before acknowledging interrupts or resetting the controller. */
static int failure(uint32_t error)
{
    if (gate() & SD_ABORT) { io_error = ST_IO; return 0; }
    if (probing && error == ST_TIMEOUT && !io_error) { io_error = error; return 0; }   /* no answer: maybe eMMC */
    if (!io_error) {
        kprintf("[SD] fail cmd %d %s resp %08x status %08x interrupt %08x error %d\n",
                active_cmd, phase, rd(RESP0), rd(STATUS), rd(INTERRUPT), error);
        io_error = error;
    }
    return 0;
}

/* Wait for one of the interrupt bits. The caller acknowledges successful completion. */
static int event(uint32_t bit, uint64_t timeout_us)
{
    if (!wait(INTERRUPT, bit | INT_ERROR, 1, timeout_us))
        return failure(ST_TIMEOUT);
    if (rd(INTERRUPT) & INT_ERROR) {
        const uint32_t errors = rd(INTERRUPT);
        if (high_speed && (errors & (7u << 20))) /* data timeout, CRC or end bit; not command errors */
            high_speed_failed = 1;
#if SD_READ_RECOVERY
        if ((active_cmd == 17 || active_cmd == 18) && (errors & (1u << 17)))
            reduce_read_clock();                 /* host detected a response CRC error */
        if (active_cmd == 18 && bit == INT_DATA_DONE && (errors & (1u << 24))) {
            read_stop_failed = 1;                /* automatic CMD12 at end of a read */
            reduce_read_clock();
        }
#endif
        return failure(errors & ((1u << 16) | (1u << 20)) ? ST_TIMEOUT : ST_IO);
    }
    return 1;
}

static uint64_t remaining(uint64_t end, uint64_t limit)
{
    const uint64_t now = now_us();
    return now >= end ? 0 : (end - now < limit ? end - now : limit);
}

static int command_until(uint32_t cmd, uint32_t arg, uint64_t end)
{
    const int data = (cmd & 0x00200000) || (cmd & 0x00030000) == 0x00030000;
    uint32_t response;

    active_cmd = cmd >> 24;
    phase = "inhibit";
    /* Closure permits only completion/status and cleanup of the already accepted transfer. */
    if ((gate() & SD_DENIED) && active_cmd != 12 && active_cmd != 13)
        return failure(ST_IO);
    /* CMD12 is an abort: DAT inhibit is expected for an unfinished multi-block transfer. */
    if (!wait(STATUS, data && active_cmd != 12 ? 3 : 1, 0, remaining(end, 1000000)))
        return failure(ST_TIMEOUT);
    wr(INTERRUPT, 0xffffffff);
    mmio_lock();
    if ((gate() & SD_ABORT) || ((gate() & SD_DENIED) && active_cmd != 12 && active_cmd != 13)) {
        mmio_unlock();
        return failure(ST_IO);
    }
    wr32le(EMMC + ARG1, arg);
    if ((cmd & 0x00200020) == 0x00200020) multi_active = 1;
    wr32le(EMMC + CMDTM, cmd);
    mmio_unlock();
    phase = "response";
    if (!event(INT_CMD_DONE, remaining(end, 1000000)))
        return 0;
    response = rd(RESP0);
    if (active_cmd == 3 && !mmc) {             /* R6: RCA and the three low status error bits */
        if ((response & 0xe000) || !(response & 0xffff0000))
            return failure(ST_CARD);
    }
    else if (active_cmd == 8 && !(cmd & 0x00200000)) { /* R7: voltage and check pattern; with data it is eMMC EXT_CSD */
        if ((response & 0xfff) != (arg & 0xfff))
            return failure(ST_CARD);
    }
    else if ((cmd & 0x001a0000) == R1) {        /* R1/R1b, never R2 or R3 */
        /* Optional CMD6 (not ACMD6): ILLEGAL_COMMAND alone means unsupported, no data follows. */
        if (active_cmd == 6 && (cmd & 0x00200000) && (response & R1_ERRORS) == (1u << 22)) {
            wr(INTERRUPT, INT_CMD_DONE);
            return 0;
        }
#if SD_READ_RECOVERY
        /* R1 COM_CRC_ERROR is reported by the card, possibly with
           INT_CMD_DONE alone. Do not mask it or accept the buffer. */
        if ((active_cmd == 17 || active_cmd == 18) && (response & R1_ERRORS) == (1u << 23))
            reduce_read_clock();
#endif
        if (response & R1_ERRORS)
            return failure(response & R1_WP ? ST_PROTECTED : ST_CARD);
    }
    wr(INTERRUPT, INT_CMD_DONE);
    if ((cmd & 0x00230000) == 0x00030000) {      /* busy after the response, no data */
        phase = "busy";
        if (!event(INT_DATA_DONE, remaining(end, 2000000)))
            return 0;
        wr(INTERRUPT, INT_DATA_DONE);
    }
    return 1;
}

static int command(uint32_t cmd, uint32_t arg)
{
    return command_until(cmd, arg, now_us() + 4000000);
}

static int card_ready_until(uint64_t end)
{
    do {
        if (!command_until(CMD(13, R1), rca, end))
            return 0;
        if ((rd(RESP0) & 0x1f00) == R1_READY_TRAN)
            return 1;
        delay_us(remaining(end, 1000));
    } while (now_us() < end);
    phase = "ready";
    return failure(ST_TIMEOUT);
}

static int card_ready(void) { return card_ready_until(now_us() + CARD_READY_US); }

static int set_clock(uint32_t hz)
{
    uint32_t div = base_clock <= hz ? 0 : (base_clock + 2 * hz - 1) / (2 * hz);
    uint32_t c1;

    if (div > 0x3ff) div = 0x3ff;
    c1 = 0x000e0000 | ((div & 0xff) << 8) | ((div >> 8) << 6) | 1;
    wr(CONTROL1, c1);
    phase = "clock";
    if (!wait(CONTROL1, 2, 1, 100000))
        return failure(ST_TIMEOUT);
    wr(CONTROL1, c1 | 4);
    delay_us(2000);
    return 1;
}

/* Shared PIO path: sectors and the 64-byte CMD6 status. block_size is a multiple of four. */
static int transfer_data(uint32_t cmd, uint32_t arg, uint32_t count, uint32_t block_size, uint8_t *buffer, int write)
{
    /* Shared data budget, not count * 2 seconds: 2s + 10ms per sector beyond eight.
       Each block still has a 2s cap; final completion gets 5s + the same allowance.
       At 256: <= 13.96s of polling per read, <= 17.96s + CARD_READY_US per write
       including CMD55/ACMD23 (16.4s at 128 with the default 1s CMD13 limit).
       CPU copying/PIO and recovery/reinitialization are additional; a read replay
       can consume the read budget again. These are failure ceilings, not latency targets. */
    const uint64_t extra_us = count > 8 ? (uint64_t)(count - 8) * 10000 : 0;
    uint64_t data_end;

    PERF(const uint64_t t0 = now_us(); uint64_t t1;)

    multi_active = 0;
#if SD_PRE_ERASE
    if (write && count > 1 && !mmc) {
        if (!command(CMD(55, R1), rca))
            return 0;
        if (!(rd(RESP0) & (1u << 5)))           /* APP_CMD: never send ordinary SET_BLOCK_COUNT */
            return failure(ST_CARD);
        if (!command(CMD(23, R1), count))
            return 0;
    }
#endif
    wr(BLKSIZECNT, (count << 16) | block_size);
    if (!command(cmd, arg))
        return 0;
    PERF(t1 = now_us(); perf_us[!!write][0] += t1 - t0;)
    data_end = now_us() + 2000000 + extra_us;
    for (uint32_t n = 0; n < count; n++)
    {
        phase = "block";
        if (!event(write ? INT_WRITE_RDY : INT_READ_RDY, remaining(data_end, 2000000)))
            return 0;
        wr(INTERRUPT, write ? INT_WRITE_RDY : INT_READ_RDY);
        /* One short critical section per block, not one atomic lock per PIO word. */
        mmio_lock();
        if (gate() & SD_ABORT) { mmio_unlock(); return failure(ST_IO); }
        for (uint32_t i = 0; i < block_size; i += 4, buffer += 4)
        {
            if (write)
                wr32le(EMMC + DATA, buffer[0] | (buffer[1] << 8) | (buffer[2] << 16) | ((uint32_t)buffer[3] << 24));
            else {
                const uint32_t v = rd32le(EMMC + DATA);
                buffer[0] = v; buffer[1] = v >> 8; buffer[2] = v >> 16; buffer[3] = v >> 24;
            }
        }
        mmio_unlock();
    }
    PERF(perf_us[!!write][1] += now_us() - t1; t1 = now_us();)
    phase = "data-done";
    if (!event(INT_DATA_DONE, 5000000 + extra_us))
        return 0;
    wr(INTERRUPT, INT_DATA_DONE);
    multi_active = 0;
    if (write && !card_ready())
        return 0;
    PERF(perf_us[!!write][2] += now_us() - t1;)
    return 1;
}

/* Sectors [lba, lba + count) of the card to or from the buffer */
static int transfer(uint32_t lba, uint32_t count, uint8_t *buffer, int write)
{
    const uint32_t cmd = write ? (count > 1 ? CMD(25, WRITEN) : CMD(24, WRITE1)) : (count > 1 ? CMD(18, READN) : CMD(17, READ1));
    return transfer_data(cmd, block_addressed ? lba : lba * 512, count, 512, buffer, write);
}

static int select_high_speed(void)
{
#if SD_READ_RECOVERY
    if (slow_read_clock) {
        kprintf("[SD] read recovery: 12.5 MHz ceiling until reset\n");
        return 1;
    }
#endif
    if (!SD_HIGH_SPEED || high_speed_failed) {
        if (high_speed_failed && !fallback_reported) {
            kprintf("[SD] high speed: fell back to 25 MHz until reset\n");
            fallback_reported = 1;
        }
        else kprintf("[SD] high speed: disabled\n");
        return 1;
    }
    /* CMD6 probes support directly; SCR is not needed. Keep both data phases at 25MHz. */
    if (!transfer_data(CMD(6, READ1), 0x00fffff1, 1, 64, scratch, 0))
        goto no_status;
    if (!(scratch[13] & 2))
        goto unsupported;
    if (!transfer_data(CMD(6, READ1), 0x80fffff1, 1, 64, scratch, 0))
        goto no_status;
    if ((scratch[16] & 15) != 1)
        goto unsupported;
    /* fixed 10ms settling at 25MHz (at least eight clocks); validate slower cards on hardware. */
    delay_us(10000);
    wr(CONTROL0, rd(CONTROL0) | 4);             /* card confirmed before host High Speed Enable */
    if (!set_clock(SD_HS_HZ))
        return 0;                             /* card switched: host failure is not unsupported mode */
    high_speed = 1;
    kprintf("[SD] high speed: %d MHz\n", SD_HS_HZ / 1000000);
    return 1;

no_status:
    if (io_error)
        return 0;
    /* An illegal CMD6 has no data phase; release the host's expected transfer before sector I/O. */
    phase = "switch-reset";
    wr(CONTROL1, rd(CONTROL1) | RESET_LINES);
    if (!wait(CONTROL1, RESET_LINES, 0, 100000))
        return failure(ST_TIMEOUT);
    wr(INTERRUPT, 0xffffffff);
unsupported:
    kprintf("[SD] high speed: not supported by the card\n");
    return 1;
}

static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

/* Bring the card up, but never replace a drive already bound to this PPC session. */
static int card_init_once(void)
{
    uint32_t ocr = 0, card_sectors, r1, r2, r3, start = 0, sectors = 0;
    uint32_t more_start[SD_SLICES] = { 0 }, more_size[SD_SLICES] = { 0 }, more = 0;
    uint64_t capacity;

    if (gate() & SD_DENIED) return failure(ST_IO);
    tried = 1;
    high_speed = 0;
    active_cmd = 0;
    phase = "reset";
    wr(CONTROL1, 1 << 24);
    if (!wait(CONTROL1, 1 << 24, 0, 100000))
        return failure(ST_TIMEOUT);
    wr(CONTROL0, 0x0f00);                       /* power on, 3.3V; clear width and host HS before CMD0 */
    wr(IRPT_EN, 0);
    wr(IRPT_MASK, 0xffffffff);
    /* brcm-emmc.device may retune EMMC2 between SDInit and the PPC
       takeover. CAPS and the startup mailbox sample can both still
       say 100 MHz. Refresh before CMD0, including on reinitialization. */
#ifdef BCM2712
    uint32_t rate = PI5_SD_CLOCK;               /* fixed source on the Pi 5, as in SDInit */
#else
    uint32_t rate = get_clock_rate(12);
#endif
    if (gate() & SD_DENIED) return failure(ST_IO);
    /* The mailbox can be busy (V3D, USB start-up). A rate read at an earlier takeover of this session
       is still right; the start-up sample is not, so without one the card stays down this time. */
    /* The firmware reports the PLL's real rate, not a round number: 250000496 Hz on one Pi 4 Model B.
       The bounds only catch a failed mailbox call; the divider copes with any rate inside them. */
    const int rate_ok = rate >= 10000000 && rate <= 300000000;
    if (!rate_ok && clock_refreshed) rate = base_clock;
    else if (!rate_ok)
        return failure(ST_IO);
    if (rate != base_clock)
        kprintf("[SD] EMMC2 clock at takeover %d Hz (was %d)\n", rate, base_clock);
    base_clock = rate;
    clock_refreshed = 1;
    if (!set_clock(400000))
        return 0;
    delay_us(5000);

    /* require CMD8; pre-2.0 SD cards are not supported by this path. */
    /* A drive already bound as an SD card stays one: its silent CMD8 is a failure, as before. */
    probing = !drive_size || mmc;
    mmc = 0;
    if (!command(CMD(0, R_NONE), 0)) {
        probing = 0;
        return 0;
    }
    r1 = command(CMD(8, R1), 0x1aa);
    r2 = probing;
    probing = 0;
    if (!r1) {
        /* No answer to CMD8: the eMMC of a Compute Module (no card slot there), or nothing at all.
           Any other CMD8 failure stays an SD failure. */
        if (!r2 || io_error != ST_TIMEOUT || (gate() & SD_DENIED))
            return 0;
        phase = "probe-reset";
        wr(CONTROL1, rd(CONTROL1) | (1u << 25));
        if (!wait(CONTROL1, 1u << 25, 0, 100000)) {
            io_error = 0;
            return failure(ST_TIMEOUT);
        }
        wr(INTERRUPT, 0xffffffff);
        io_error = 0;
        mmc = 1;
        if (!command(CMD(0, R_NONE), 0))
            return 0;
    }
    for (int i = 0; i < 200 && !(ocr & 0x80000000); i++)
    {
        if (i) delay_us(10000);
        if (mmc ? !command(CMD(1, R3), 0x40ff8000)
                : !command(CMD(55, R1), 0) || !command(CMD(41, R3), 0x40ff8000))
            return 0;
        ocr = rd(RESP0);                        /* R3: OCR, not card status */
    }
    if (!(ocr & 0x80000000)) {
        phase = "ocr";
        return failure(ST_TIMEOUT);
    }
    block_addressed = !!(ocr & 0x40000000);

    if (!command(CMD(2, R2), 0))
        return 0;
    for (int i = 0; i < 4; i++) {
        if (drive_size && cid[i] != rd(RESP0 + 4 * i)) {
            phase = "cid-changed";
            return failure(ST_CARD);
        }
        if (!drive_size) cid[i] = rd(RESP0 + 4 * i);
    }
    if (!command(CMD(3, R1), mmc ? 0x00010000 : 0))   /* eMMC: the host gives the address */
        return 0;
    rca = mmc ? 0x00010000 : rd(RESP0) & 0xffff0000;
    if (!command(CMD(9, R2), rca))
        return 0;
    /* CSD, as the controller leaves it: without the CRC, bit 8 of the register at bit 0 of RESP0 */
    r1 = rd(RESP0 + 4); r2 = rd(RESP0 + 8); r3 = rd(RESP0 + 12);
    switch (mmc ? 0 : (r3 >> 22) & 3) {       /* eMMC: the old formula, or EXT_CSD below */
        case 0:
            capacity = (uint64_t)((((r2 & 3) << 10) | (r1 >> 22)) + 1)
                       << (((r1 >> 7) & 7) + 2 + ((r2 >> 8) & 15));
            capacity >>= 9;
            break;
        case 1: capacity = (uint64_t)(((r1 >> 8) & 0x3fffff) + 1) << 10; break;
        default:
            phase = "csd-version";
            return failure(ST_CARD);
    }
    if (!command(CMD(7, R1B), rca))
        return 0;
    if (mmc) {
        /* SWITCH: EXT_CSD byte 183 (BUS_WIDTH) = 1, four data lines. SWITCH_ERROR shows in the status after. */
        if (!command(CMD(6, R1B), 0x03b70100) || !card_ready())
            return 0;
        if (rd(RESP0) & (1u << 7)) {
            phase = "mmc-width";
            return failure(ST_CARD);
        }
    }
    else if (!command(CMD(55, R1), rca) || !command(CMD(6, R1), 2))
        return 0;
    wr(CONTROL0, rd(CONTROL0) | 2);             /* four data lines, after ACMD6 or SWITCH accepted */
#if SD_READ_RECOVERY
    if (!set_clock(slow_read_clock ? 12500000 : 25000000))
#else
    if (!set_clock(25000000))
#endif
        return 0;
    if (!block_addressed && !command(CMD(16, R1), 512))
        return 0;
    if (mmc && block_addressed) {               /* above 2 GB the size is SEC_COUNT of EXT_CSD */
        if (!transfer_data(CMD(8, READ1), 0, 1, 512, scratch, 0))
            return 0;
        capacity = le32(scratch + 212);
    }
    /* the port has a 32-bit sector count; reject capacities it cannot represent. */
    if (!capacity || capacity > 0xffffffffu || (!block_addressed && capacity > 0x800000u)) {
        phase = "csd-capacity";
        return failure(ST_CARD);
    }
    card_sectors = capacity;

    /* eMMC stays at 25 MHz: its high speed switch is another command, not tried on hardware yet. */
    if (mmc) kprintf("[SD] eMMC: 25 MHz, four data lines\n");
    else if (!select_high_speed())
        return 0;
    if (!transfer(0, 1, scratch, 0))
        return 0;
    if (scratch[510] == 0x55 && scratch[511] == 0xaa)
    {
        for (const uint8_t *p = scratch + 0x1be; p < scratch + 0x1fe; p += 16)
            if (p[4] == 0x76 && le32(p + 12) && le32(p + 8) < card_sectors && le32(p + 12) <= card_sectors - le32(p + 8)) {
                if (!sectors) {
                    start = le32(p + 8);
                    sectors = le32(p + 12);
                }
#if PPC_SD_SLICES
                else if (more < SD_SLICES) {
                    more_start[more] = le32(p + 8);
                    more_size[more++] = le32(p + 12);
                }
#endif
            }
#if PPC_SD_BOOT
        boot_start = boot_size = 0;
        for (const uint8_t *p = scratch + 0x1be; p < scratch + 0x1fe && !boot_size; p += 16)
            if ((p[4] == 0x0b || p[4] == 0x0c || p[4] == 0x0e || p[4] == 0x06) && le32(p + 8)
                && le32(p + 8) < card_sectors && le32(p + 12) <= card_sectors - le32(p + 8) && le32(p + 12) < 0x80000000u) {
                boot_start = le32(p + 8);
                boot_size = le32(p + 12);
            }
#endif
    }
    else if (whole_card)
        sectors = card_sectors;
    if (drive_size && (drive_start != start || drive_size != sectors || published_slices != more)) {
        phase = "slice-changed";
        return failure(ST_CARD);
    }
    for (uint32_t i = 0; drive_size && i < more; i++)
        if (slice_start[i] != more_start[i] || slice_size[i] != more_size[i]) {
            phase = "slice-changed";
            return failure(ST_CARD);
        }
    drive_start = start;
    drive_size = sectors;
    for (uint32_t i = 0; i < SD_SLICES; i++) {
        slice_start[i] = more_start[i];
        slice_size[i] = more_size[i];
        __atomic_store_n(&published_slice[i], more_size[i], __ATOMIC_RELEASE);
    }
    __atomic_store_n(&published_slices, more, __ATOMIC_RELEASE);
    __atomic_store_n(&published_size, sectors, __ATOMIC_RELEASE);
    __atomic_store_n(&published_boot, boot_size, __ATOMIC_RELEASE);
    kprintf("[SD] card of %d MB, %s; drive for the PPC: start %d, sectors %d\n", card_sectors >> 11,
            block_addressed ? "block addressed" : "byte addressed", drive_start, drive_size);
    for (uint32_t i = 0; i < more; i++)
        kprintf("[SD] drive %d for the PPC: start %d, sectors %d\n", i + 1, slice_start[i], slice_size[i]);
    if (boot_size) kprintf("[SD] boot partition for the PPC: start %d, sectors %d\n", boot_start, boot_size);
    return drive_size != 0;
}

/* Some cards (or their contacts) do not take the 50 MHz clock: the first sector read after the switch
   fails with a data CRC/timeout. select_high_speed() then stays at 25 MHz; bring the card up once more. */
static int card_init(void)
{
#if SD_READ_RECOVERY
    const int was_slow = slow_read_clock;
    if (card_init_once()) return 1;
    if (!was_slow && slow_read_clock && !(gate() & SD_DENIED)) {
        io_error = 0;
        return card_init_once();
    }
#else
    if (card_init_once()) return 1;
#endif
    /* Only a bring-up that switched to 50 MHz and then lost data: never doubles a failed recovery. */
    if (!high_speed || !high_speed_failed || (gate() & SD_DENIED)) return 0;
    io_error = 0;
    return card_init_once();
}

static int recover(void)
{
    int stopped = 1;

    if (gate() & SD_DENIED) return failure(ST_IO);
    io_error = 0;
    if (multi_active)
        stopped = command(CMD(12, R1B | 0x00c00000), 0); /* SDHCI abort command */
#if SD_READ_RECOVERY
    /* The controller may already have stopped CMD18. Only on the exact
       Auto-CMD12 + manual stop timeout sequence for a completed read
       allow CMD13 to prove READY/TRAN after a successful line reset.
       A failed CMD13, CID or partition check still closes the port. */
    if (!stopped && read_stop_failed && active_cmd == 12 && io_error == ST_TIMEOUT) {
        stopped = 1;
        io_error = 0;
    }
    read_stop_failed = 0;
#endif
    phase = "line-reset";
    wr(CONTROL1, rd(CONTROL1) | RESET_LINES);
    if (!wait(CONTROL1, RESET_LINES, 0, 100000))
        stopped = failure(ST_TIMEOUT);
    if (!stopped || !card_ready() || !card_init()) {
        latched = 1;
        return 0;
    }
    multi_active = pending = 0;
    return 1;
}

/* Configuration before first use. Does not change a drive already bound to the PPC. */
void SDWholeCard(int allow) { whole_card = !!allow; }

/* Software only. Caller owns the closed, idle port (or is doing the boot selftest). */
void SDReset(void)
{
    tried = pending = latched = multi_active = 0;
    high_speed = high_speed_failed = fallback_reported = 0;
#if SD_READ_RECOVERY
    slow_read_clock = read_stop_failed = 0;
#endif
    drive_start = drive_size = rca = io_error = 0;
    boot_start = boot_size = 0;
    __atomic_store_n(&published_boot, 0, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < SD_SLICES; i++) {
        slice_start[i] = slice_size[i] = 0;
        __atomic_store_n(&published_slice[i], 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&published_slices, 0, __ATOMIC_RELEASE);
    reg_lba = reg_count = reg_buffer = retry_address = 0;
    __atomic_store_n(&published_lba, 0, __ATOMIC_RELEASE);
    status = ST_ABSENT;
    __atomic_store_n(&published_size, 0, __ATOMIC_RELEASE);
}

/* Core 0/2, outside board_lock. No SD use in this session: exactly one flag read, no MMIO.
   A second reset caller joins the same closure. PPC release cannot reopen it before QUIET.
   the MMIO critical section is at most one 512-byte PIO block; a hardware-stalled
   ARM core inside that section requires a full Pi reset, not a software controller handoff. */
void SDQuiesce(void)
{
    uint32_t state = gate();
    uint64_t end, cleanup_end;
    int forced = 0, reported = 0, cleaned = 0, writing;

    if (!(state & SD_USED)) return;
    SD_TEST_POINT(7);
    slot_lock();
    mmio_lock();
    state = __atomic_fetch_or(&sd_gate, SD_CLOSED, __ATOMIC_ACQ_REL);
    mmio_unlock();
    uint32_t queued = QUEUED;
    if (__atomic_compare_exchange_n(&sd_state, &queued, CLOSED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        __atomic_fetch_and(&sd_gate, ~(SD_BUSY | SD_WRITE), __ATOMIC_RELEASE);
    set_state(CLOSED);
    __atomic_store_n(&sd_irq, 0, __ATOMIC_RELEASE);
    done_id = 0;
    slot_unlock();
    BPPCSDIRQ();
    wake_worker();
    if (state & SD_CLOSED) {
        while ((gate() & (SD_CLOSED | SD_QUIET)) == SD_CLOSED) asm volatile("yield");
        return;
    }
    writing = !!(state & SD_WRITE);
    end = now_us() + SD_RESET_WAIT_US;
    while ((gate() & SD_BUSY) && now_us() < end) asm volatile("yield");
    cleanup_end = now_us() + SD_RESET_CLEANUP_US;
    if (gate() & SD_BUSY) {
        forced = reported = 1;
        kprintf(writing ? "[SD] reset: forced, write of unknown outcome\n" : "[SD] reset: forced, read\n");
        __atomic_fetch_or(&sd_gate, SD_ABORT, __ATOMIC_ACQ_REL);
        /* Reserve time for the line reset even if the PPC core does not acknowledge cancellation. */
        while ((gate() & SD_BUSY) && remaining(cleanup_end, SD_RESET_CLEANUP_US) > 100000)
            asm volatile("yield");
    }
    if (!(gate() & SD_BUSY)) {
        /* Ownership acquired from the port's release: cleanup alone may now use the controller. */
        cleaned = 1;
        __atomic_fetch_and(&sd_gate, ~SD_ABORT, __ATOMIC_ACQ_REL);
        io_error = 0;
        if (multi_active && !command_until(CMD(12, R1B | 0x00c00000), 0,
                                          now_us() + remaining(cleanup_end, 250000)))
            forced = 1;
        phase = "reset-cleanup";
        wr(CONTROL1, rd(CONTROL1) | RESET_LINES);
        if (!wait(CONTROL1, RESET_LINES, 0, remaining(cleanup_end, 100000))) forced = 1;
        else if (rca && !card_ready_until(cleanup_end)) forced = 1;
        wr(INTERRUPT, 0xffffffff);
        SDReset();
    }
    if (forced) {
        if (!reported) kprintf(writing ? "[SD] reset: forced, write of unknown outcome\n" : "[SD] reset: forced, read\n");
        /* Revoke all late port MMIO before forcing the lines. Do not clear software under an active owner. */
        __atomic_fetch_or(&sd_gate, SD_ABORT, __ATOMIC_ACQ_REL);
        mmio_lock();
        wr32le(EMMC + CONTROL1, rd32le(EMMC + CONTROL1) | RESET_LINES);
        mmio_unlock();
        while ((rd32le(EMMC + CONTROL1) & RESET_LINES) && now_us() < cleanup_end)
            asm volatile("yield");
        /* An owner which has not returned cannot supply multi_active safely. Abort any outstanding
           card transfer, even with DAT inhibit, using the now exclusively owned controller.
           Use the cleanup decision above: the owner can release BUSY at any point in this branch. */
        if (!cleaned && !(rd32le(EMMC + CONTROL1) & RESET_LINES)
            && !(rd32le(EMMC + STATUS) & 1) && now_us() < cleanup_end) {
            const uint64_t stop_end = now_us() + remaining(cleanup_end, 50000);
            wr32le(EMMC + INTERRUPT, 0xffffffff);
            wr32le(EMMC + ARG1, 0);
            wr32le(EMMC + CMDTM, CMD(12, R1B | 0x00c00000));
            while (!(rd32le(EMMC + INTERRUPT) & (INT_DATA_DONE | INT_ERROR)) && now_us() < stop_end)
                asm volatile("yield");
            wr32le(EMMC + CONTROL1, rd32le(EMMC + CONTROL1) | RESET_LINES);
        }
        while ((rd32le(EMMC + CONTROL1) & RESET_LINES) && now_us() < cleanup_end)
            asm volatile("yield");
        wr32le(EMMC + INTERRUPT, 0xffffffff);
    }
    if ((rd32le(EMMC + CONTROL1) & RESET_LINES) || (rd32le(EMMC + STATUS) & 3)) {
        /* a controller which refuses line reset stays closed until a full Pi reset. */
        __atomic_fetch_or(&sd_gate, SD_STUCK, __ATOMIC_RELEASE);
        kprintf("[SD] reset: controller not idle; port closed until Pi reset\n");
    }
    __atomic_fetch_or(&sd_gate, SD_QUIET, __ATOMIC_RELEASE);
}

/* Called at PPC release, under board_lock: no waits and no controller accesses. If an unresponsive
   old owner still exists, fail closed; a later PPC reset/release can reopen after it has returned. */
void SDResume(void)
{
    uint32_t state = gate();
    if (!(state & SD_CLOSED) || !(state & SD_QUIET) || (state & (SD_BUSY | SD_STUCK))) return;
    slot_lock();
    SDReset();
    request_id = done_id = last_id = result = 0;
    __atomic_store_n(&async_used, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&sd_irq, 0, __ATOMIC_RELEASE);
    set_state(IDLE);
    __atomic_store_n(&sd_gate, 0, __ATOMIC_RELEASE);
    slot_unlock();
    BPPCSDClearLocked();
}

/*
    On the boot CPU: things which need the mailbox of the firmware. The card itself is brought up at the first write
    of the PPC, the 68k uses the controller until then. selftest (/emu68/sd-selftest, test bench): do it now, read
    the start of the drive, write its last sector back and print what came out.
*/
void SDInit(int selftest)
{
#ifdef BCM2712
    /* Same fixed source as /emu68/brcm-emmc in start.c. */
    base_clock = PI5_SD_CLOCK;
#else
    base_clock = get_clock_rate(12);
#endif
    kprintf("[SD] port for the PPC at 0x00f70000, controller clock %d Hz\n", base_clock);
    if (selftest)
    {
        uint8_t saved[512];
        uint32_t hash = 0x811c9dc5, count;
        int ok, restored;

        io_error = 0;
        card_init();
        if (!drive_size) {
            kprintf("[SD] selftest: no drive\n");
            __atomic_store_n(&init_ready, 1, __ATOMIC_RELEASE);
            return;
        }
        count = drive_size < 8 ? drive_size : 8;
        ok = transfer(drive_start, count, bounce, 0);
        for (uint32_t i = 0; i < count * 512; i++)
            hash = (hash ^ bounce[i]) * 0x01000193;
        ok = ok && transfer(drive_start + drive_size - 1, 1, bounce, 0);
        if (ok) {
            for (int i = 0; i < 512; i++) { saved[i] = bounce[i]; bounce[i] ^= 0x5a; }
            ok = transfer(drive_start + drive_size - 1, 1, bounce, 1)
                 && transfer(drive_start + drive_size - 1, 1, bounce + 512, 0);
            for (int i = 0; i < 512; i++) ok = ok && bounce[i] == bounce[512 + i];
            /* Restore from the untouched copy even when verification or the test write failed. */
            restored = !io_error || recover();
            if (restored) {
                io_error = 0;
                restored = transfer(drive_start + drive_size - 1, 1, saved, 1);
                if (restored) restored = transfer(drive_start + drive_size - 1, 1, bounce, 0);
                for (int i = 0; i < 512; i++) restored = restored && saved[i] == bounce[i];
            }
            if (!restored) {
                latched = 1;
                kprintf("[SD] selftest: restoration failed\n");
            }
            ok = ok && restored;
        }
        kprintf("[SD] selftest %s: %d sectors, first %d hash %08x\n", ok ? "PASS" : "FAIL", drive_size, count, hash);
        if (io_error) pending = 1;
        if (!pending && !latched) SDReset();
    }
    __atomic_store_n(&init_ready, 1, __ATOMIC_RELEASE);
    wake_worker();
}

#define SD_PAGES ((SD_MAX_SECTORS * 512 + 4095) / 4096 + 1)
static uint32_t preflight(uint32_t address, uint32_t count, int write, uint8_t **page)
{
    const uint32_t bytes = count * 512, first = 4096 - (address & 4095);
    if (!count || count > SD_MAX_SECTORS || bytes - 1 > 0xffffffffu - address) return ST_RANGE;
    for (uint32_t offset = 0, n = 0; offset < bytes; n++) {
        page[n] = PPCMMUHostAddress(address + offset, !write);
        if (!page[n]) { retry_address = address + offset; return ST_RETRY; }
        offset += n ? 4096 : first;
    }
    return ST_OK;
}

static void copy_pages(uint32_t address, uint32_t count, int write, uint8_t **page)
{
    const uint32_t bytes = count * 512, first = 4096 - (address & 4095);
    for (uint32_t offset = 0, n = 0; offset < bytes; n++) {
        uint32_t length = n ? 4096 : first;
        if (length > bytes - offset) length = bytes - offset;
        for (uint32_t i = 0; i < length; i++) {
            if (write) bounce[offset + i] = page[n][i];
            else page[n][i] = bounce[offset + i];
        }
        offset += length;
    }
}

/* PPC_SD_SLICES: how many further drives the card has, and the size of each (0 when none, or without the feature) */
static uint32_t slices_count(void)
{
    return PPC_SD_SLICES ? __atomic_load_n(&published_slices, __ATOMIC_ACQUIRE) : 0;
}
static uint32_t slice_sectors(uint32_t i)
{
    return PPC_SD_SLICES && i < SD_SLICES ? __atomic_load_n(&published_slice[i], __ATOMIC_ACQUIRE) : 0;
}

/* The sectors of the card for a guest request: a further disk, or the drive, or with bit 31 the boot partition.
   0: outside of it. */
static int card_sector(uint32_t disk, uint32_t lba, uint32_t count, uint32_t *first)
{
    uint32_t start = drive_start, size = drive_size;
    if (disk) {
        if (!PPC_SD_SLICES || disk > published_slices) return 0;
        start = slice_start[disk - 1]; size = slice_size[disk - 1];
    }
#if PPC_SD_BOOT
    else if (lba & 0x80000000u) { start = boot_start; size = boot_size; lba &= 0x7fffffffu; }
#endif
    if (!size || lba >= size || count > size - lba) return 0;
    *first = start + lba;
    return 1;
}

/* The same check against what was published to the other cores (0: not known yet, the controller owner decides) */
static int published_range(uint32_t disk, uint32_t lba, uint32_t count)
{
    uint32_t size = __atomic_load_n(&published_size, __ATOMIC_ACQUIRE);
    if (disk) {
        if (!PPC_SD_SLICES || disk > SD_SLICES) return 0;
        if (!size) return 1;
        size = slice_sectors(disk - 1);
        return size && lba < size && count <= size - lba;
    }
#if PPC_SD_BOOT
    if (lba & 0x80000000u) {
        if (!size) return 1;
        size = __atomic_load_n(&published_boot, __ATOMIC_ACQUIRE);
        lba &= 0x7fffffffu;
        return size && lba < size && count <= size - lba;
    }
#endif
    return !size || (lba < size && count <= size - lba);
}

/* Single controller owner, synchronous caller or core 1. No guest addresses here. */
static uint32_t execute(uint32_t disk, uint32_t lba, uint32_t count, int write)
{
    uint32_t first;
    if (latched) return io_error ? io_error : ST_IO;
    if (!tried) { io_error = 0; card_init(); }
    if (!drive_size) return io_error ? io_error : ST_ABSENT;
    if (!card_sector(disk, lba, count, &first)) return ST_RANGE;
#ifdef PPC_SD_BOOT_RO
    if (write && !disk && (lba & 0x80000000u)) return ST_RANGE;     /* test builds: the boot partition stays untouched */
#endif
    if (pending && !recover()) return io_error ? io_error : ST_IO;
    io_error = 0;
    if (!transfer(first, count, bounce, write)) {
        pending = 1;
        if (write) return io_error;             /* unknown write outcome: never replay it */
        if (!recover()) return io_error;
        if (!transfer(first, count, bounce, 0)) {
            pending = latched = 1;              /* one read replay, never a retry loop */
            return io_error;
        }
    }
    return gate() & SD_ABORT ? ST_IO : ST_OK;
}

static uint32_t run(uint32_t disk, int write)
{
    uint8_t *page[SD_PAGES];
    uint32_t r;
    if (latched) return io_error ? io_error : ST_IO;
    if (tried && !drive_size) return io_error ? io_error : ST_ABSENT;
    if (drive_size && !card_sector(disk, reg_lba, reg_count, &r)) return ST_RANGE;
    r = preflight(reg_buffer, reg_count, write, page);
    if (r != ST_OK) return r;
    if (write) copy_pages(reg_buffer, reg_count, 1, page);
    r = execute(disk, reg_lba, reg_count, write);
    if (r == ST_OK && !write) copy_pages(reg_buffer, reg_count, 0, page);
    return r;
}

/* Called under board_lock. Separate from CLOSED: core 0 still has to own quiescence. */
int SDCanResume(void)
{
    const uint32_t state = gate();
    return (state & SD_QUIET) && !(state & (SD_BUSY | SD_STUCK));
}

int SDRequestReset(void)
{
    if (!__atomic_load_n(&async_used, __ATOMIC_ACQUIRE)) return 0;
    __atomic_fetch_or(&sd_gate, SD_RESET_REQUESTED, __ATOMIC_ACQ_REL);
    return 1;
}

void SDWorkerReady(int enabled)
{
    if (SD_ASYNC && !enabled) kprintf("[SD] async PIO disabled: core 1 reserved for async-log\n");
    __atomic_store_n(&worker_ready, SD_ASYNC && enabled, __ATOMIC_RELEASE);
}

/* One claim per wake. Also used by the deterministic host worker thread. */
int SDWorkerStep(void)
{
    uint32_t r, queued = QUEUED;
    if (!__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE)
        || !__atomic_load_n(&init_ready, __ATOMIC_ACQUIRE)) return 0;
    /* Nothing queued: do not touch the slot lock. Core 1 wakes on every SEV of the system; taking and
       releasing the lock each time can starve the PPC core's test-and-set for good (A1200: boot stall). */
    if (slot_state() != QUEUED) return 0;
    slot_lock();
    if ((gate() & SD_DENIED)
        || !__atomic_compare_exchange_n(&sd_state, &queued, RUNNING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        slot_unlock(); return 0;
    }
    slot_unlock();
    PERF(async_time(3, queued_at); const uint64_t t0 = now_us();)
    r = execute(batch.disk, batch.lba, batch.count, batch.write);
    PERF(async_time(4, t0);)
    PERF(if (r == ST_OK) {
        const int w = batch.write; const uint32_t t = now_us() - t0;
        perf_hist[w][batch.count == 1 ? 0 : batch.count <= 8 ? 1 : batch.count <= 32 ? 2 : batch.count <= 128 ? 3 : 4]++;
        perf_us[w][3] += t; perf_n[w]++; perf_sectors[w] += batch.count;
        if (t > perf_max[w]) perf_max[w] = t;
    })
    slot_lock();
    if (!(gate() & SD_DENIED) && batch.epoch == __atomic_load_n(&epoch, __ATOMIC_ACQUIRE)) {
        result = r; done_id = batch.id;
        PERF(done_at = now_us();)
        set_state(DONE);
        __atomic_fetch_or(&sd_irq, 2, __ATOMIC_RELEASE);
    }
    __atomic_fetch_and(&sd_gate, ~(SD_BUSY | SD_WRITE), __ATOMIC_RELEASE);
    slot_unlock();
    SD_TEST_POINT(1);                           /* completion before board cause publication */
    BPPCSDIRQ();
    wake_worker();                            /* also wake core 0 after a delayed reset owner */
    return 1;
}

#ifndef SD_NUDGE_US
#define SD_NUDGE_US 400     /* us between repeated interrupts for a finished request nobody picked up; 0: never */
#endif
#ifndef SD_NUDGES
#define SD_NUDGES 50        /* then the vertical blank server of the driver is the safety net */
#endif
/* A1200, AmigaOS 4: in about 1 of 20 sleeps the PORTS handler signals the unit task in time, but the
   task runs only after the NEXT interrupt (vertical blank, up to 20 ms). Cause in the guest unknown. So a
   finished request whose interrupt was acknowledged and which still stands is interrupted again.
   Ceiling: an extra interrupt for every request picked up later than SD_NUDGE_US; find the scheduling gap
   instead if that shows. Core 1 only, after its own completion; ends as soon as the request is retired. */
void SDWorkerNudge(void)
{
    for (int i = 0; SD_NUDGE_US && i < SD_NUDGES; i++) {
        const uint64_t end = now_us() + SD_NUDGE_US;
        int raised = 0;
        while (now_us() < end) if (slot_state() != DONE) return;
        slot_lock();
        if (slot_state() == DONE && !(gate() & SD_DENIED) && __atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE) == 2) {
            __atomic_store_n(&sd_irq, 3, __ATOMIC_RELEASE); raised = 1;
        }
        slot_unlock();
        if (raised) BPPCSDIRQ();
    }
}

void SDWorker(void)
{
    SDWorkerReady(1);
    for (;;) {
        if (SDWorkerStep()) SDWorkerNudge();
        else asm volatile("wfe" ::: "memory");
    }
}

static uint32_t submit(uint32_t disk, int write)
{
    uint8_t *page[SD_PAGES];
    uint32_t r;
    PERF(const uint64_t t0 = now_us();)
    slot_lock();
    if (gate() & SD_DENIED) { slot_unlock(); return ST_IO; }
    if (slot_state() != IDLE || (gate() & SD_BUSY)) { slot_unlock(); return ST_BUSY; }
    if (!__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE)
        || !__atomic_load_n(&init_ready, __ATOMIC_ACQUIRE)) { slot_unlock(); return ST_RANGE; }
    if (!request_id || request_id > 0x7fffffffu
        || (request_id <= last_id && !(last_id == 0x7fffffffu && request_id == 1))) {
        slot_unlock(); return ST_RANGE;
    }
    __atomic_fetch_or(&sd_gate, SD_USED | SD_BUSY | (write ? SD_WRITE : 0), __ATOMIC_ACQ_REL);
    __atomic_store_n(&async_used, 1, __ATOMIC_RELEASE);
    set_state(PREPARING);
    batch.disk = disk; batch.lba = reg_lba; batch.count = reg_count; batch.id = request_id;
    batch.epoch = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE); batch.write = write;
    retry_address = 0;
    slot_unlock();
    PERF(const uint64_t t1 = now_us();)
    r = batch.count > 0xffffffffu - batch.lba
        || !published_range(batch.disk, batch.lba, batch.count)
        ? ST_RANGE : preflight(reg_buffer, batch.count, write, page);
    PERF(async_time(1, t1);)
    SD_TEST_POINT(2);                           /* preflight complete, no guest copy yet */
    slot_lock();
    if (gate() & SD_DENIED) r = ST_IO;
    if (r == ST_OK) {
        /* <=128 KiB under the copy lock. A physically stalled core needs Pi reset. */
        PERF(const uint64_t t2 = now_us();)
        SD_TEST_POINT(5);                       /* closure must wait for the complete staged copy */
        if (write) copy_pages(reg_buffer, batch.count, 1, page);
        PERF(async_time(2, t2);)
        __atomic_store_n(&async_used, 1, __ATOMIC_RELEASE);
        PERF(async_time(0, t0); queued_at = now_us(); wake_seen = 0; ack_at = sd_vector_at = 0; bridge_pc = bridge_msr = 0;)
        __atomic_add_fetch(&commands, 1, __ATOMIC_RELEASE);
        status = ST_ACCEPTED;                   /* worker never writes submission status */
        set_state(QUEUED);
    }
    else {
        if (!(gate() & SD_CLOSED)) set_state(IDLE);
        __atomic_fetch_and(&sd_gate, ~(SD_BUSY | SD_WRITE), __ATOMIC_RELEASE);
    }
    slot_unlock();
    if (r != ST_OK) return r;
    wake_worker();
    SD_TEST_POINT(3);                           /* worker may finish before submit returns */
    return ST_ACCEPTED;
}

static uint32_t collect(void)
{
    uint8_t *page[SD_PAGES];
    uint32_t r, address, count;
    PERF(const uint64_t t0 = now_us();)
    slot_lock();
    if (gate() & SD_DENIED) { slot_unlock(); return ST_IO; }
    if (slot_state() != DONE || batch.write || result != ST_OK) { slot_unlock(); return ST_RANGE; }
    __atomic_fetch_or(&sd_gate, SD_BUSY, __ATOMIC_ACQ_REL);
    address = reg_buffer; count = batch.count; retry_address = 0;
    slot_unlock();
    r = preflight(address, count, 0, page);
    SD_TEST_POINT(4);
    slot_lock();
    if (gate() & SD_DENIED) r = ST_IO;
    if (r == ST_OK) {
        SD_TEST_POINT(6);                       /* closure cannot hand off midway through this copy */
        copy_pages(address, count, 0, page);
        set_state(COLLECTED);
    }
    PERF(async_time(5, t0);)
    __atomic_fetch_and(&sd_gate, ~SD_BUSY, __ATOMIC_RELEASE);
    slot_unlock();
    return r;
}

static uint32_t guest_trace(uint32_t value)
{
    /* Numbers of the driver for the console: the first 200, and 600 records of its request trace
       (SD_TRACE_REQUESTS: a word 'SDR' | flags of the reply port, then up to four more words) */
    static int shown, records, words;
    static unsigned wake_records, wake_words;
#if PPC_PERF
    if ((value & 0xfffffff8u) == 0x53540000u && (value & 7) >= 1 && (value & 7) <= 5) {
        const uint64_t now = now_us(); const uint32_t us = (uint32_t)(now - mark_at), cur = value & 7;
        if (mark_prev) { mark_hist[mark_prev][cur][us < 100 ? 0 : us < 300 ? 1 : us < 1000 ? 2 : us < 5000 ? 3 : 4]++; mark_us[mark_prev][cur] += us; }
        mark_prev = cur; mark_at = now;
        return 0;
    }
#endif
    /* First-sleep driver diagnostics: marker plus three payload words.
       Independent quota: the first sleep can follow >200 ordinary traces. */
    if (wake_words || ((value & 0xffff0000u) == 0x53570000u && wake_records < 64)) {
        if (!wake_words) { wake_records++; wake_words = 4; }
        wake_words--;
        kprintf("[SD] guest: command %u\n", value);
        return 0;
    }
    if ((value & 0xffffff00) == 0x53445200 && records < 600) { records++; words = 5; }
    if (words) kprintf(--words == 4 ? "\n[SD] request: %08x" : " %08x", value);
    else if (shown++ < 200) kprintf("[SD] guest: command %d\n", value);
    return 0;
}

/* Access of the PPC to 0x00f70000-0x00f7ffff */
static uint32_t sd_port(uint32_t offset, int size, int write, uint32_t value)
{
    if (size != 4)
        return 0;
    /* Reads never touch the card. The guest writes its trace before querying capacity. */
    if (write && !tried && (offset & 0xfc) != 0x00
        && (offset & 0xfc) != 0x1c && (offset & 0xfc) != 0x20
        && (!__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE) || (offset & 0xfc) == 0x18)) {
        io_error = 0;
        card_init();
    }
    switch (offset & 0xfc)
    {
        case 0x00:
            if (write) {
                PERF(const uint64_t t0 = now_us();)

                retry_address = 0;
                status = SD_OP(value) == 1 || SD_OP(value) == 2 ? run(SD_DISK(value), SD_OP(value) == 2) : ST_RANGE;
                PERF(if (status == ST_OK) perf_hist[SD_OP(value) == 2][reg_count == 1 ? 0 : reg_count <= 8 ? 1
                     : reg_count <= 32 ? 2 : reg_count <= 128 ? 3 : 4]++;)
                PERF(if (status == ST_OK) { const uint32_t t = now_us() - t0; const int w = SD_OP(value) == 2; perf_us[w][3] += t;
                     perf_n[w]++; perf_sectors[w] += reg_count; if (t > perf_max[w]) perf_max[w] = t; })
                /* The first ones and a sign of life now and then, on the console */
                if (commands < 8 || !(commands & 0xfff) || (status != ST_OK && status != ST_RETRY))
                    kprintf("[SD] #%d %s sector %d count %d buffer %08x: status %d\n", commands,
                            SD_OP(value) == 2 ? "write" : "read", reg_lba, reg_count, reg_buffer, status);
                __atomic_add_fetch(&commands, 1, __ATOMIC_RELEASE);
            }
            return status;
        case 0x04:
            if (write) { reg_lba = value; __atomic_store_n(&published_lba, value, __ATOMIC_RELEASE); }
            return reg_lba;
        case 0x08: if (write) reg_count = value; return reg_count;
        case 0x0c: if (write) reg_buffer = value; return reg_buffer;
        case 0x10: return __atomic_load_n(&published_size, __ATOMIC_ACQUIRE);
        case 0x14: return 0x41505344;
        case 0x1c: return SD_MAX_SECTORS;
        case 0x20: return retry_address;
        case 0x18: return write ? guest_trace(value) : 0;
        case 0x48: return PPC_SD_BOOT ? __atomic_load_n(&published_boot, __ATOMIC_ACQUIRE) : 0;
        case 0x4c: return slices_count();
        case 0x50: case 0x54: case 0x58: case 0x5c: case 0x60: case 0x64: case 0x68:
            return slice_sectors((offset - 0x50) >> 2);
    }
    return 0;
}

static uint32_t legacy_port(uint32_t offset, int size, int write, uint32_t value)
{
    uint32_t state = gate(), result;
    if (size != 4) return 0;
    do {
        if (state & SD_DENIED) {
            if ((offset & 0xfc) == 0x00) return ST_IO;
            if ((offset & 0xfc) == 0x14) return 0x41505344;
            if ((offset & 0xfc) == 0x1c) return SD_MAX_SECTORS;
            return 0;
        }
        if (state & SD_BUSY) return ST_BUSY;
    } while (!__atomic_compare_exchange_n(&sd_gate, &state,
             state | SD_BUSY | (write ? SD_USED : 0)
                   | (write && (offset & 0xfc) == 0 && SD_OP(value) == 2 ? SD_WRITE : 0),
             0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    result = sd_port(offset, size, write, value);
    state = __atomic_fetch_and(&sd_gate, ~(SD_BUSY | SD_WRITE), __ATOMIC_ACQ_REL);
    return state & SD_ABORT ? ST_IO : result;
}

#if PPC_PERF && SD_PORT_TIME   /* diagnostic, off by default: reads the clock on every access of the port */
/* Per register and direction: time inside the call, and time since the previous call of the port ended
   (what the guest spent between two accesses). n, sum, longest, how many over 1 ms. */
static void port_note(uint32_t *c, uint32_t us) { c[0]++; c[1] += us; if (us > c[2]) c[2] = us; if (us >= 1000) c[3]++; }
static uint32_t sd_port_body(uint32_t offset, int size, int write, uint32_t value);
uint32_t SDPort(uint32_t offset, int size, int write, uint32_t value)
{
    const uint64_t in = now_us(); const uint32_t reg = (offset & 0xfc) >> 2;
    const uint32_t r = sd_port_body(offset, size, write, value);
    const uint64_t out = now_us();
    if (reg < 18) { port_note(port_in[reg][!!write], (uint32_t)(out - in)); if (port_left) port_note(port_gap[reg][!!write], (uint32_t)(in - port_left)); }
    port_left = out;
    return r;
}
static uint32_t sd_port_body(uint32_t offset, int size, int write, uint32_t value)
#else
uint32_t SDPort(uint32_t offset, int size, int write, uint32_t value)
#endif
{
    uint32_t r = 0, state;
    offset &= 0xfc;
    if (size != 4) return 0;
    if (!SD_ASYNC) return legacy_port(offset, size, write, value);
    if (write && offset == 0 && SD_OP(value) >= 0x101 && SD_OP(value) <= 0x103) {
        const uint32_t session = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
        r = SD_OP(value) == 0x103 ? collect() : submit(SD_DISK(value), SD_OP(value) == 0x102);
        SD_TEST_POINT(10);
        slot_lock();
        /* A reset may have resumed after the copy owner released BUSY. Never
           overwrite the new session's status while this old port call unwinds. */
        if (!(gate() & SD_DENIED) && session == __atomic_load_n(&epoch, __ATOMIC_ACQUIRE)) status = r;
        slot_unlock();
        return r;
    }
    if (write && offset == 0x3c) { SD_TEST_POINT(8); }
    if (!write && offset == 0x44) {
        /* WAIT: the STATE, after waiting here for a short request to finish. The interrupt and the task switch
           of the guest cost more than a one-sector read (A1200: 0.5 ms against 0.4 ms). No lock is held. */
        const uint64_t start = now_us(), end = start + SD_WAIT_US;
        while ((slot_state() == QUEUED || slot_state() == RUNNING) && now_us() < end) { }
        PERF(const int timed_out = slot_state() == QUEUED || slot_state() == RUNNING;
             wait_n[timed_out]++; wait_us[timed_out] += now_us() - start;)
    }
    slot_lock();
    state = slot_state();
    if (offset >= 0x24) {
        switch (offset) {
            case 0x24: r = 0x53440100 | (__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE)
                           && __atomic_load_n(&init_ready, __ATOMIC_ACQUIRE) ? 3 : 0)
                           | (PPC_SD_BOOT && __atomic_load_n(&published_boot, __ATOMIC_ACQUIRE) ? 4 : 0)
                           | (slices_count() ? 16 : 0); break;
            case 0x48: r = PPC_SD_BOOT ? __atomic_load_n(&published_boot, __ATOMIC_ACQUIRE) : 0; break;
            case 0x4c: r = slices_count(); break;
            case 0x50: case 0x54: case 0x58: case 0x5c: case 0x60: case 0x64: case 0x68:
                r = slice_sectors((offset - 0x50) >> 2); break;
            case 0x28:
                if (write && state == IDLE && !(gate() & SD_DENIED)) request_id = value;
                r = request_id; break;
            case 0x2c: case 0x44: r = gate() & SD_DENIED ? CLOSED : state; break;
            case 0x30:
                PERF(if (!write && (state == DONE || state == COLLECTED) && !(wake_seen & 4)) {
                    if (wake_seen & 2) wake_time(2, ack_at, now_us());
                    wake_seen |= 4;
                })
                r = done_id; break;
            case 0x34: r = result; break;
            case 0x38:
                PERF(if (write && !(value & 1) && __atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE) == 3
                         && !(wake_seen & 2)) {
                    ack_at = now_us(); wake_seen |= 2; wake_time(1, done_at, ack_at);
                    if (sd_vector_at >= done_at && sd_vector_at <= ack_at) wake_time(3, done_at, sd_vector_at);
                })
                if (write && !(gate() & SD_DENIED))
                    __atomic_store_n(&sd_irq, (__atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE) & 2) | (value & 1), __ATOMIC_RELEASE);
                r = __atomic_load_n(&sd_irq, __ATOMIC_ACQUIRE); break;
            case 0x3c:
                if (write && !(gate() & (SD_DENIED | SD_BUSY)) && (value & 0x7fffffff) == done_id
                    && (state == COLLECTED || (state == DONE && (batch.write || result != ST_OK || (value >> 31))))) {
                    PERF(const uint32_t t = now_us() - done_at;
                        pickup_hist[t < 100 ? 0 : t < 300 ? 1 : t < 1000 ? 2 : t < 5000 ? 3 : 4]++;
                        if (t >= 5000) {
                            pickup_slow[!(wake_seen & 2) ? 2 : ack_at - done_at >= 5000]++;
                            slow_wake[0] = wake_seen; slow_wake[1] = bridge_pc; slow_wake[2] = bridge_msr;
                        }
                        async_time(6, done_at);)
                    last_id = done_id; done_id = 0;
                    set_state(IDLE);
                    __atomic_fetch_and(&sd_irq, 1, __ATOMIC_RELEASE);
                    SD_TEST_POINT(9);
                }
                break;
            case 0x40: r = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE); break;
        }
        slot_unlock();
        if (write && (offset == 0x38 || offset == 0x3c)) BPPCSDIRQ();
        return r;
    }
    if (state != IDLE || (gate() & (SD_BUSY | SD_DENIED))) {
        if (write && offset == 0x18) {
            slot_unlock();
            return guest_trace(value); /* diagnostics must survive a sleeping request; no card access */
        }
        if (gate() & SD_DENIED) {
            /* Cleanup may reset ordinary controller/parameter fields outside
               this lock. Preserve the legacy closed-port register view. */
            r = offset == 0 ? ST_IO : offset == 0x14 ? 0x41505344 : offset == 0x1c ? SD_MAX_SECTORS : 0;
            slot_unlock();
            return r;
        }
        if (write) {
            if (offset == 0) status = gate() & SD_DENIED ? ST_IO : ST_BUSY;
            if (offset == 0x0c && state == DONE && !batch.write && !(gate() & SD_DENIED)) reg_buffer = value;
        }
        switch (offset) {
            case 0: r = gate() & SD_DENIED ? ST_IO : status; break;
            case 4: r = reg_lba; break;
            case 8: r = reg_count; break;
            case 12: r = reg_buffer; break;
            case 0x10: r = __atomic_load_n(&published_size, __ATOMIC_ACQUIRE); break;
            case 0x14: r = 0x41505344; break;
            case 0x1c: r = SD_MAX_SECTORS; break;
            case 0x20: r = retry_address; break;
        }
        slot_unlock();
        return r;
    }
    slot_unlock();
    return legacy_port(offset, size, write, value);
}


/* Remote control: how many commands the guest gave, and the sector of the last one */
void SDState(uint32_t *out)
{
    out[0] = __atomic_load_n(&commands, __ATOMIC_ACQUIRE);
    out[1] = __atomic_load_n(&published_lba, __ATOMIC_ACQUIRE);
}

#endif /* PPC_BOARD */
