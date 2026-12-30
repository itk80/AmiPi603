/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define _GNU_SOURCE 1

#define restrict __restrict__

#if PI5_RAMPERF
#include "ramperf.h"
#endif
#include <emu68/List>
#include <emu68/Node>
#include <emu68/LRUCache>

#include <emu68/ppc/fprf.hpp>

#include "PPC.h"
#include "ppc_diagnostics.h"
#if PI5_RAMDIAG
#if !PI5_CONSOLE_MAC || !PI5_WATCH_HOST || !defined(BCM2712) || !PPC_BOARD
#error PI5_RAMDIAG requires a private CM5/Pi5 PMU1 build
#endif
extern "C" {
    alignas(64) uint32_t ramdiag_sample[20];
#if PI5_RAMPERF
    alignas(64) struct RamPerf rd_perf;
#if PI5_BLACKBOX
    alignas(64) struct BlackBox rdbb;
#endif
#endif

}
#endif
#include "A64.h"
#include "intc.h"
#include "disasm.h"
#include "DuffCopy.h"
#include "config.h"
#if PI5_TRANSFER_TRACE
#include <emu68/ppc/transfer_trace.h>
#endif
#include "support.h"
#include "tlsf.h"
#include "spinlock.h"
#include "doorbell.h"
#include "cache.h"
#include "mmu.h"

#if PPC_PERF && PPC_BOARD
extern "C" uint64_t sd_vector_at;
#endif

#define jit_tlsf DO_NOT_USE_jit_tlsf

namespace Emu68::PPC {

LRUCache __used__ cache __attribute__((aligned(64)));
JumpCache jump_cache;

#if !PPC_SYSTEM_MODE
__attribute__((aligned(4096))) uint8_t ppc_tmp_stack[65536];
__attribute__((aligned(4096))) 
#include "boards/ppc_rom.h"
#endif

#if PPC_WATCHDOG
extern "C" void RCWatchToMemory(void);     /* three cache operations, no SIMD */
#endif
#if PPC_PERF
extern "C" uint32_t ppc_pc_ring[128];
#endif

Emu68::List<PPCTranslationUnit> ICache[EMU68_HASHSIZE] __attribute__((aligned(256)));
Emu68::List<TranslationUnitLRU> LRU;
extern TLSF jit_ppc;
extern PPCTranslatorContext local_translator;
extern struct PPCLocalState *local_state;

PPCTranslationUnit *ppcVerifyUnit(PPCTranslationUnit *unit);
PPCTranslationUnit *PPC_GetTranslationUnit(uint32_t *ppccodeptr);

register uint32_t PC __asm__("w18");
register void (*ARMCode)() __asm__("x12");

void loadContext(struct PPCState *ctx)
{
    __asm__ volatile("mov " CTX_POINTER_ASM ", %0\n"::"r"(ctx));

    __asm__ volatile("mov " CTX_INSN_COUNT_ASM ", %0"::"r"(ctx->INSN_COUNT));
    __asm__ volatile("mov " REG_FPSCR_ASM ", %w0"::"r"(ctx->FPSCR));

    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[0]),"i"(INT_REG_MAPPING[1]),"m"(ctx->GPR[0]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[2]),"i"(INT_REG_MAPPING[3]),"m"(ctx->GPR[2]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[4]),"i"(INT_REG_MAPPING[5]),"m"(ctx->GPR[4]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[6]),"i"(INT_REG_MAPPING[7]),"m"(ctx->GPR[6]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[8]),"i"(INT_REG_MAPPING[9]),"m"(ctx->GPR[8]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[10]),"i"(INT_REG_MAPPING[11]),"m"(ctx->GPR[10]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[12]),"i"(INT_REG_MAPPING[13]),"m"(ctx->GPR[12]));

    __asm__ volatile("ldr w%0, %1"::"i"(INT_REG_MAPPING[LRn]),"m"(ctx->LR));
    __asm__ volatile("ldr w%0, %1"::"i"(INT_REG_MAPPING[CTRn]),"m"(ctx->CTR));
    __asm__ volatile("ldr w%0, %1"::"i"(REG_PC),"m"(ctx->PC));

    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR14_VN),"r"(&ctx->GPR[14]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR18_VN),"r"(&ctx->GPR[18]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR22_VN),"r"(&ctx->GPR[22]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR26_VN),"r"(&ctx->GPR[26]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR30_VN),"r"(&ctx->GPR[30]));

    /* FPU part... */
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR0),"i"(REG_FPR1),"m"(ctx->FPR[0]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR2),"i"(REG_FPR3),"m"(ctx->FPR[2]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR4),"i"(REG_FPR5),"m"(ctx->FPR[4]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR6),"i"(REG_FPR7),"m"(ctx->FPR[6]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR8),"i"(REG_FPR9),"m"(ctx->FPR[8]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR10),"i"(REG_FPR11),"m"(ctx->FPR[10]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR12),"i"(REG_FPR13),"m"(ctx->FPR[12]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR29),"i"(REG_FPR30),"m"(ctx->FPR[29]));
    __asm__ volatile("ldr d%0, %1"::"i"(REG_FPR31),"m"(ctx->FPR[31]));
}

