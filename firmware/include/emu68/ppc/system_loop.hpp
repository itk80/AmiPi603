/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    AmiPi603: the parts of the PowerPC main loop which belong to the 603e system mode, the Blizzard PPC board and
    their diagnostics. Included by PPC_ExecutionLoop.cpp only, inside of namespace Emu68::PPC.

    Everything here is inlined into PPCMainLoop() and runs with the PPC registers live in ARM and SIMD registers:
    no C call without saveContext() before and loadContext() after it.
*/

#pragma once

#define LOOP_INLINE static inline __attribute__((always_inline))

/* Exchange r0..r3 with the shadows, the register is in its fixed ARM register */
#define SWAP_STR_(x) #x
#define SWAP_STR(x) SWAP_STR_(x)
#define SWAP_TGPR(n, reg) do { \
        uint32_t shadow = ctx->TGPR[n], current; \
        __asm__ volatile("mov %w0, w" SWAP_STR(reg) "; mov w" SWAP_STR(reg) ", %w1":"=&r"(current):"r"(shadow)); \
        ctx->TGPR[n] = current; \
    } while(0)

#if PPC_BRIDGE
/*
    Test bench: a ring of the latest exceptions which are not business as usual (no system calls, interrupts, TLB
    misses, and no privileged instruction traps: AmigaOS 4 enters supervisor mode that way). Only memory of the
    context is read here, so this is safe anywhere in the main loop; PPCBridgeTrace() prints the new records.
*/
static struct { uint32_t pc, srr0, srr1, msr, dar, dsisr, dmiss, imiss, lr, r1; } trace[64];
static uint32_t trace_count, trace_printed;

uint32_t ppc_vector_counts[32];     /* test bench: exceptions taken, by vector */

static inline void traceVector(struct PPCState *ctx, uint32_t pc)
{
    const uint32_t vector = pc & 0x1f00;

    ppc_vector_counts[vector >> 8]++;

    if (vector == 0xc00 || vector == 0x900 || vector == 0x500 || (vector >= 0x1000 && vector <= 0x1200) ||
        (vector == 0x700 && (ctx->SRR1 & 0x00040000)))
        return;

    trace[trace_count++ % 64] = { pc, ctx->SRR0, ctx->SRR1, ctx->MSR, ctx->DAR, ctx->DSISR, ctx->DMISS, ctx->IMISS, ctx->LR, 0 };
}

void PPCBridgeTrace()
{
    if (trace_count - trace_printed > 64)
        trace_printed = trace_count - 64;

    for (; trace_printed < trace_count; trace_printed++) {
        auto &t = trace[trace_printed % 64];
        kprintf("[PPC] Vector %08x #%d SRR0=%08x SRR1=%08x MSR=%08x DAR=%08x DSISR=%08x DMISS=%08x IMISS=%08x LR=%08x r1=%08x\n",
            t.pc, trace_printed, t.srr0, t.srr1, t.msr, t.dar, t.dsisr, t.dmiss, t.imiss, t.lr, t.r1);
    }
}
#endif

#if PPC_BRIDGE
struct PPCModeRecord { uint32_t pc, msr, old, srr0, srr1; } ppc_mode_ring[8];
uint32_t ppc_mode_count;
#endif

/* Start of every turn of the main loop: signs of life, diagnostics and events of the board */
LOOP_INLINE void systemTurn(struct PPCState *ctx)
{
    (void)ctx;     /* not used without the board and the bridge */
#if PI5_RAMCOST
    static RdTrace trace;
    uint64_t probeFreq;
    __asm__ volatile("mrs %0, CNTFRQ_EL0":"=r"(probeFreq));
    const uint32_t probePeriod=probeFreq/1000;
#endif

#if PPC_BOARD
    // Guest SIMD state is live: no C call. One timer read and three stores per C turn.
    uint64_t heartbeat_ticks;
    __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(heartbeat_ticks));
    __atomic_store_n(&ppc_heartbeat.pc, PC, __ATOMIC_RELAXED);
    __atomic_store_n(&ppc_heartbeat.msr, ctx->MSR, __ATOMIC_RELAXED);
    __atomic_store_n(&ppc_heartbeat.ticks, heartbeat_ticks, __ATOMIC_RELEASE);
#if PI5_RAMCOST
    rd_probe(&trace,heartbeat_ticks,probePeriod,PC,ctx->MSR);
