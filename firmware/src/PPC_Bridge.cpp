/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/* Guest side of the test bench described in ppc_bridge.h */

#define restrict __restrict__

#include "config.h"
#if PPC_ENGINE_OWN
#include "ppc/machine.h"
#else
#include "PPC.h"
#include "A64.h"
#endif
#include "ppc_diagnostics.h"
#include "support.h"
#include "mmu.h"
#include "ppc_bridge.h"
#if PPC_PERF && PPC_BOARD
extern "C" void SDWakeObserved(uint32_t pc, uint32_t msr);
#endif
#if PPC_PERF
extern "C" uint32_t bppc_bus_hist[128][3], *bppc_bus_last;
extern "C" void SDPerf(void);                                  /* sdcard.c */     /* blizzardppc.c */
#endif

#if PPC_BRIDGE

namespace Emu68::PPC {

/* Used with and without the board model */
extern "C" { extern volatile uint32_t ppc_watch_ea, ppc_watch_hit, ppc_watch_pa; extern uint8_t ppc_memory_access; }
extern "C" bool PPCMMUPhysAccess(uint32_t pa, int size, int write, uint64_t *value, uint64_t *value2);

/* The control page through the linear map of the kernel: the lower half belongs to the PPC guest */
#if PPC_BOARD
/* The board model (src/boards/blizzardppc.c) takes the place of the emulator: the words are in its own page */
extern "C" uint32_t bppc_page[];
extern "C" uint32_t BPPCBus(uint32_t addr, int size, int write, uint32_t value);
extern "C" volatile uint8_t *ppc_board_event;
#if PPC_V3D_PREPARE
extern "C" void BPPCPrepareGraphics(void);
#endif
static volatile uint32_t * const br = bppc_page;
#else
static volatile uint32_t * const br = (volatile uint32_t *)(0xffffff9000000000ULL + BRIDGE_BASE);
#endif

/* Pair with board publication: a new event must expose its interrupt/map fields. */
#if PPC_BRIDGE_ORDERED
static inline uint32_t get(int word) { return LE32(__atomic_load_n(&br[word], __ATOMIC_ACQUIRE)); }
static inline void put(int word, uint32_t value) { __atomic_store_n(&br[word], LE32(value), __ATOMIC_RELEASE); }
#else
static inline uint32_t get(int word) { return LE32(br[word]); }
static inline void put(int word, uint32_t value) { br[word] = LE32(value); }
#endif

static struct { uint32_t start, size, host; } regions[BRIDGE_MAX_REGIONS];
static uint32_t region_count;
static uint32_t seen_event, seen_map, seen_reset, seen_dump;
static struct PPCState *seen_ctx;            /* for diagnostics outside the main loop */

#if !PPC_ENGINE_OWN
void PPCBridgeTrace();
#endif
void PPCMMUOwnPages();

/*
    Diagnostics for an AmigaOS guest: the task lists of exec (SysBase at address 4), with names and signals. The
    public layout of ExecBase and Task is the one of the 68k exec.library, AmigaOS 4 keeps it.
*/
/* A long word at any address, aligned or not. 0 if it cannot be read */
static uint32_t peek(struct PPCState *ctx, uint32_t ea)
{
    const uint32_t shift = 8 * (ea & 3);
    uint32_t first = 0, second = 0;

    if (!PPCMMUPeek(ctx, ea & ~3, &first) || (shift && !PPCMMUPeek(ctx, (ea & ~3) + 4, &second)))
        return 0;

    return shift ? (first << shift) | (second >> (32 - shift)) : first;
}

static void taskLine(struct PPCState *ctx, const char *state, uint32_t task)
{
    char name[40];
    const uint32_t name_ptr = peek(ctx, task + 10);     /* ln_Name */
    int n = 0;

    for (; n < 39; n++) {
        const uint8_t c = peek(ctx, name_ptr + n) >> 24;
        if (c < 32 || c > 126)
            break;
        name[n] = c;
    }
    name[n] = 0;

    /* tc_SigWait at 22, tc_SigRecvd at 26 */
    kprintf("[PPC]   %s %08x '%s' wait=%08x recvd=%08x\n", state, task, name, peek(ctx, task + 22), peek(ctx, task + 26));
}

static void tasks(struct PPCState *ctx)
{
    const uint32_t sysbase = peek(ctx, 4);

    if (!sysbase || (sysbase & 1))
        return;

    kprintf("[PPC] exec at %08x, tasks:\n", sysbase);
    taskLine(ctx, "run  ", peek(ctx, sysbase + 276));        /* ThisTask */

    /* TaskReady at 406, TaskWait at 420: lists of nodes, the last node has no successor */
    for (int list=0; list < 2; list++)
    {
        uint32_t task = peek(ctx, sysbase + 406 + 14 * list);

        for (int n=0; n < 60 && task; n++)
        {
            const uint32_t next = peek(ctx, task);

            if (!next)
                break;
            taskLine(ctx, list ? "wait " : "ready", task);
            task = next;
        }
    }
}

/*
    System calls of the task the bench is after (its name starts with "Initial CLI", the shell which runs the
    startup script): the latest ones are kept with registers and the chain of return addresses (SysV ABI: back
    chain at 0, saved LR of the caller at 4) and printed with the task list. Once the task has crashed it makes no
    more calls, so what stays is what it did last.
*/
static struct { uint32_t lr, ctr, r[10], chain[14]; } calls[8];
static uint32_t call_count, call_printed;

/* Units of a routine under watch, with registers at their entry and the vectors taken in between */
static struct { uint32_t pc, lr, r3, r4, r5, r26, r27, r28, r29, r30, r31, cr; } watch[1024];
static uint32_t watch_count;

bool PPCBridgeWatchAt(uint32_t pc)
{
    return pc - get(BR_WATCH) < 512;
}

void PPCBridgeWatch(struct PPCState *ctx, uint32_t pc)
{
    const uint32_t arg = get(BR_WATCH_ARG);

    /* No argument given: every unit, and r8 and r10 instead of r5 and r27 */
    if (!arg)
        watch[watch_count++ % 1024] = { pc, ctx->LR, ctx->GPR[3], ctx->GPR[4], ctx->GPR[8], ctx->GPR[26], ctx->GPR[10], ctx->GPR[28],
            ctx->GPR[29], ctx->GPR[30], ctx->GPR[31], ctx->CR };
    else if (ctx->GPR[3] == arg || ctx->GPR[26] == arg || ctx->GPR[29] == arg)
        watch[watch_count++ % 1024] = { pc, ctx->LR, ctx->GPR[3], ctx->GPR[4], ctx->GPR[5], ctx->GPR[26], ctx->GPR[27], ctx->GPR[28],
            ctx->GPR[29], ctx->GPR[30], ctx->GPR[31], ctx->CR };
}

/* Exceptions taken while a watch without an argument is set: vector, SRR0, SRR1, DAR, DMISS, IMISS in the record */
void PPCBridgeWatchVector(struct PPCState *ctx, uint32_t vector)
{
    if (get(BR_WATCH) && !get(BR_WATCH_ARG))
        watch[watch_count++ % 1024] = { vector, ctx->SRR0, ctx->SRR1, ctx->DAR, ctx->DMISS, ctx->IMISS, 0, 0, 0, 0, 0, ctx->CR };
}

static void watchDump()
{
    kprintf("[PPC] watched units (%d in all), oldest first:\n", watch_count);
    for (uint32_t k = watch_count > 1024 ? watch_count - 1024 : 0; k < watch_count; k++) {
        auto &w = watch[k % 1024];
        kprintf("[PPC]   pc=%08x lr=%08x r3=%08x r4=%08x r5=%08x r26=%08x r27=%08x r28=%08x r29=%08x r30=%08x r31=%08x cr=%08x\n",
            w.pc, w.lr, w.r3, w.r4, w.r5, w.r26, w.r27, w.r28, w.r29, w.r30, w.r31, w.cr);
    }
}

/* Stop the PPC for good with its registers on the console; the bench then dumps the memory as it is */
#if !PPC_ENGINE_OWN
extern struct PPCModeRecord { uint32_t pc, msr, old, srr0, srr1; } ppc_mode_ring[8];
extern uint32_t ppc_mode_count;
#endif

void PPCBridgeHalt(struct PPCState *ctx)
{
#if PPC_BOARD
    __atomic_store_n(&ppc_heartbeat.paused, 1, __ATOMIC_RELEASE);
#endif
    watchDump();
#if !PPC_ENGINE_OWN
    for (uint32_t k = ppc_mode_count > 8 ? ppc_mode_count - 8 : 0; k < ppc_mode_count; k++) {
        auto &m = ppc_mode_ring[k & 7];
        kprintf("[PPC] to user mode #%d: PC=%08x MSR=%08x (was %08x) SRR0=%08x SRR1=%08x\n", k, m.pc, m.msr, m.old, m.srr0, m.srr1);
    }
#endif
    kprintf("[PPC] Halt: LR=%08x CTR=%08x SRR0=%08x SRR1=%08x DAR=%08x DSISR=%08x CR=%08x XER=%08x\n[PPC]   SR:", ctx->LR, ctx->CTR, ctx->SRR0,
        ctx->SRR1, ctx->DAR, ctx->DSISR, ctx->CR, ctx->XER);
    for (int i=0; i < 16; i++)
        kprintf(" %08x", ctx->SR[i]);
    kprintf("\n");
    for (int i=0; i < 32; i += 4)
        kprintf("[PPC]   r%02d: %08x %08x %08x %08x\n", i, ctx->GPR[i], ctx->GPR[i + 1], ctx->GPR[i + 2], ctx->GPR[i + 3]);
    for (;;) asm volatile("wfe");
}

bool PPCBridgeHaltAt(uint32_t srr0)
{
    return srr0 && srr0 == get(BR_HALT);
}

void PPCBridgeBreak(struct PPCState *ctx)
{
    const uint32_t name = peek(ctx, peek(ctx, peek(ctx, 4) + 276) + 10);

    if (peek(ctx, name) != 0x496e6974 || peek(ctx, name + 4) != 0x69616c20)      /* "Init" "ial " */
        return;

    if (ctx->LR == get(BR_HALT))
        PPCBridgeHalt(ctx);

    auto &c = calls[call_count++ % 8];
    c.lr = ctx->LR;
    c.ctr = ctx->CTR;
    for (int i=0; i < 10; i++)
        c.r[i] = ctx->GPR[i + 1];

    uint32_t frame = ctx->GPR[1];
    for (int n=0; n < 14; n++) {
        c.chain[n] = 0;
        if (frame && !(frame & 3)) {
            const uint32_t next = peek(ctx, frame);
            c.chain[n] = peek(ctx, frame + 4);
            frame = next > frame ? next : 0;
        }
    }
}

static void callsDump()
{
    if (call_printed == call_count)
        return;
    call_printed = call_count;

    kprintf("[PPC] latest system calls of the shell (%d in all), oldest first:\n", call_count);
    for (uint32_t k = call_count > 8 ? call_count - 8 : 0; k < call_count; k++) {
        auto &c = calls[k % 8];
        kprintf("[PPC]   lr=%08x ctr=%08x r1..r10: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n[PPC]     chain:", c.lr, c.ctr,
            c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9]);
        for (int n=0; n < 14 && c.chain[n]; n++)
            kprintf(" %08x", c.chain[n]);
        kprintf("\n");
    }
}