void saveContext(struct PPCState *ctx)
{
    __asm__ volatile("mov x1, " CTX_INSN_COUNT_ASM "; str x1, %0"::"m"(ctx->INSN_COUNT):"x1");
    __asm__ volatile("mov w1, " REG_FPSCR_ASM "; str w1, %0":"=m"(ctx->FPSCR)::"x1");

    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[0]),"i"(INT_REG_MAPPING[1]),"m"(ctx->GPR[0]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[2]),"i"(INT_REG_MAPPING[3]),"m"(ctx->GPR[2]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[4]),"i"(INT_REG_MAPPING[5]),"m"(ctx->GPR[4]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[6]),"i"(INT_REG_MAPPING[7]),"m"(ctx->GPR[6]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[8]),"i"(INT_REG_MAPPING[9]),"m"(ctx->GPR[8]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[10]),"i"(INT_REG_MAPPING[11]),"m"(ctx->GPR[10]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[12]),"i"(INT_REG_MAPPING[13]),"m"(ctx->GPR[12]));

    __asm__ volatile("str w%0, %1"::"i"(INT_REG_MAPPING[LRn]),"m"(ctx->LR));
    __asm__ volatile("str w%0, %1"::"i"(INT_REG_MAPPING[CTRn]),"m"(ctx->CTR));
    __asm__ volatile("str w%0, %1"::"i"(REG_PC),"m"(ctx->PC));

    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR14_VN),"r"(&ctx->GPR[14]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR18_VN),"r"(&ctx->GPR[18]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR22_VN),"r"(&ctx->GPR[22]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR26_VN),"r"(&ctx->GPR[26]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR30_VN),"r"(&ctx->GPR[30]));

    /* FPU part... */
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR0),"i"(REG_FPR1),"m"(ctx->FPR[0]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR2),"i"(REG_FPR3),"m"(ctx->FPR[2]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR4),"i"(REG_FPR5),"m"(ctx->FPR[4]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR6),"i"(REG_FPR7),"m"(ctx->FPR[6]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR8),"i"(REG_FPR9),"m"(ctx->FPR[8]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR10),"i"(REG_FPR11),"m"(ctx->FPR[10]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR12),"i"(REG_FPR13),"m"(ctx->FPR[12]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR29),"i"(REG_FPR30),"m"(ctx->FPR[29]));
    __asm__ volatile("str d%0, %1"::"i"(REG_FPR31),"m"(ctx->FPR[31]));

    // Resolve only after all live guest registers have been saved. C observers see architectural FPSCR.
    if (ctx->fprf_pending) {
        ctx->FPSCR = (ctx->FPSCR & ~0x0001f000u) |
                     (classifyFPRF(ctx->fprf_result, ctx->fprf_pending) << 12);
        ctx->fprf_pending = 0;
        __asm__ volatile("mov " REG_FPSCR_ASM ", %w0"::"r"(ctx->FPSCR));
    }
}