#endif
#if PI5_RAMDIAG
    /* One publisher, one request per thermal tick. Never call C with live SIMD state.
       Word 0 is the request. Word 1 acknowledges a fully published snapshot.
       The consumer requests the next sample only after copying this one. */
    static uint32_t published;
    const uint32_t request = __atomic_load_n(ramdiag_sample, __ATOMIC_ACQUIRE);
    if (unlikely(request != published)) {
        uint32_t lr, ctr, cr, xer;
        __asm__ volatile("mov %w0, w%1" : "=r"(lr) : "i"(REG_LR));
        __asm__ volatile("mov %w0, w%1" : "=r"(ctr) : "i"(REG_CTR));
        __asm__ volatile("mov %w0, " REG_CR_ASM : "=r"(cr));
        __asm__ volatile("mov %w0, " REG_XER_ASM : "=r"(xer));
        ramdiag_sample[2] = PC;
        ramdiag_sample[3] = lr;
        ramdiag_sample[4] = ctr;
        ramdiag_sample[5] = cr;
        ramdiag_sample[6] = xer;
        ramdiag_sample[7] = ctx->MSR;
        ramdiag_sample[8] = ctx->SRR0;
        ramdiag_sample[9] = ctx->SRR1;
        ramdiag_sample[10] = ctx->DAR;
        ramdiag_sample[11] = ctx->DSISR;
        ramdiag_sample[12] = ctx->MMU_ROOT;
        ramdiag_sample[13] = ctx->FAULT_VEC;
        ramdiag_sample[14] = ctx->INT.DEC;
        ramdiag_sample[15] = ctx->INT.EXT;
        ramdiag_sample[16] = ctx->JIT_CACHE_MISS;
        ramdiag_sample[17] = ctx->JIT_UNIT_COUNT;
        ramdiag_sample[18] = ctx->DMISS;
        ramdiag_sample[19] = ctx->IMISS;
        published = request;
        __atomic_store_n(ramdiag_sample + 1, request, __ATOMIC_RELEASE);
    }
#endif
#if PPC_WATCHDOG == 1 || PPC_WATCHDOG == 3
    {
        static uint64_t written;
        if (heartbeat_ticks - written > 10000000) { written = heartbeat_ticks; RCWatchToMemory(); }
    }
#endif
#endif

#if PPC_BRIDGE
    /* Test bench: show the first exceptions after each reset of the PPC (those raised by translated code) */
    if (unlikely((PC & 0x000fe0ff) == 0 && (PC & 0x1f00) && ((PC >> 20) == 0xfff || (PC >> 20) == 0))) {
        traceVector(ctx, PC);
        PPCBridgeWatchVector(ctx, PC);

        /* System call from the address the bench asked about: show who called */
        /* Exception at the address the bench asked about: registers, and the PPC stops */
        if ((PC & 0x1f00) != 0xc00 && (PC & 0x1f00) < 0x1000 && PPCBridgeHaltAt(ctx->SRR0)) {
            saveContext(ctx);
            PPCBridgeHalt(ctx);
        }

        if ((PC & 0x1f00) == 0xc00 && PPCBridgeBreakAt(ctx->SRR0)) {
            saveContext(ctx);
            PPCBridgeBreak(ctx);
            loadContext(ctx);
        }
    }

#if PPC_BRIDGE_WATCH
    if (unlikely(PPCBridgeWatchAt(PC))) {
        saveContext(ctx);
        PPCBridgeWatch(ctx, PC);
        loadContext(ctx);
    }
#endif

    /*
        Commands of the board, or of the emulator on the other side of the test bench: map change, pause, reset,
        interrupt line. The board raises INT.BOARD after it has published them, which also makes translated code
        come back here. The emulator does not know PPCState and is polled.
    */
#if PPC_BOARD
    if (unlikely(ctx->INT.BOARD)) {
        ctx->INT.BOARD = 0;
        __asm__ volatile("dmb ish" ::: "memory");   /* an event from here on raises the flag again */
#else
    if (unlikely(PPCBridgeEventPending())) {
#endif
        saveContext(ctx);
        PPCBridgeEvents(ctx);
        loadContext(ctx);
    }
#endif

#if PI5_TRANSFER_TRACE
    if (xfer.step && !(++xfer.turns & 127)) tr_sample(&xfer, tr_now(), PC);
#endif
#if PPC_PERF
    /* every 16384th turn leaves its address for the remote console (command H): where the guest spends its turns */
    { extern uint32_t ppc_perf[12]; if (!(++ppc_perf[11] & 0x3fff)) ppc_pc_ring[(ppc_perf[11] >> 14) & 127] = PC; }
#endif

#if PPC_M68K_HCALL
    if (unlikely(ctx->M68K_HCALL)) {
        saveContext(ctx);
        ppcM68kHypercall(ctx);
        loadContext(ctx);
    }
#endif
}