bool PPCBridgeBreakAt(uint32_t srr0)
{
    return srr0 && srr0 == get(BR_BREAK);
}

static void dump(struct PPCState *ctx, const char *what)
{
#if !PPC_ENGINE_OWN
    PPCBridgeTrace();
#endif
    kprintf("[PPC] %s: PC=%08x LR=%08x MSR=%08x SRR0=%08x SRR1=%08x DAR=%08x DSISR=%08x DMISS=%08x IMISS=%08x CTR=%08x r1=%08x r3=%08x r4=%08x INT=%08x%08x insn=%08x%08x\n",
        what, ctx->PC, ctx->LR, ctx->MSR, ctx->SRR0, ctx->SRR1, ctx->DAR, ctx->DSISR, ctx->DMISS, ctx->IMISS, ctx->CTR, ctx->GPR[1], ctx->GPR[3], ctx->GPR[4],
        (uint32_t)(ctx->INT64 >> 32), (uint32_t)ctx->INT64, (uint32_t)(ctx->INSN_COUNT >> 32), (uint32_t)ctx->INSN_COUNT);
}
static uint32_t request;

void PPCMMUReset(struct PPCState *ctx, bool tlb);

bool PPCBridgeEventPending()
{
    return get(BR_EVENT_SEQ) != seen_event;
}