static __used__ void PrintContext(struct PPCState *ppc)
{
    kprintf("[PPC] PPC Context: ");

    for (int i=0; i < 32; i++) {
        if (i % 4 == 0)
            kprintf("\n[PPC] ");
        kprintf("   r%02d = 0x%08x", i, BE32(ppc->GPR[i]));
    }
    kprintf("\n[PPC]\n[PPC] ");

    kprintf("   PC = 0x%08x     LR = 0x%08x ", BE32(ppc->PC), BE32(ppc->LR));
    kprintf("\n[PPC] ");
    kprintf("   CR = 0x%08x    CTR = 0x%08x   XER = 0x%08x\n", BE32(ppc->CR), BE32(ppc->CTR), BE32(ppc->XER));
    
    kprintf("[PPC]\n[PPC] ");

    for (int i=0; i < 32; i++) {
        union {
            double d;
            uint64_t u64;
            uint32_t u[2];
        } u;
        if ((i != 0) && ((i & 1) == 0))
            kprintf("\n[PPC] ");
        u.u64 = ppc->FPR_u64[i];
        kprintf("   fr%02d = %08x%08x (%f)", i, u.u[0], u.u[1], u.d);
    }
    kprintf("\n[PPC]\n[PPC]    SRR0 = 0x%08x   SRR1 = 0x%08x   MSR = 0x%08x\n", BE32(ppc->SRR0), BE32(ppc->SRR1), BE32(ppc->MSR));
    kprintf("[PPC]    SPRG = { 0x%08x, 0x%08x, 0x%08x, 0x%08x,\n", BE32(ppc->SPRG[0]), BE32(ppc->SPRG[1]), BE32(ppc->SPRG[2]), BE32(ppc->SPRG[3]));
    kprintf("[PPC]             0x%08x, 0x%08x, 0x%08x, 0x%08x }\n", BE32(ppc->SPRG[4]), BE32(ppc->SPRG[5]), BE32(ppc->SPRG[6]), BE32(ppc->SPRG[7]));
}

#if PPC_SYSTEM_MODE
#include <emu68/ppc/system_loop.hpp>
#endif