/*
    Requests of translated code and of the abort handler, called when INT64 is not zero: MMU operation and memory
    exception. The latter is returned as a vector with its SRR1 bits, it goes before all interrupts.
*/
LOOP_INLINE uint32_t systemRequests(struct PPCState *ctx, uint32_t &srr1_bits)
{
    uint32_t vector = 0;

    /* C code may use the vector registers the PPC FP registers live in, hence saveContext/loadContext */
    if (ctx->INT.MMU) {
        uint8_t op = ctx->INT.MMU;
        ctx->INT.MMU = 0;
#if PPC_IRQ_SPANS
        const uint64_t mmuStart = ppcSpanStart();
#endif
        saveContext(ctx);
#if PPC_PERF
        {
            extern uint64_t ppc_time[4]; extern uint32_t ppc_time_n[4];
            uint64_t t0; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t0));
            PPCMMUOp(ctx, op);
            uint64_t t1; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
            ppc_time[1] += t1 - t0; ppc_time_n[1]++;
        }
#elif PPC_IRQ_LAT
        {
            /* diagnostic, printed with the [IRQ] line: MMU operations and tlbie alone, count and timer ticks */
            uint64_t t0; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t0));
            PPCMMUOp(ctx, op);
            uint64_t t1; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
            mmu_lat[0]++; mmu_lat[1] += t1 - t0;
            if (op == MMU_OP_TLBIE) { mmu_lat[2]++; mmu_lat[3] += t1 - t0; }
        }
#else
        PPCMMUOp(ctx, op);
#endif
#if PPC_IRQ_SPANS
        ppcSpanEnd(mmuStart, PPC_SPAN_MMU, op);
#endif
        loadContext(ctx);
    }

#if PPC_IRQ_TIMING
    // Capture only the first deferral. No clock read for a held level
    // already taken or for an immediately deliverable request.
    const uint32_t blocked = ((ctx->MSR & MSR_EE) ? 0u : (uint32_t)PPC_IRQ_MASKED)
                           | (ctx->INT.FAULT ? (uint32_t)PPC_IRQ_FAULT : 0u);
    if (ctx->INT.EXT && ppc_ext_observed != ppc_ext_taken)
        ppcIrqDefer(&ppc_irq_ext, ppc_ext_observed, PC, blocked);
    if (ctx->INT.DEC)
        ppcIrqDefer(&ppc_irq_dec, ppc_dec_due, PC,
                    blocked | (ctx->INT.EXT ? (uint32_t)PPC_IRQ_EXTERNAL : 0u));
#endif
    /* Memory exception of the instruction at PC. Synchronous, so it goes before the interrupts */
    if (ctx->INT.FAULT) {
        ctx->INT.FAULT = 0;
        vector = ctx->FAULT_VEC;
        srr1_bits = ctx->FAULT_SRR1;

        /* TLB miss: CR0 is saved in SRR1, r0..r3 are replaced by the shadows while MSR[TGPR] is set */
        if (vector >= 0x1000) {
            uint32_t cr;
            __asm__ volatile("mov %w0, " REG_CR_ASM:"=r"(cr));
            srr1_bits |= cr & 0xf0000000;
        }
    }

    return vector;
}

/* An external or decrementer interrupt is pending: vector is the one which is taken now, or 0 */
LOOP_INLINE void systemInterrupt(struct PPCState *ctx, uint32_t vector)
{
    (void)ctx;
    (void)vector;
#if PPC_IRQ_TIMING
    // A held line can re-enter after rfi. Count only its first delivery.
    if (vector == 0x500 && ppc_ext_observed && ppc_ext_observed != ppc_ext_taken) {
        ppc_ext_taken = ppc_ext_observed;
        ppcIrqSample(&ppc_irq_ext, ppc_ext_taken, PC);
    }
    if (vector == 0x900)
        ppcIrqSample(&ppc_irq_dec, ppc_dec_due, PC);
#endif
#if PPC_IRQ_LAT
    if (vector != 0x900 && ctx->INT.EXT) {
        uint64_t now;
        __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
        // No C call here. 54 ticks per microsecond on the Pi 4.
        if (ppc_irq_lat.raised) {
            if (!vector) ppc_irq_lat.waited_ee = 1;
            else {
                const uint64_t d = now - ppc_irq_lat.raised;
                const uint32_t us = now < ppc_irq_lat.raised ? 0 : d / 54;
                const unsigned b = us < 100 ? 0 : us < 1000 ? 1 : us < 5000 ? 2 : us < 20000 ? 3 : us < 50000 ? 4 : 5;
                ppc_irq_lat.bucket[b]++; ppc_irq_lat.ee[b] += ppc_irq_lat.waited_ee;
                if (us > ppc_irq_lat.worst) { ppc_irq_lat.worst = us; ppc_irq_lat.worst_pc = PC; ppc_irq_lat.worst_ee = ppc_irq_lat.waited_ee; }
                ppc_irq_lat.waited_ee = 0; ppc_irq_lat.raised = 0;
            }
        }
    }
#endif
#if PI5_RAMPERF
    if (vector == 0x900) {
        uint64_t stamp, freq;
        __asm__ volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(stamp),"=r"(freq));
        rd_delivery(stamp,(uint32_t)freq);
    }