/* Guest-physical address of directly mapped Amiga memory, with the bounds of its region. False: use the mailbox */
bool PPCBridgeHost(uint32_t pa, uint64_t *host, uint32_t *first, uint32_t *last)
{
    for (uint32_t i=0; i < region_count; i++) {
        if (pa - regions[i].start < regions[i].size) {
            *host = regions[i].host + (pa - regions[i].start);
            *first = regions[i].start;
            *last = regions[i].start + regions[i].size - 1;
            return true;
        }
    }
    return false;
}

/* Called from the main loop with the context saved. May change the context (reset) */
void PPCBridgeEvents(struct PPCState *ctx)
{
    seen_ctx = ctx;
    do
    {
        seen_event = get(BR_EVENT_SEQ);

        if (get(BR_MAP_SEQ) != seen_map)
        {
            uint32_t seq;

            do {
                while ((seq = get(BR_MAP_SEQ)) & 1);

                region_count = get(BR_REGION_COUNT);
                if (region_count > BRIDGE_MAX_REGIONS)
                    region_count = BRIDGE_MAX_REGIONS;

                for (uint32_t i=0; i < region_count; i++) {
                    regions[i].start = get(BR_REGIONS + 3 * i);
                    regions[i].size = get(BR_REGIONS + 3 * i + 1);
                    regions[i].host = get(BR_REGIONS + 3 * i + 2);
                }
            } while (get(BR_MAP_SEQ) != seq);

            seen_map = seq;
            PPCMMUReset(ctx, false);
        }

        if (!get(BR_RUN) || get(BR_RESET_SEQ) != seen_reset)
        {
            dump(ctx, "Parked");
            put(BR_PAUSED, 1);
#if PPC_BOARD
            __atomic_store_n(&ppc_heartbeat.paused, 1, __ATOMIC_RELEASE);
#endif
            while (!get(BR_RUN))
                __asm__ volatile("yield");
            put(BR_PAUSED, 0);
#if PPC_BOARD
            // Restart the observation interval after an intentional pause.
            uint64_t now;
            __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
            __atomic_store_n(&ppc_heartbeat.ticks, now, __ATOMIC_RELEASE);
            __atomic_store_n(&ppc_heartbeat.paused, 0, __ATOMIC_RELEASE);
#endif

            if (get(BR_RESET_SEQ) != seen_reset)
            {
                seen_reset = get(BR_RESET_SEQ);

                /*
                    State after a hard reset of the 603e. SRR1 matters: the AmigaOS 4 kernel builds its MSR as
                    SRR1 | 0x3070 and came up in user mode with what the tasks of the firmware had left there.
                */
                ctx->MSR = MSR_IP;
                ctx->SRR0 = 0;
                ctx->SRR1 = 0;
                ctx->PC = 0xfff00100;
                ctx->HID1 = get(BR_HID1);
                ctx->INT.FAULT = 0;
                ctx->INT.MMU = 0;
#if PPC_VIRTUAL_DEC
                __asm__ volatile("msr CNTP_CTL_EL0, xzr; isb" ::: "memory");
                ctx->dec = {};
#endif
                ctx->INT.DEC = 0;
                PPCMMUReset(ctx, true);
#if PPC_V3D_PREPARE
                // The board has released reset and the guest DEC is disarmed.
                // Keep the 3D port's existing error handling and lazy fallback.
                static bool prepared;
                if (!prepared) {
                    prepared = true;
                    BPPCPrepareGraphics();
                }
#endif
                kprintf("[PPC] Reset\n");
            }
        }

#if PPC_IRQ_TIMING
        const uint64_t edge = __atomic_load_n(&ppc_ext_edge, __ATOMIC_ACQUIRE);
#endif
        ctx->INT.EXT = get(BR_EXT_IRQ) ? 1 : 0;
#if PPC_IRQ_TIMING
        ppc_ext_observed = ctx->INT.EXT && edge == __atomic_load_n(&ppc_ext_edge, __ATOMIC_ACQUIRE) ? edge : 0;
#if PPC_IRQ_SPANS
        if (ppc_ext_observed && ppc_ext_observed != ppc_irq_ext.seen_origin)
            ppcIrqSeen(&ppc_irq_ext, ppc_ext_observed, ppcIrqClock(), PPC_IRQ_BRIDGE);
#endif
#endif
#if PPC_PERF && PPC_BOARD
        if (ctx->INT.EXT) SDWakeObserved(ctx->PC, ctx->MSR);
#endif

        {
            static uint32_t applied;
            if (ppc_watch_ea != applied) {
                applied = ppc_watch_ea;
                PPCMMUReset(ctx, false);
                kprintf("[WATCH] writes to %08x and the 12 bytes after it are reported\n", applied);
            }
        }

        if (get(BR_DUMP_SEQ) != seen_dump) {
            seen_dump = get(BR_DUMP_SEQ);
            dump(ctx, "State");
            if (seen_dump % 12 == 0) {
                extern uint32_t ppc_vector_counts[32];
                kprintf("[PPC] exceptions so far: reset %d, DSI %d, ISI %d, ext %d, program %d, FP %d, dec %d, sc %d, ITLB %d, DTLB load %d, DTLB store %d\n",
                    ppc_vector_counts[1], ppc_vector_counts[3], ppc_vector_counts[4], ppc_vector_counts[5], ppc_vector_counts[7], ppc_vector_counts[8],
                    ppc_vector_counts[9], ppc_vector_counts[12], ppc_vector_counts[16], ppc_vector_counts[17], ppc_vector_counts[18]);
#if PPC_PERF
                {
                    extern uint32_t ppc_perf[12], ppc_verified[32][3];
                    for (int i = 0; i < 32; i += 4)
                        kprintf("[PPC] verified: %08x %x>%x  %08x %x>%x  %08x %x>%x  %08x %x>%x\n",
                            ppc_verified[i][0], ppc_verified[i][1], ppc_verified[i][2], ppc_verified[i+1][0], ppc_verified[i+1][1], ppc_verified[i+1][2],
                            ppc_verified[i+2][0], ppc_verified[i+2][1], ppc_verified[i+2][2], ppc_verified[i+3][0], ppc_verified[i+3][1], ppc_verified[i+3][2]);
                    kprintf("[PPC] paths so far: tlbie %d, tlbld %d, tlbli %d, mtsr %d, BAT %d, string %d, code invalidated %d, slow lookup %d, verified %d, translated %d, loop turns %u\n",
                        ppc_perf[1], ppc_perf[2], ppc_perf[3], ppc_perf[4], ppc_perf[5], ppc_perf[6], ppc_perf[7], ppc_perf[8], ppc_perf[9], ppc_perf[10], ppc_perf[11]);
                }
                {
                    {
                        /* the eight busiest addresses of the board and the bus since the last report */
                        for (int n = 0; n < 8; n++) {
                            int best = 0;
                            for (int i = 1; i < 128; i++) if (bppc_bus_hist[i][1] > bppc_bus_hist[best][1]) best = i;
                            if (!bppc_bus_hist[best][1]) break;
                            kprintf("[PPC] bus: %s %08x, %d times, %d ticks each\n", (bppc_bus_hist[best][0] & 1) ? "write" : "read", bppc_bus_hist[best][0] & ~1u, bppc_bus_hist[best][1], bppc_bus_hist[best][2] / bppc_bus_hist[best][1]);
                            bppc_bus_hist[best][1] = 0;
                        }
                        for (int i = 0; i < 128; i++) bppc_bus_hist[i][1] = 0;
                    }
                    /* share of the time since the last report spent in the slow paths, and the cost of one pass */
                    extern uint64_t ppc_time[4]; extern uint32_t ppc_time_n[4];
                    static uint64_t since;
                    static const char *const name[4] = { "slow lookup", "MMU operation", "data abort", "board/bus access" };
                    uint64_t now, freq;
                    __asm__ volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0":"=r"(now), "=r"(freq));
                    for (int i = 0; i < 4; i++) {
                        kprintf("[PPC] time: %s %d/1000 of %d ms, %d times, %d ns each\n", name[i], (uint32_t)(ppc_time[i] * 1000 / (now - since + 1)),
                            (uint32_t)((now - since) * 1000 / freq), ppc_time_n[i], ppc_time_n[i] ? (uint32_t)(ppc_time[i] * 1000000000ull / freq / ppc_time_n[i]) : 0);
                        ppc_time[i] = 0; ppc_time_n[i] = 0;
                    }
                    since = now;
                    SDPerf();
                }
#endif
                {
                    uint64_t ctl, cval, now, daif;
                    __asm__ volatile("mrs %0, CNTP_CTL_EL0; mrs %1, CNTP_CVAL_EL0; mrs %2, CNTPCT_EL0; mrs %3, DAIF":"=r"(ctl), "=r"(cval), "=r"(now), "=r"(daif));
                    kprintf("[PPC] decrementer timer: CTL=%x, fires in %d ticks (%s), DAIF=%x, MSR=%08x INT.DEC=%d\n", (uint32_t)ctl,
                        (int32_t)(cval - now), cval > now ? "ahead" : "past", (uint32_t)daif, ctx->MSR, ctx->INT.DEC);
                }
                for (int i=0; i < 32; i += 8)
                    kprintf("[PPC]   r%02d: %08x %08x %08x %08x %08x %08x %08x %08x\n", i, ctx->GPR[i], ctx->GPR[i + 1], ctx->GPR[i + 2],
                        ctx->GPR[i + 3], ctx->GPR[i + 4], ctx->GPR[i + 5], ctx->GPR[i + 6], ctx->GPR[i + 7]);
                tasks(ctx);
#if PPC_M68K_HCALL && PPC_PERF
                {
                    extern uint32_t ppc_m68k_calls;
                    kprintf("[PPC] m68k hypercall attempts: %u\n", ppc_m68k_calls);
                }
#endif
                PPCMMUOwnPages();
                callsDump();
            }
        }
    } while (PPCBridgeEventPending());
}