static inline uint32_t * FindUnitQuick()
{
#if EMU68_USE_LRU
    uint32_t *code = cache.findBlock(LRU_KEY(PC));

    if (likely(code != NULL)) {
#if PPC_SYSTEM_MODE
        const auto *unit = (const PPCTranslationUnit *)
            (((uintptr_t)code & ~0x0000001000000000ULL) - sizeof(PPCTranslationUnit));

        if (unlikely(!systemUnitValid(unit, GET_EPOCH()))) {
            /* The slow path reinserts this key; leave no duplicate pointing at a unit later freed. */
            cache.invalidateByAddress(LRU_KEY(PC));
            return nullptr;
        }
#endif
        return code;
    }
#endif

    union {
        struct {
            uint32_t    ptu_Epoch;          /* 16: 2 x 4 bytes - first 32-bit epoch incremented after every cache flush */
            uint32_t    ptu_PPCAddress;     /*                   followed by 32-bit PPC entry address */
        };
        uint64_t        ptu_Key;            /*     1 x 8 bytes - match key, the two above combined */
    } u;

    u.ptu_Epoch = GET_EPOCH();
    u.ptu_PPCAddress = PC;

    [[maybe_unused]] uint64_t key = u.ptu_Key;

    /* Perform search */
    uint32_t hash = (PC >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    Emu68::List<PPCTranslationUnit> &bucket = ICache[hash];

    /* Go through the list of translated units */
    for(auto node: bucket)
    {
        /* Check if unit is found */
#if PPC_SYSTEM_MODE
        if (node->ptu_PPCAddress == PC && systemUnitValid(node, u.ptu_Epoch))
#else
        if (node->ptu_Key == key)
#endif
        {
            /* Tell CPU we are going to execute the code soon, give it time to prefetch eventually */
            asm volatile ("prfm plil1keep, [%0]"::"r"(node->ptu_HostEntryPoint));

#if EMU68_USE_LRU
            cache.insertBlock(LRU_KEY(node->ptu_PPCAddress), (uint32_t*)node->ptu_HostEntryPoint);
#endif
            return (uint32_t *)(node->ptu_HostEntryPoint);
        }
    }

    return nullptr;
}

static inline struct PPCState *getCTX()
{
    struct PPCState *ctx;
    __asm__ volatile("mov %0, " CTX_POINTER_ASM:"=r"(ctx));
    return ctx;
}

void PPCMainLoop()
{
    struct PPCState *ctx = GET_HOST_CTX();
#if EMU68_PPC_CHAINING
    ChainSlot *slot = nullptr;
    uint64_t slot_epoch = 0;
#endif

    cache.invalidateAll();
    jump_cache.invalidateAll();

    loadContext(ctx);

    /* The JIT loop is running forever */
    while(1)
    {   
        ctx = GET_HOST_CTX();

#if PPC_SYSTEM_MODE
        systemTurn(ctx);
#endif

#if !defined(PISTORM_ANY_MODEL) && !PPC_SYSTEM_MODE
        if (unlikely(PC == 0)) {
            saveContext(ctx);
            return;
        }
#endif

        /* If any interrupts are pending */
        if (unlikely(ctx->INT64))
        {
            if (unlikely(ctx->INT.RESET)) {
                __asm__ volatile("clrex" ::: "memory");
                ctx->INT64 = 0ULL;
                saveContext(ctx);
                return;
            }

            uint32_t vector = 0;

#if PPC_SYSTEM_MODE
            uint32_t srr1_bits = 0;

            vector = systemRequests(ctx, srr1_bits);

            if (vector) {
                /* Synchronous, goes before the interrupts */
            }
            else
#endif
            /* Check flags by the priority */
            if (ctx->INT.EXT) {
                if (ctx->MSR & MSR_EE) {
                    vector = 0x500;
                }
#if PPC_SYSTEM_MODE
                systemInterrupt(ctx, vector);
#endif
            }
            else if (ctx->INT.DEC) {
                if (ctx->MSR & MSR_EE) {
                    ctx->INT.DEC = 0;
                    vector = 0x900;
                }
#if PPC_SYSTEM_MODE
                systemInterrupt(ctx, vector);
#endif
            }

#if !PPC_BRIDGE
            /* On the board the flag is the level of the interrupt line, the board lowers it */
            if (vector == 0x500) ctx->INT.EXT = 0;
#endif

            if (vector) {
                /*
                    An interrupt may lead to a task switch in the PPC kernel. Drop any
                    open lwarx reservation, otherwise a stwcx. of the next task can
                    succeed against the interrupted task's reservation. The PowerPC
                    architecture allows a reservation to be lost at any time; an
                    interrupted lwarx/stwcx. loop simply retries.
                */
                __asm__ volatile("clrex" ::: "memory");

#if PPC_SYSTEM_MODE
                PC = systemException(ctx, vector, srr1_bits);
#else
                /* 
                    When entering interrupt or exception:
                    - remember PC and MSR in SRR0 and SRR1
                    - clear almost all MSR flags, keep IP and ILE
                    - copy ILE bit to LE bit
                    - if IP is set, put vector into 0xfff0xxxx space
                    - Load PC with new address
                */

                /* Store SRR1 (MSR) and SRR0 (PC) */
                ctx->SRR0 = PC;
                ctx->SRR1 = ctx->MSR;

                /* IP == 1 -> use high vectors, low vectors otherwise */
                if (ctx->MSR & MSR_IP) {
                    vector |= 0xfff00000;
                }

                /* MSR is almost entirely cleared, keep IP and ILE */
                ctx->MSR &= MSR_IP | MSR_ILE;

                /* Normally ILE should be copied to LE to set endian mode. we ignore that */
                //ctx->MSR |= (ctx->MSR >> 16) & 1;

                /* Set PC to new vector */
                PC = vector;
#endif
            }
        }

#if PPC_SYSTEM_MODE
        systemApplyMSR(ctx);
#endif

        /* Find unit in the hashtable based on the PC value */
        uint32_t *code = FindUnitQuick();

        /* Unit does not exist? It has to be verified or translated first */
        if (unlikely(code == NULL))
        {
            /* If we are that far there was no JIT unit found */
#if PPC_PERF
            { extern uint32_t ppc_perf[12]; ppc_perf[8]++; }
#endif
            saveContext(ctx);
#if PPC_PERF
            uint64_t slow_t0; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(slow_t0));
#endif

            uint32_t copyPC = getCTX()->PC;
#if PPC_IRQ_SPANS
            const uint64_t jitStart = ppcSpanStart();
#endif

#if PPC_SYSTEM_MODE
            /* Translate the address of the code. On failure the exception is pending and taken in the next round */
            if (!PPCMMUFetch(getCTX(), copyPC)) {
#if PPC_IRQ_SPANS
                ppcSpanEnd(jitStart, PPC_SPAN_JIT, copyPC);
#endif
#if PPC_PERF
                { extern uint64_t ppc_time[4]; extern uint32_t ppc_time_n[4]; uint64_t t1; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t1)); ppc_time[0] += t1 - slow_t0; ppc_time_n[0]++; }
#endif
                loadContext(GET_HOST_CTX());
                continue;
            }
#endif

            /* Perform search without testing Epoch */
            PPCTranslationUnit *node = nullptr;
            uint32_t hash = (copyPC >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
            auto bucket = &ICache[hash];

            /* Go through the list of translated units */
            for(auto n: *bucket)
            {
                /* Check if unit is found */
                if (n->ptu_PPCAddress == copyPC)
                {
                    /* Node found, most likely Epoch broken */
                    {
#if PPC_PERF
                        extern uint32_t ppc_perf[12], ppc_verified[32][3];
                        uint32_t *v = ppc_verified[ppc_perf[9]++ & 31];
                        v[0] = copyPC; v[1] = n->ptu_Epoch; v[2] = GET_EPOCH();
#endif
                    }
                    node = ppcVerifyUnit(n);
#if PI5_RAMCOST
                    if (node) rd_inc(RD_REUSE);
#endif
                    break;
                }
            }

            if (node == NULL) {
                /* Get the code. This never fails */
#if PPC_PERF
                { extern uint32_t ppc_perf[12]; ppc_perf[10]++; }
#endif

#if PI5_TRANSFER_TRACE
                uint32_t started = tr_now();
#endif
                node = PPC_GetTranslationUnit((uint32_t *)(uintptr_t)copyPC);
#if PI5_TRANSFER_TRACE
                uint32_t elapsed=tr_now()-started;
                xfer.jit++; xfer.jit_ticks += elapsed;
                if (xfer.step && elapsed>xfer.stats[3]) {
                    xfer.stats[3]=elapsed;
                    xfer.stats[4]=node->ptu_CompileTime;
                    xfer.stats[5]=node->ptu_VerifyTime;
                    xfer.stats[6]=node->ptu_PPCInsnCnt;
                }
#endif

            }

#if EMU68_USE_LRU
            cache.insertBlock(LRU_KEY(node->ptu_PPCAddress), (uint32_t *)node->ptu_HostEntryPoint);
#endif
#if PPC_SYSTEM_MODE
            /* Back from the fetch window to the address space of data */
            PPCMMUSelect(getCTX());
#endif
#if PPC_PERF
            { extern uint64_t ppc_time[4]; extern uint32_t ppc_time_n[4]; uint64_t t1; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t1)); ppc_time[0] += t1 - slow_t0; ppc_time_n[0]++; }