#endif
#if PPC_PERF && PPC_BOARD && SD_VECTOR_TIME   /* off: suspect of the development build/development build boot hang, being isolated */
    /* No C call with the live PPC registers. SD samples this at IRQ acknowledgement. */
    if (vector == 0x500) {
        uint64_t ticks, freq;
        __asm__ volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(ticks), "=r"(freq));
        sd_vector_at = ticks / (freq / 1000000);
    }
#endif
}

/*
    Exception entry of the 603e: SRR1 gets the low half of MSR and the cause, MSR[ME] stays. A TLB miss switches to
    the shadow registers. Returns the address of the handler.
*/
LOOP_INLINE uint32_t systemException(struct PPCState *ctx, uint32_t vector, uint32_t srr1_bits)
{
#if PI5_RAMPERF
    rd_vector(vector);
#if PI5_BLACKBOX
    bb_vector(vector,PC);
#endif
#endif
    ctx->SRR0 = PC;
    ctx->SRR1 = (ctx->MSR & 0xffff) | srr1_bits;

    ctx->MSR &= MSR_IP | MSR_ILE | MSR_ME;
    if (vector >= 0x1000 && vector <= 0x1200)
        ctx->MSR |= MSR_TGPR;

    if (ctx->MSR & MSR_IP)
        vector |= 0xfff00000;

#if PPC_BRIDGE
    traceVector(ctx, vector);
    PPCBridgeWatchVector(ctx, vector);
#endif

    return vector;
}

/* MSR changed (mtmsr, rfi, exception): address space, mode bits of the epoch, shadow registers */
LOOP_INLINE void systemApplyMSR(struct PPCState *ctx)
{
    if (likely(!((ctx->MSR ^ ctx->MSR_APPLIED) & (MSR_IR | MSR_DR | MSR_PR | MSR_TGPR))))
        return;

    /* No C calls here: r0..r3 live in ARM registers, the PPC FP registers in vector registers */
    if ((ctx->MSR ^ ctx->MSR_APPLIED) & MSR_TGPR)
    {
        SWAP_TGPR(0, REG_GPR0);
        SWAP_TGPR(1, REG_GPR1);
        SWAP_TGPR(2, REG_GPR2);
        SWAP_TGPR(3, REG_GPR3);
    }

#if PPC_BRIDGE
    /* Test bench: the latest switches into user mode (PC is where the PPC goes on) */
    if ((ctx->MSR & ~ctx->MSR_APPLIED) & MSR_PR) {
        auto &m = ppc_mode_ring[ppc_mode_count++ & 7];
        m.pc = PC; m.msr = ctx->MSR; m.old = ctx->MSR_APPLIED; m.srr0 = ctx->SRR0; m.srr1 = ctx->SRR1;
    }
#endif
    PPCMMUSelect(ctx);
    ctx->MSR_APPLIED = ctx->MSR;
    /* Links and jump targets of the other modes stay as they are, they are good again when the mode returns */
    ctx->JIT_EPOCH = (ctx->JIT_EPOCH & ~(3ULL << 32)) |
        ((ctx->MSR & MSR_IR) ? 1ULL << 32 : 0) | ((ctx->MSR & MSR_PR) ? 2ULL << 32 : 0);
}

/* A unit found by its address may be used in this mode only if its bytes were fetched and verified in it */
LOOP_INLINE bool systemUnitValid(const PPCTranslationUnit *unit, uint32_t epoch)
{
    /*
        User and supervisor differ in the epoch only by bit 1. Share a unit once both modes have fetched and
        verified its bytes in this epoch and TLB generation; switching privilege then needs no CRC again.
    */
    return !((unit->ptu_Epoch ^ epoch) & ~2u) &&
           (!(epoch & 1) || (unit->ptu_TLBGeneration == ppc_itlb_generation[(unit->ptu_PPCAddress >> 12) & 31] &&
                             (unit->ptu_TLBVerifiedModes & (1u << ((epoch >> 1) & 1)))));
}