void PPCBridgeInit([[maybe_unused]] struct PPCState *ctx)
{
#if !PPC_BOARD
    /* The shared file is the whole RAM of this machine; the firmware memory map lists the first part only */
    mmu_map(0x40000000, 0x40000000, 0x40000000, MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);
#endif

    seen_event = get(BR_EVENT_SEQ) - 1;
#if PPC_BOARD
    /* The board raises INT.BOARD with each of its events. There is one to begin with */
    ctx->INT.BOARD = 1;
    __atomic_store_n(&ppc_board_event, &ctx->INT.BOARD, __ATOMIC_RELEASE);
#endif
    seen_map = get(BR_MAP_SEQ) - 2;
    seen_reset = get(BR_RESET_SEQ) - 1;
    seen_dump = get(BR_DUMP_SEQ);
    request = get(BR_REQ_SEQ);

    put(BR_PAUSED, 1);
    put(BR_MAGIC, BRIDGE_MAGIC);

    kprintf("[PPC] Bridge ready, control page at %08x\n", BRIDGE_BASE);
}

static uint32_t access(uint32_t addr, int size, int write, uint32_t value)
{
#if PPC_BOARD
#if PPC_IRQ_SPANS
    const uint64_t start = ppcSpanStart();
    const uint32_t result = BPPCBus(addr, size, write, value);
    ppcSpanEnd(start, write ? PPC_SPAN_WRITE : PPC_SPAN_READ, addr);
    return result;
#else
    return BPPCBus(addr, size, write, value);
#endif
#endif
    put(BR_REQ_ADDR, addr);
    put(BR_REQ_SIZE, size);
    put(BR_REQ_WRITE, write);
    put(BR_REQ_DATA, value);
    put(BR_REQ_SEQ, ++request);

    while (get(BR_ACK_SEQ) != request)
        __asm__ volatile("yield");

    return get(BR_REQ_DATA);
}

} // namespace Emu68::PPC