#endif
#if PPC_IRQ_SPANS
            ppcSpanEnd(jitStart, PPC_SPAN_JIT, copyPC);
#endif
            /* Load CPU context */
            loadContext(GET_HOST_CTX());

            code = (uint32_t *)node->ptu_HostEntryPoint;
        }

#if EMU68_PPC_CHAINING
        /*
            Previous unit was left through a chained exit. If the epoch has not changed since then
            (the unit with the slot still exists) and the exit leads here, link it with this unit.
        */
        if (slot != nullptr && slot_epoch == ctx->JIT_EPOCH && slot->cs_PPCAddress == PC)
        {
            slot->cs_HostEntry = (uintptr_t)code;
            slot->cs_Epoch = slot_epoch;
        }
        /* The target of the exit was not known, let the code find it in the jump cache next time */
        else if (slot == nullptr)
        {
            jump_cache.insert(ctx->JIT_EPOCH, PC, code);
        }
#endif

        /* Load entry point into x12 and call the code */
        ARMCode = (void (*)())code;
        ARMCode();

#if EMU68_PPC_CHAINING
        /*
            A chained exit which could not use its link has left the address of its slot in x12, with
            bit 0 set. The code is executed from a read only mapping, clear the executable region bit.
        */
        slot = nullptr;
        if ((uintptr_t)ARMCode & 1)
        {
            slot = (ChainSlot *)((uintptr_t)ARMCode & ~0x0000001000000001ULL);
            slot_epoch = GET_HOST_CTX()->JIT_EPOCH;
        }