using namespace Emu68::PPC;

/* Remote control: a long word of the guest at an effective address, as the guest in supervisor mode sees it. 0 if unmapped */
extern "C" uint32_t PPCBridgePeek(uint32_t ea)
{
    return seen_ctx ? peek(seen_ctx, ea) : 0;
}

/* Access of the PPC to Amiga memory which is not mapped directly. Values as the big-endian number at the address */
#if PPC_PERF
namespace Emu68 { namespace PPC { extern uint64_t ppc_time[4]; extern uint32_t ppc_time_n[4]; } }
#endif

#if USER_HOST
/* Diagnostics: the address the PPC core is at in an access that came here, bit 0 set; 0 outside */
extern "C" { volatile uint32_t ppc_io_mark; }
#endif

extern "C" int PPCBridgeIO(uint64_t *value, uint64_t *value2, int size, uint64_t far, int write)
{
    const uint32_t addr = far;      /* physical: the generic handler adds what the translation moved the address by */
#if USER_HOST
    struct Mark { Mark(uint32_t a) { ppc_io_mark = a | 1; } ~Mark() { ppc_io_mark = 0; } } mark(addr);
#endif
#if PPC_PERF
    struct IOTimer { uint64_t t0; IOTimer() { __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t0)); } ~IOTimer() { uint64_t t1; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t1)); Emu68::PPC::ppc_time[3] += t1 - t0; Emu68::PPC::ppc_time_n[3]++; if (bppc_bus_last) { bppc_bus_last[2] += t1 - t0; bppc_bus_last = nullptr; } } } io_timer;
#endif

    if (ppc_memory_access) {
        ppc_memory_access = 0;
        if (PPCMMUPhysAccess(addr, size, write, value, value2))
            return 1;
    }

    /*
        Diagnostics: who writes to the first bytes of chip memory (the pointer to exec at 4 and around it). The
        kernel does at its start; anything later is a write through a null pointer. The task that runs is printed
        before the write is done, while the pointer is still there.
    */
    {
        const uint32_t hit = ppc_watch_hit;

        if (ppc_watch_ea && write && hit) {
            ppc_watch_hit = 0;
            if (PPCMMUPhysAccess(addr, size, 1, value, value2)) {
                static int shown;
                /* the 16 bytes at the watched address; the rest of the page only passes through */
                if (hit + size > ppc_watch_ea && hit < ppc_watch_ea + 16 && shown < 4000 && seen_ctx) {
                    const uint32_t sysbase = peek(seen_ctx, 4);
                    const uint32_t task = sysbase && !(sysbase & 1) ? peek(seen_ctx, sysbase + 276) : 0;
                    uint32_t sp = seen_ctx->GPR[1];
                    kprintf("[WATCH] #%d write %08x size %d value %08x%08x PC=%08x LR=%08x task %08x '", shown++, hit, size,
                            (uint32_t)(*value >> 32), (uint32_t)*value, seen_ctx->PC, seen_ctx->LR, task);
                    for (uint32_t n = peek(seen_ctx, task + 10), i = 0; task && i < 24; i++) {
                        const char c = peek(seen_ctx, (n + i) & ~3) >> (8 * (3 - ((n + i) & 3)));
                        if (!c) break;
                        kprintf("%c", c);
                    }
                    kprintf("' from");
                    for (int i = 0; i < 6 && sp && !(sp & 3); i++) {
                        const uint32_t next = peek(seen_ctx, sp);
                        kprintf(" %08x", peek(seen_ctx, sp + 4));
                        if (next <= sp) break;
                        sp = next;
                    }
                    kprintf("\n");
                }
                return 1;
            }
        }
    }

    if (write && addr < 0x40) {
        static int shown;
        if (shown < 48) {
            kprintf("[PPC] write to chip memory %08x size %d value %08x%08x (#%d)\n", addr, size, (uint32_t)(*value >> 32), (uint32_t)*value, shown);
            if (seen_ctx && (shown < 5 || shown == 20)) {
                const uint32_t sysbase = peek(seen_ctx, 4);
                dump(seen_ctx, "low write");
                if (sysbase && !(sysbase & 1))
                    taskLine(seen_ctx, "run  ", peek(seen_ctx, sysbase + 276));
                if (shown == 3) {
                    /* who called: registers and the chain of return addresses (SysV: back chain at 0, LR of the caller at 4) */
                    uint32_t sp = seen_ctx->GPR[1];
                    kprintf("[PPC]   r0-r12:");
                    for (int i = 0; i < 13; i++) kprintf(" %08x", seen_ctx->GPR[i]);
                    kprintf("\n[PPC]   r26-r31:");
                    for (int i = 26; i < 32; i++) kprintf(" %08x", seen_ctx->GPR[i]);
                    kprintf("\n[PPC]   return addresses:");
                    for (int i = 0; i < 16 && sp && !(sp & 3); i++) {
                        const uint32_t next = peek(seen_ctx, sp);
                        kprintf(" %08x", peek(seen_ctx, sp + 4));
                        if (next <= sp) break;
                        sp = next;
                    }
                    kprintf("\n");
                    tasks(seen_ctx);
                }
            }
            shown++;
        }
    }

    if (size <= 4) {
        if (write)
            access(addr, size, 1, size == 4 ? *value : *value & ((1u << (8 * size)) - 1));
        else
            *value = access(addr, size, 0, 0);
        return 1;
    }

    /* 8 and 16 bytes: longs, most significant first */
    for (int i=0; i < size / 8; i++)
    {
        uint64_t *v = i ? value2 : value;

        if (write) {
            access(addr + 8 * i, 4, 1, *v >> 32);
            access(addr + 8 * i + 4, 4, 1, *v);
        } else {
            *v = (uint64_t)access(addr + 8 * i, 4, 0, 0) << 32;
            *v |= access(addr + 8 * i + 4, 4, 0, 0);
        }
    }

    return 1;
}

#endif /* PPC_BRIDGE */