#endif
    }
}

uint64_t arm_cycle_counter_start;

} // Emu68::PPC

spinlock_t PPCStart;

extern "C" void InitPPC()
{
    /* Init spinlock as busy */
    PPCStart.lock = 1;

    kprintf("[PPC] InitPPC()\n");

    kprintf("[PPC] Setting up LRU\n");

    kprintf("[PPC] LRU Cache @ %p\n", &Emu68::PPC::cache);

    kprintf("[PPC] Setting up ICache\n");

    /* Not from jit_ppc: the buffer has to survive jit_ppc.reset() */
    Emu68::PPC::local_translator.tc_CodeStart = (uint32_t *)tlsf_malloc_aligned(tlsf, (JCCB_INSN_DEPTH_MASK + 1) * 16 * 64, 64);
    kprintf("[PPC] Temporary code at %p\n", Emu68::PPC::local_translator.tc_CodeStart);
    Emu68::PPC::local_state = (struct Emu68::PPC::PPCLocalState *)tlsf_malloc(tlsf, sizeof(Emu68::PPC::PPCLocalState)*(JCCB_INSN_DEPTH_MASK + 1)*2);
    kprintf("[PPC] ICache array at %p\n", Emu68::PPC::ICache);

#if !PPC_SYSTEM_MODE
    kprintf("[PPC] Mapping PPC ROM at 0x%08x - 0x%08x\n", 0xfff00000, 0xfff00000 + Emu68::PPC::ppc_rom_img_len - 1);
    kprintf("[PPC] Mapping PPC boot stack at 0x%08x - 0x%08x\n", 0xfff00000 - sizeof(Emu68::PPC::ppc_tmp_stack), 0xfff00000 - 1);
    mmu_map(mmu_virt2phys((uintptr_t)Emu68::PPC::ppc_rom_img), 0xfff00000, Emu68::PPC::ppc_rom_img_len, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
    mmu_map(mmu_virt2phys((uintptr_t)Emu68::PPC::ppc_tmp_stack), 0xfff00000 - sizeof(Emu68::PPC::ppc_tmp_stack), sizeof(Emu68::PPC::ppc_tmp_stack), MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
#endif
}


extern struct M68KState * volatile __m68k_state;
uint32_t ppc_boot_addr;

#if EMU68_HOUSEKEEPER_STATS
volatile uint64_t* ppc_counter_addr;
#endif

static struct Emu68::PPC::PPCState * volatile g_ppc_state = nullptr;
static volatile uint32_t g_ppc_running = 0u;
static volatile uint32_t g_ppc_paused  = 0u;
static volatile uint32_t g_ppc_resume  = 0u;

extern "C" void PPC_PauseForReset(void)
{
    if (!__atomic_load_n(&g_ppc_running, __ATOMIC_ACQUIRE) || !g_ppc_state) {
        return;
    }
    __atomic_store_n(&g_ppc_paused, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ppc_resume, 0u, __ATOMIC_RELEASE);
    g_ppc_state->INT.RESET = 1u;
    __asm__ volatile("dsb sy; sev" ::: "memory");

    uint64_t frq, t0, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    uint64_t limit = frq / 5ULL; /* 200 ms safety timeout */
    while (!__atomic_load_n(&g_ppc_paused, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        if ((now - t0) >= limit) {
            kprintf("[PPC] WARNING: PauseForReset timeout!\n");
            break;
        }
        __asm__ volatile("yield");
    }
}

extern "C" void PPC_ResumeAfterReset(void)
{
    /*
        Drop a PPC request still pending from before the reset. Only the interrupt server of
        powerpc.library clears it, and that one does not exist yet in the rebooting system.
        There is no M68k state yet when the Amiga is reset during early boot.
    */
    if (__m68k_state) {
        __m68k_state->INTF.PPC = 0;
    }

    if (!__atomic_load_n(&g_ppc_paused, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_store_n(&g_ppc_paused, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ppc_resume, 1u, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy; sev" ::: "memory");
}

extern "C" void StartupPPC()
{
    static struct Emu68::PPC::PPCState ppc;
    bool first_boot = true;
    uint64_t next_epoch = 0ULL;

#if EMU68_HOUSEKEEPER_STATS
    ppc_counter_addr = &ppc.IDLE_TIME;
#endif

    extern uint16_t *framebuffer;
    extern uint32_t pitch;
    extern uint32_t fb_width;
    extern uint32_t fb_height;

    g_ppc_state = &ppc;

    for (;;) {
        /* Init PPCState */
        bzero(&ppc, sizeof(ppc));
        ppc.JIT_EPOCH = next_epoch;
#if PPC_SYSTEM_MODE
        ppc.JIT_EPOCH &= ~(3ULL << 32);     /* starts without translation, see system_mode.hpp */
#endif
#if PPC_BOARD
        __atomic_store_n(&ppc_diagnostic_msr, &ppc.MSR, __ATOMIC_RELEASE);
#endif

        /* Init FPR with NAN */
        for (int fp=0; fp < 32; fp++) {
            ppc.FPR_u64[fp] = 0x7fffffffffffffffULL;
        }

        ppc.MSR = PPC_SYSTEM_MODE ? MSR_IP : MSR_IP | MSR_RI;

        ppc.JIT_CACHE_TOTAL = Emu68::PPC::jit_ppc.total_size();
        ppc.JIT_CACHE_FREE = Emu68::PPC::jit_ppc.free_size();
        ppc.JIT_UNIT_COUNT = 0;
        ppc.JIT_CONTROL = 0;
        ppc.JIT_CONTROL |= (EMU68_M68K_INSN_DEPTH & JCCB_INSN_DEPTH_MASK) << JCCB_INSN_DEPTH;
        ppc.JIT_CONTROL |= (EMU68_BRANCH_INLINE_DISTANCE & JCCB_INLINE_RANGE_MASK) << JCCB_INLINE_RANGE;
        ppc.JIT_CONTROL |= (EMU68_MAX_LOOP_COUNT & JCCB_LOOP_COUNT_MASK) << JCCB_LOOP_COUNT;
        ppc.JIT_CONTROL2 = 0;

        ppc.JUMP_CACHE = Emu68::PPC::jump_cache.getTargets();

        /* Start at reset vector */
        ppc.PC = 0xfff00100;

        /* Set PPC context pointer */
        __asm__ volatile("mov " CTX_POINTER_ASM ", %0\n"::"r"(&ppc));

#if PPC_BRIDGE
        /* The board starts the PPC, and resets it later: see PPCBridgeEvents() */
        Emu68::PPC::PPCBridgeInit(&ppc);
        kprintf("[PPC] Starting up!\n");
#else
        if (first_boot) {
            kprintf("[PPC] Waiting for startup\n");
            spinlock_acquire(&PPCStart);
            kprintf("[PPC] Starting up!\n");
        } else {
            kprintf("[PPC] Restarting after Amiga reset...\n");
        }
#endif

        ppc.GPR[3] = BE32((uint32_t)(intptr_t)framebuffer);
        ppc.GPR[4] = BE32((uint32_t)fb_width);
        ppc.GPR[5] = BE32((uint32_t)fb_height);
        ppc.GPR[6] = BE32((uint32_t)pitch);
        ppc.CTR = BE32((uint32_t)ppc_boot_addr);

        if (first_boot) {
            Emu68::PPC::PrintContext(&ppc);

#if PPC_SYSTEM_MODE
            Emu68::PPC::PPCMMUInit(&ppc);
#endif

            /* It is time to enable the non-secure physical timer on GIC, if available */
            if (gic_available()) {
                gic_local_init();
                gic_set_priority(GIC_PPI_NPTIMER, 0x80);
                gic_irq_eanble(GIC_PPI_NPTIMER);
            }

            /* Get arm cycle counter on start - debug only, can go away later */
            __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(Emu68::PPC::arm_cycle_counter_start));
            first_boot = false;
        }

        /* Chain pointers to flag causing interrupt on the counterpart */
        /* The 68k may not be set up yet: the board starts the PPC core at once, and does not use these */
        if (__m68k_state) {
            __m68k_state->PPC_EE_FLAG = &ppc.INT.EXT;
            ppc.M68K_FLAG = &__m68k_state->INTF.PPC;
        }

        /* Enable external interrupts on ARM - it doesn't mean PPC will get them */
        __asm__ volatile("msr daifclr, #7");

#if PPC_BRIDGE
        uint64_t daif;
        __asm__ volatile("mrs %0, DAIF":"=r"(daif));
        kprintf("[PPC] interrupts enabled on the PPC core, DAIF=%x\n", (uint32_t)daif);
#else
        /* With the board a reset of the Amiga goes through the board, PPC_PauseForReset() has nothing to do then */
        __atomic_store_n(&g_ppc_running, 1u, __ATOMIC_RELEASE);
#endif
        Emu68::PPC::PPCMainLoop();
        __atomic_store_n(&g_ppc_running, 0u, __ATOMIC_RELEASE);

        /* Mask ARM IRQs while parked for Amiga warm reset */
        __asm__ volatile("msr daifset, #7");
        next_epoch = ppc.JIT_EPOCH + 1ULL;

        Emu68::PPC::jit_ppc.reset();
        Emu68::PPC::LRU.clear();
        for(auto &b: Emu68::PPC::ICache) {
            b.clear();
        }

        __atomic_store_n(&g_ppc_paused, 1u, __ATOMIC_RELEASE);
        __asm__ volatile("dsb sy; sev" ::: "memory");
        while (!__atomic_load_n(&g_ppc_resume, __ATOMIC_ACQUIRE)) {
            __asm__ volatile("wfe");
        }
        __atomic_store_n(&g_ppc_resume, 0u, __ATOMIC_RELEASE);
    }
}

extern "C" void PPCReportInterrupt(int interrupt)
{
    struct Emu68::PPC::PPCState * ctx = Emu68::PPC::GET_HOST_CTX();

    switch (interrupt)
    {
        case 0x900:
#if PPC_VIRTUAL_DEC
            if (ctx->dec.scale) {
                uint64_t now;
                __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
#if PPC_IRQ_TIMING || PI5_RAMPERF
                const uint64_t due = ctx->dec.deadline;
#endif
                if (ctx->dec.expire(now)) {
#if PI5_RAMPERF
                    if (!ctx->INT.DEC) rd_deadline(due);
#endif

#if PPC_IRQ_TIMING
                    if (!ctx->INT.DEC) {
                        ppc_dec_due = due;
#if PPC_IRQ_SPANS
                        ppcIrqSeen(&ppc_irq_dec, due, now, PPC_IRQ_TIMER);
#endif
                    }
#endif
                    ctx->INT.DEC = 1;
                }
                __asm__ volatile("msr CNTP_CVAL_EL0, %0; msr CNTP_CTL_EL0, %1; isb"
                                 :: "r"(ctx->dec.deadline), "r"(1ULL) : "memory");
            }
#else
            ctx->INT.DEC = 1;
#endif
            break;
        case 0x500:
            ctx->INT.EXT = 1;
            break;
    }
}

#if PPC_SYSTEM_MODE
/* No ROM of Emu68 in system mode, the board has its own. start.c keeps the same room free at the top of memory */
uint32_t powerpc_rom_size = 0x80000;
uint32_t powerpc_stack_size = 65536;
#else
uint32_t powerpc_rom_size = sizeof(Emu68::PPC::ppc_rom_img);
uint32_t powerpc_stack_size = sizeof(Emu68::PPC::ppc_tmp_stack);
#endif