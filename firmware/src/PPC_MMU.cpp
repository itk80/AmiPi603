/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Address translation of the 603e in system mode.

    The truth is kept in software: BAT registers, segment registers and the TLB loaded by tlbld/tlbli. The AArch64
    page tables of the PPC core are only a cache of it. Translated code reaches memory at the PPC effective address,
    a hit costs nothing. An access without a mapping aborts, the handler either adds the mapping and repeats the
    access, or raises the PPC exception (DSI, TLB miss) through the exit stub of the instruction.

    There are four trees: real mode, data in supervisor mode, data in user mode, and a window for the translator
    to fetch code through. Each has its own ASID, so a change of MSR[IR,DR,PR] is a write to TTBR0.
*/

#define restrict __restrict__


#if PI5_RAMPERF
#include "ramperf.h"
#endif
#include "config.h"
#if !PPC_ENGINE_OWN
#include <emu68/LRUCache>
#endif
#if PI5_TRANSFER_TRACE
#include <emu68/ppc/transfer_trace.h>
#endif

#if !PPC_ENGINE_OWN
#include <emu68/ppc/fault_search.hpp>
#endif
#if PI5_MMU_PROFILE
#include <emu68/ppc/mmu_profile.hpp>
static Pi5MmuProfile pi5_mmu;
extern "C" uint32_t pi5_mmu_query(unsigned selector) { return pi5_mmu.query(selector); }
extern "C" void pi5_mmu_chip(uint32_t addr, int size, int write, uint32_t value) { pi5_mmu.chip(addr, size, write, value); }
#endif
#if PPC_ENGINE_OWN
#include "ppc/machine.h"
extern "C" {
#define PPC_NO_LIBC_DECLS
#include "ppc/ppc.h"
}
#else
#include "PPC.h"
#include "A64.h"
#endif
#include "support.h"
#include "mmu.h"
#include "globals.h"
#include "devicetree.h"
#include "tlsf.h"

#if PPC_SYSTEM_MODE

extern "C" { extern volatile uint32_t ppc_watch_ea; }     /* write watch, see PPCDataAbortBody */

namespace Emu68::PPC {

#if !PPC_ENGINE_OWN
extern LRUCache cache;
extern TLSF jit_ppc;
#endif

enum { ROOT_REAL, ROOT_DSUP, ROOT_DUSER, ROOT_FETCH, ROOT_COUNT };

/* The TTBR0 values and the index of the loaded tree are in PPCState (MMU_TTBR, MMU_ROOT), the main loop switches inline */
static uint64_t *roots;

/*
    The emulator itself reaches the peripherals of the Pi at these addresses. They are mapped 1:1 in the real mode
    tree only: interrupt handlers, which cannot take an abort, switch to that tree (IRQHandler). Elsewhere a page
    the emulator touches is mapped 1:1 on demand and shadows the PPC translation of that page until the next unmap.
*/
static const uint64_t PIN_START = 0xf2000000, PIN_END = 0xff000000;

extern "C" uint64_t ppc_real_ttbr;

static const uint64_t SZ_4K = 0x1000, SZ_4G = 0x100000000ULL;

/* Diagnostics: accesses of the emulator itself which got a 1:1 page in a tree of the guest */
static uint32_t own_count, own_last;
static uint64_t own_elr;
static struct { uint32_t page; uint32_t root; uint64_t elr; } own_pages[16];

void PPCMMUOwnPages()
{
    kprintf("[PPC] own 1:1 pages in guest trees: %d\n", own_count);
    for (uint32_t i=0; i < 16 && i < own_count; i++)
        kprintf("[PPC]   %08x tree %d from %p\n", own_pages[i].page, own_pages[i].root, (void *)own_pages[i].elr);
}

struct TLBEntry {
    uint32_t cmp;       /* As DCMP/ICMP: valid bit, VSID, API. 0 if empty */
    uint32_t epn;       /* Page index of the effective address, without the segment */
    uint32_t rpa;       /* As RPA: RPN, R, C, WIMG, PP */
};

static constexpr uint32_t DTLB_SETS = 1u << PPC_TLB_SETS_LOG2;
static constexpr uint32_t ITLB_SETS = 1u << PPC_ITLB_SETS_LOG2;
/* Consecutive banks keep reset and the victim index common. Both offsets preserve the low five class bits. */
static TLBEntry tlb[DTLB_SETS + ITLB_SETS][PPC_TLB_WAYS];
static uint8_t tlb_victim[DTLB_SETS + ITLB_SETS];
uint32_t ppc_itlb_generation[32];

static inline uint32_t tlbSet(uint32_t ea, bool instr)
{
    const uint32_t page = ea >> 12;
    return instr ? DTLB_SETS + (page & (ITLB_SETS - 1)) : page & (DTLB_SETS - 1);
}

#if PPC_TLB_SPARSE_INVALIDATE == 2
/* One bit per physical set. The bank offset is a multiple of 32 and
   preserves the class. A stale bit is harmless until the next tlbie. */
static constexpr unsigned TLB_CLASS_WORDS = ((DTLB_SETS + ITLB_SETS) / 32 + 63) / 64;
static uint64_t tlb_loaded[32][TLB_CLASS_WORDS];
#elif PPC_TLB_SPARSE_INVALIDATE
/* One bit covers the same relative slot in both banks. Replacements can leave extra bits until tlbie. */
static constexpr unsigned TLB_MAX_SETS = DTLB_SETS > ITLB_SETS ? DTLB_SETS : ITLB_SETS;
static constexpr unsigned TLB_CLASS_WORDS = ((TLB_MAX_SETS / 32) * PPC_TLB_WAYS + 63) / 64;
static uint64_t tlb_loaded[32][TLB_CLASS_WORDS];
#endif

struct Access {
    uint32_t pa;
    uint32_t span;      /* Size of the block translated the same way, 0 if the whole address space */
    bool writable;
    bool own;           /* An address of the emulator itself, not of the PPC guest */
    /* Exception, if the translation failed */
    uint32_t vec, srr1, dsisr, cmp, hash1, hash2;
};

enum { READ, WRITE, FETCH };

static int protection(Access *a, int kind)
{
    if (kind == FETCH) {
        a->vec = 0x400;
        a->srr1 = 0x08000000;
    } else {
        a->vec = 0x300;
        a->dsisr = 0x08000000 | (kind == WRITE ? 0x02000000 : 0);
    }
    return -1;
}

/* BAT, then segment register and TLB. Rules: PEM 32-bit chapter 7, MPC603e UM chapter 5. Tested by tests/t05sys */
static int translate(struct PPCState *ctx, uint32_t ea, int kind, Access *a)
{
    const uint32_t msr = ctx->MSR;
    const bool pr = msr & MSR_PR;
    const bool instr = kind == FETCH;

    a->vec = 0;
    a->srr1 = 0;
    a->own = false;

    if (!(msr & (instr ? MSR_IR : MSR_DR))) {
        a->pa = ea;
        a->span = 0;
        a->writable = true;
        return 0;
    }

    const uint32_t *bat = instr ? ctx->IBAT : ctx->DBAT;

    for (int i=0; i < 4; i++)
    {
        const uint32_t upper = bat[2 * i], lower = bat[2 * i + 1];
        const uint32_t mask = ~(((upper >> 2) & 0x7ff) << 17) & 0xfffe0000;

        if ((upper & (pr ? 1 : 2)) && (ea & mask) == (upper & mask))
        {
            const uint32_t pp = lower & 3;

            if (pp == 0 || (kind == WRITE && pp != 2))
                return protection(a, kind);

            a->pa = (lower & mask) | (ea & ~mask);
            a->span = ~mask + 1;
            a->writable = pp == 2;
            return 0;
        }
    }

    const uint32_t sr = ctx->SR[ea >> 28];
    const uint32_t vsid = sr & 0xffffff;
    const bool key = sr & (pr ? 0x20000000 : 0x40000000);

    if (instr && (sr & 0x10000000)) {
        a->vec = 0x400;
        a->srr1 = 0x10000000;
        return -1;
    }

    const uint32_t set = tlbSet(ea, instr);
    const uint32_t cmp = 0x80000000 | (vsid << 7) | ((ea >> 22) & 0x3f);
    const uint32_t epn = ea & 0x0ffff000;
    uint32_t way = tlb_victim[set];
    TLBEntry *e = nullptr;

    for (uint32_t w=0; w < PPC_TLB_WAYS; w++) {
        if (tlb[set][w].cmp == cmp && tlb[set][w].epn == epn) {
            e = &tlb[set][w];
            way = w;
        }
    }

    if (e)
    {
        const uint32_t pp = e->rpa & 3;
        const bool can_read = !(key && pp == 0);
        const bool can_write = key ? pp == 2 : pp != 3;

        if (kind == WRITE ? !can_write : !can_read)
            return protection(a, kind);

        /* A store to a page with C clear takes the store miss again, software has to set C and reload the entry */
        if (kind != WRITE || (e->rpa & 0x80))
        {
            tlb_victim[set] = (way + 1) % PPC_TLB_WAYS;
            a->pa = (e->rpa & 0xfffff000) | (ea & 0xfff);
            a->span = SZ_4K;
            a->writable = can_write && (e->rpa & 0x80);
            return 0;
        }
    }


#if PI5_TRANSFER_TRACE
    if (instr) xfer.itlb++; else xfer.dtlb++;
#endif
    const uint32_t sdr1 = ctx->SDR1;
    const uint32_t hash = (vsid & 0x7ffff) ^ ((ea >> 12) & 0xffff);
    auto pteg = [sdr1](uint32_t h) {
        return (sdr1 & 0xffff0000) | (((h >> 10) & sdr1 & 0x1ff) << 16) | ((h & 0x3ff) << 6);
    };

    a->vec = instr ? 0x1000 : (kind == WRITE ? 0x1200 : 0x1100);
    a->srr1 = (key ? 0x00080000 : 0) | (instr ? 0x00040000 : 0) | ((way & 1) << 17) | (kind == WRITE ? 0x00010000 : 0);
    a->cmp = cmp;
    a->hash1 = pteg(hash);
    a->hash2 = pteg(~hash & 0x7ffff);

    return -1;
}

/* Hand the exception over to the main loop */
static void raise(struct PPCState *ctx, uint32_t ea, const Access &a)
{
#if PI5_MMU_PROFILE
    pi5_mmu.event(a.vec == 0x1000 ? 0 : a.vec == 0x1100 ? 1 : a.vec == 0x1200 ? 2 : a.vec == 0x300 ? 3 : a.vec == 0x400 ? 4 : 14);
#endif
    if (a.vec == 0x300) {
        ctx->DAR = ea;
        ctx->DSISR = a.dsisr;
    } else if (a.vec == 0x600) {
        ctx->DAR = ea;
        ctx->DSISR = ctx->ALIGN_DSISR;
    } else if (a.vec >= 0x1000) {
        (a.vec == 0x1000 ? ctx->IMISS : ctx->DMISS) = ea;
        (a.vec == 0x1000 ? ctx->ICMP : ctx->DCMP) = a.cmp;
        ctx->HASH1 = a.hash1;
        ctx->HASH2 = a.hash2;
    }

    ctx->FAULT_VEC = a.vec;
    ctx->FAULT_SRR1 = a.srr1;
    ctx->INT.FAULT = 1;
}

static void unmapRange(int root, uint64_t start, uint64_t end);

/*
    Map the piece of the shared tree behind a.pa at va, as large as the translation, the shared mapping and the
    alignment allow. Returns the size mapped, 0 if the shared tree has nothing there.
*/
/*
    Where the physical address of the PPC is in the address space of the host, with the descriptor of the shared
    tree for it. On real hardware and for the emulator itself that is the same address. 0 if there is no memory.
*/
static uint64_t hostDesc(const Access &a, uint64_t *host, uint64_t *size, uint32_t *first, uint32_t *last)
{
    *host = a.pa;
    *first = 0;
    *last = 0xffffffff;

#if PPC_BRIDGE
    if (!a.own && !PPCBridgeHost(a.pa, host, first, last))
        return 0;
#endif

    return mmu_user_desc(*host, size);
}

static uint32_t watch_ppage;    /* physical page behind ppc_watch_ea once seen, bit 0 set: every alias of it is watched */

static uint64_t install(int root, uint64_t va, const Access &in)
{
    Access a = in;

    /* Write watch (diagnostics): its page is never writable directly, whoever maps it and under which address */
    const bool watched = ppc_watch_ea && watch_ppage;
    if (ppc_watch_ea && ((((uint32_t)va ^ ppc_watch_ea) & ~0xfffu) == 0 || (watched && ((a.pa ^ watch_ppage) & ~0xfffu) == 0)))
        a.writable = false;

    uint64_t size, host;
    uint32_t first, last;
    uint64_t desc = hostDesc(a, &host, &size, &first, &last);

    if (!desc)
        return 0;

    uint64_t granule = size;

    while (granule > SZ_4K && ((watched && ((a.pa ^ watch_ppage) & ~(granule - 1)) == 0) ||
           (a.span && granule > a.span) || ((va ^ host) & (granule - 1)) ||
           (a.pa & ~(granule - 1)) < first || (a.pa | (granule - 1)) > last))
        granule >>= 9;

    desc += host & (size - 1) & ~(granule - 1);
    desc |= MMU_NG;
    if (!a.writable)
        desc |= MMU_READ_ONLY;

    if (mmu_root_map(roots[root], va & ~(granule - 1), desc, granule) < 0)
    {
        /* Out of tables: everything here is a cache, start over */
        for (int r=ROOT_DSUP; r < ROOT_COUNT; r++)
            unmapRange(r, 0, SZ_4G);
        if (mmu_root_map(roots[root], va & ~(granule - 1), desc, granule) < 0)
            kprintf("[PPC] MMU: out of translation tables for %08x, the access will repeat\n", (uint32_t)va);
    }

    return granule;
}

/* Remove [start, end) and its alias 4GB above (64-bit address arithmetics of translated code). Not for the real mode tree */
static void unmapRange(int root, uint64_t start, uint64_t end)
{
    mmu_root_unmap(roots[root], start, end - start);
    mmu_root_unmap(roots[root], start + SZ_4G, end - start);
}

static void setRoot(struct PPCState *ctx, uint32_t root)
{
    if (root != ctx->MMU_ROOT) {
        __asm__ volatile("msr TTBR0_EL1, %0; isb"::"r"(roots[root]));
        ctx->MMU_ROOT = root;
    }
}

/* Translations of code changed: every translated block has to be verified against the memory again */
#if PPC_PERF
/* Test bench: how often the costly paths are taken. 1-6 MMU operations, 7 all code invalidated, 8 slow lookup,
   9 block verified, 10 block translated, 11 turns of the main loop */
uint32_t ppc_perf[12];
extern "C" { uint32_t ppc_pc_ring[128]; }      /* addresses of sampled turns of the main loop */
/* Test bench: ticks of the ARM timer spent in the slow paths, and how often. 0 slow lookup of a block, 1 MMU operation,
   2 data abort of translated code, 3 access to the board or the bus of the Amiga (part of 2) */
uint64_t ppc_time[4];
uint32_t ppc_time_n[4];
static inline uint64_t perfTicks() { uint64_t t; __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t)); return t; }
struct PerfTimer { int i; uint64_t t0; PerfTimer(int n) : i(n), t0(perfTicks()) {} ~PerfTimer() { extern uint64_t ppc_time[4]; extern uint32_t ppc_time_n[4]; ppc_time[i] += perfTicks() - t0; ppc_time_n[i]++; } };

uint32_t ppc_verified[32][3];   /* the latest verified blocks: address, epoch it had, epoch now */
#endif

static void invalidateCode()
{
#if PI5_RAMPERF
    rd_inc(RD_CODE);
#endif

#if PPC_PERF
    ppc_perf[7]++;
#endif
#if PI5_MMU_PROFILE
    pi5_mmu.event(12);
#endif
#if PPC_ENGINE_OWN
    ppc_flush_all();
#else
    nextUnits(GET_HOST_CTX());
    cache.invalidateAll();
#endif
    unmapRange(ROOT_FETCH, 0, SZ_4G);
}

static void dropDataEntry(struct PPCState *ctx, TLBEntry *e)
{
    if (e->cmp)
    {
        for (uint64_t seg=0; seg < 16; seg++) {
            if ((ctx->SR[seg] & 0xffffff) == ((e->cmp >> 7) & 0xffffff)) {
                unmapRange(ROOT_DSUP, (seg << 28) | e->epn, ((seg << 28) | e->epn) + SZ_4K);
                unmapRange(ROOT_DUSER, (seg << 28) | e->epn, ((seg << 28) | e->epn) + SZ_4K);
            }
        }
    }
    e->cmp = 0;
}

static void dropCodeEntry(struct PPCState *ctx, TLBEntry *e)
{
    if (e->cmp) {
        for (uint64_t seg = 0; seg < 16; seg++) {
            if ((ctx->SR[seg] & 0xffffff) == ((e->cmp >> 7) & 0xffffff)) {
                const uint64_t page = (seg << 28) | e->epn;
                unmapRange(ROOT_FETCH, page, page + SZ_4K);
            }
        }
    }
    e->cmp = 0;
}

extern "C" __attribute__((weak)) int PPCBridgeIO(uint64_t *value, uint64_t *value2, int size, uint64_t far, int write);

/* Operations requested by translated code through PPCState.INT.MMU, operand in MMU_ARG */
void PPCMMUOp(struct PPCState *ctx, uint8_t op)
{
#if PI5_RAMCOST
    const bool fill=op==MMU_OP_TLBLD || op==MMU_OP_TLBLI;
    if (fill) rd_inc(RD_FILLS);
    RdTimer cost(op==MMU_OP_TLBIE ? 0 : fill ? 1 : 3);
#endif
    const uint32_t arg = ctx->MMU_ARG;
    const uint32_t tlbClass = (arg >> 12) & 31;

#if PPC_PERF
    if (op < 7) ppc_perf[op]++;
#endif

    switch (op)
    {
        case MMU_OP_TLBIE:
#if PI5_RAMPERF
            rd_inc(RD_TLBIE);
#endif

#if PI5_MMU_PROFILE
            pi5_mmu.event(5);
            pi5_mmu.invalidate(tlb, DTLB_SETS, ITLB_SETS, tlbClass);
#endif
#if PPC_TLB_SPARSE_INVALIDATE == 2
            for (unsigned word = 0; word < TLB_CLASS_WORDS; ++word) {
                uint64_t &loaded = tlb_loaded[tlbClass][word];
                for (uint64_t bits = loaded; bits; bits &= bits - 1) {
                    const unsigned set = (word * 64 + __builtin_ctzll(bits)) * 32 + tlbClass;
                    if (set < DTLB_SETS) {
                        for (auto &entry : tlb[set])
                            dropDataEntry(ctx, &entry);
                    } else {
                        for (auto &entry : tlb[set])
                            dropCodeEntry(ctx, &entry);
                    }
                }
                loaded = 0;
            }
#elif PPC_TLB_SPARSE_INVALIDATE
            for (unsigned word = 0; word < TLB_CLASS_WORDS; word++) {
                uint64_t &loaded = tlb_loaded[tlbClass][word];
                for (uint64_t bits = loaded; bits; bits &= bits - 1) {
                    const unsigned slot = word * 64 + __builtin_ctzll(bits);
                    const unsigned bank = (slot / PPC_TLB_WAYS) * 32 + tlbClass;
                    const unsigned way = slot % PPC_TLB_WAYS;
                    if (bank < DTLB_SETS)
                        dropDataEntry(ctx, &tlb[bank][way]);
                    if (bank < ITLB_SETS)
                        dropCodeEntry(ctx, &tlb[DTLB_SETS + bank][way]);
                }
                loaded = 0;
            }
#else
            /* A 603e tlbie names one class in both TLBs, irrespective of their host sizes. */
            for (uint32_t bank = tlbClass; bank < DTLB_SETS; bank += 32)
                for (auto &entry : tlb[bank])
                    dropDataEntry(ctx, &entry);
            for (uint32_t bank = tlbClass; bank < ITLB_SETS; bank += 32)
                for (auto &entry : tlb[DTLB_SETS + bank])
                    dropCodeEntry(ctx, &entry);
#endif
            /*
                System-mode units stop at page boundaries. One generation per set therefore guards both lookup
                paths, including blocks whose ITLB entry was replaced, without lists or a global epoch change.
                Fetch mappings are removed on replacement too, so only resident entries need unmapping here.
            */
#if PPC_ENGINE_OWN
            ppc_drop_class(tlbClass);
#else
            if (++ppc_itlb_generation[tlbClass] == 0) {
                /* On wrap, the global epoch prevents an old generation from becoming current again. */
                invalidateCode();
            }
            /* Chained units do not look at the generation */
            nextLinks(ctx);
#endif
            break;

        case MMU_OP_TLBLD:
        case MMU_OP_TLBLI:
        {
            const int instr = op == MMU_OP_TLBLI;
#if PI5_MMU_PROFILE
            pi5_mmu.event(6 + instr);
#endif
            const uint32_t set = tlbSet(arg, instr);
            /* The 603e takes the way from SRR1[WAY] as set by the miss. With more ways than two the choice is ours */
            const uint32_t way = PPC_TLB_WAYS == 2 ? (ctx->SRR1 >> 17) & 1 : tlb_victim[set];
            const TLBEntry entry = { instr ? ctx->ICMP : ctx->DCMP, arg & 0x0ffff000, ctx->RPA };

            for (uint32_t w=0; w < PPC_TLB_WAYS; w++)
            {
                TLBEntry *e = &tlb[set][w];

                if (w == way || (e->cmp == entry.cmp && e->epn == entry.epn)) {
                    /* Another page for an address with translated code: the blocks are of the old page */
                    if (instr && e->cmp == entry.cmp && e->epn == entry.epn && ((e->rpa ^ entry.rpa) & ~0xfffu))
                        invalidateCode();
                    /* An eviction or a change of PP on the same physical page can invalidate a hot
                       block. Recheck all privilege modes and segment aliases in the class. Changes to
                       R/C alone do not affect instruction fetch. */
#if PPC_ENGINE_OWN
                    if (instr && e->cmp &&
                        (e->cmp != entry.cmp || e->epn != entry.epn || ((e->rpa ^ entry.rpa) & 3u)))
                        ppc_drop_class(tlbClass);
#else
                    if (instr && e->cmp &&
                        (e->cmp != entry.cmp || e->epn != entry.epn || ((e->rpa ^ entry.rpa) & 3u)))
                    {
                        if (++ppc_itlb_generation[tlbClass] == 0)
                            invalidateCode();
                        nextLinks(ctx);
                    }
#endif
                    if (instr)
                        dropCodeEntry(ctx, e);
                    else
                        dropDataEntry(ctx, e);
                }
            }

            tlb[set][way] = entry;
#if PPC_TLB_SPARSE_INVALIDATE == 2
            const unsigned slot = set / 32;
            tlb_loaded[tlbClass][slot / 64] |= uint64_t(1) << (slot % 64);
#elif PPC_TLB_SPARSE_INVALIDATE
            const unsigned bank = instr ? set - DTLB_SETS : set;
            const unsigned slot = (bank / 32) * PPC_TLB_WAYS + way;
            tlb_loaded[tlbClass][slot / 64] |= uint64_t(1) << (slot % 64);
#endif
            tlb_victim[set] = (way + 1) % PPC_TLB_WAYS;

            /*
                The handler is about to return to the access which missed. Map the page for it now, as the abort
                handler would: it saves the second abort of every TLB miss.
            */
            if (!instr && (ctx->SRR1 & MSR_DR))
            {
                const uint32_t msr = ctx->MSR;
                Access a;

                ctx->MSR = ctx->SRR1 & 0xffff;
                if (translate(ctx, arg, (ctx->SRR1 & 0x00010000) ? WRITE : READ, &a) == 0)
                    install((ctx->MSR & MSR_PR) ? ROOT_DUSER : ROOT_DSUP, arg, a);
                ctx->MSR = msr;
            }
            break;
        }

        case MMU_OP_STRING:
        {
            /*
                lswx (XO 533) and stswx (661): XER[25-31] bytes at (rA|0) + rB, four per register from rD on, r31 wraps to r0.
                eciwx (310) and ecowx (438): a word at an aligned address, if EAR[E] allows it. There is no device
                to pass the resource of EAR to, so they are a load and a store.
            */
            const uint32_t rd = (arg >> 21) & 31, ra = (arg >> 16) & 31, rb = (arg >> 11) & 31;
            const uint32_t xo = (arg >> 1) & 0x3ff;
            const bool external = xo == 310 || xo == 438;
            const bool store = xo == 661 || xo == 438;
            const uint32_t count = external ? 4 : ctx->XER & 0x7f;
            const uint32_t ea = (ra ? ctx->GPR[ra] : 0) + ctx->GPR[rb];

            if (external && (!(ctx->EAR & 0x80000000) || (ea & 3))) {
                Access a;
                a.vec = (ctx->EAR & 0x80000000) ? 0x600 : 0x300;
                a.srr1 = 0;
                a.dsisr = 0x00100000;       /* DSI: external control with EAR[E] clear */
                ctx->ALIGN_DSISR = (((arg >> 1) & 3) << 15) | (((arg >> 6) & 1) << 14) | (((arg >> 7) & 15) << 10) | (rd << 5) | ra;
                ctx->PC -= 4;
                raise(ctx, ea, a);
                return;
            }
            const uint32_t pages = !count ? 0 : ((ea ^ (ea + count - 1)) & ~0xfffu) ? 2 : 1;
            uint8_t *memory[2] = { nullptr, nullptr };
            uint32_t physical[2] = { 0, 0 };

            /* Both pages first: an exception leaves the registers and the memory as they were, the instruction restarts */
            for (uint32_t i=0; i < pages; i++)
            {
                const uint32_t at = i ? (ea & ~0xfffu) + 0x1000 : ea;
                uint64_t host, size;
                uint32_t first, last;
                Access a;

                if (translate(ctx, at, store ? WRITE : READ, &a)) {
                    ctx->PC -= 4;
                    raise(ctx, at, a);
                    return;
                }
                const uint64_t desc = hostDesc(a, &host, &size, &first, &last);
                physical[i] = a.pa - (at & 0xfff);
                if (desc && !(store && (desc & MMU_READ_ONLY)))
                    memory[i] = (uint8_t *)(0xffffff9000000000ULL + (desc & 0x0000fffffffff000ULL & ~(size - 1)) + (host & (size - 1))) - (at & 0xfff);
            }

            for (uint32_t k=0; k < count; k++)
            {
                const uint32_t at = ea + k, page = ((at ^ ea) & ~0xfffu) ? 1 : 0;
                const uint32_t reg = (rd + k / 4) & 31, shift = 24 - 8 * (k & 3);
                uint64_t byte = ctx->GPR[reg] >> shift;

                /* Memory of the Amiga which is not mapped directly goes over the bus, byte by byte */
                if (memory[page]) {
                    if (store) memory[page][at & 0xfff] = byte;
                    else byte = memory[page][at & 0xfff];
                } else if (PPC_BRIDGE)
                    PPCBridgeIO(&byte, nullptr, 1, physical[page] + (at & 0xfff), store);

                if (!store)
                    ctx->GPR[reg] = ((k & 3) ? ctx->GPR[reg] : 0) | ((byte & 0xff) << shift);
            }
            break;
        }

#if PPC_VIRTUAL_DEC
        case MMU_OP_DEC:
            Emit::writeDEC(ctx, arg);
            break;
#endif
        case MMU_OP_SR:
#if PI5_MMU_PROFILE
            pi5_mmu.segment(arg & 15, ctx->SR[arg & 15]);
#endif
            unmapRange(ROOT_DSUP, (uint64_t)(arg & 15) << 28, (uint64_t)((arg & 15) + 1) << 28);
            unmapRange(ROOT_DUSER, (uint64_t)(arg & 15) << 28, (uint64_t)((arg & 15) + 1) << 28);
            invalidateCode();
            break;

        case MMU_OP_BAT:
#if PI5_MMU_PROFILE
            pi5_mmu.event(11);
#endif
            unmapRange(ROOT_DSUP, 0, SZ_4G);
            unmapRange(ROOT_DUSER, 0, SZ_4G);
            invalidateCode();
            break;
    }
}

/*
    Called before the translator reads code at pc. Switches to the address space the code is fetched through and
    makes sure the page is there. Returns false if the fetch raises a PPC exception instead.
*/
bool PPCMMUFetch(struct PPCState *ctx, uint32_t pc)
{
    Access a;

    if (translate(ctx, pc, FETCH, &a)) {
        raise(ctx, pc, a);
        return false;
    }

    if (ctx->MSR & MSR_IR) {
        a.writable = false;
        install(ROOT_FETCH, pc, a);
        setRoot(ctx, ROOT_FETCH);
    } else {
        setRoot(ctx, ROOT_REAL);
    }

    return true;
}

#if PPC_M68K_HCALL
#if PPC_PERF
uint32_t ppc_m68k_calls;
#endif

// PC already points past the hypercall. Faults restart it with every operand intact.
void ppcM68kHypercall(struct PPCState* ctx)
{
    const uint32_t operation = ctx->M68K_HCALL;
    ctx->M68K_HCALL = 0;
    if (operation == 2) {
        if (ctx->GPR[3] == 0x414d5043) {
            ctx->GPR[3] = 0x4a495401;
        }
        return;
    }
#if PPC_PERF
    ++ppc_m68k_calls; // Counts attempts, including retries after a guest memory fault.
#endif
    uint8_t* memory[65];
    uint8_t values[65];
    // Each 32-byte area can cross one page; CCR adds at most one more page.
    struct Page {
        uint32_t ea_page;
        Access access;
        uint32_t begin, end; // Valid host backing interval within this guest page, end exclusive.
        uint8_t* host;
    } pages[5];
    uint32_t page_count = 0;

    // Preserve D, A, CCR fault order and preflight everything before any buffer access.
    // Cache only successful permissions, locally to this call: no stale mappings across retries.
    for (uint32_t i = 0; i < 65; ++i) {
        const uint32_t ea = i < 32 ? ctx->GPR[6] + i :
                            i < 64 ? ctx->GPR[7] + i - 32 : ctx->GPR[9];
        const uint32_t ea_page = ea & ~0xfffu;
        const uint32_t offset = ea & 0xfff;
        uint32_t index = 0;
        while (index < page_count && pages[index].ea_page != ea_page) {
            ++index;
        }
        const bool new_page = index == page_count;
        Page& page = pages[index];
        if (new_page) {
            page.ea_page = ea_page;
            page.begin = page.end = 0;
            ++page_count;
        }
        if (!new_page && offset >= page.begin && offset < page.end) {
            memory[i] = page.host + offset - page.begin;
            continue;
        }

        // Read first, then write: a missing translation must retain its load-miss syndrome.
        // Two permission walks per distinct page, rather than two walks per byte.
        for (int kind = READ; kind <= WRITE; ++kind) {
            Access a;
            if (new_page) {
                if (translate(ctx, ea, kind, &a)) {
                    ctx->PC -= 4;
                    raise(ctx, ea, a);
                    return;
                }
            } else {
                a = page.access;
                a.pa = (a.pa & ~0xfffu) | offset;
            }
            uint64_t host, size;
            uint32_t first, last;
            const uint64_t desc = hostDesc(a, &host, &size, &first, &last);
            if (!desc || (kind == WRITE && (desc & MMU_READ_ONLY))) {
                // No plain writable memory behind this address: report a guest DSI bus error.
                a.vec = 0x300;
                a.srr1 = 0;
                a.dsisr = 0x40000000 | (kind == WRITE ? 0x02000000 : 0);
                ctx->PC -= 4;
                raise(ctx, ea, a);
                return;
            }
            page.access = a;
            page.host = (uint8_t*)(0xffffff9000000000ULL +
                (desc & 0x0000fffffffff000ULL & ~(size - 1)) + (host & (size - 1)));
            // A bridge mapping or host descriptor can end within the guest page.
            // Recheck backing there, without repeating the guest permission walks.
            uint64_t span = size - (host & (size - 1));
            if (span > (uint64_t)last - a.pa + 1) {
                span = (uint64_t)last - a.pa + 1;
            }
            if (span > 0x1000 - offset) {
                span = 0x1000 - offset;
            }
            page.begin = offset;
            page.end = offset + span;
        }
        memory[i] = page.host;
    }
    // Byte copies preserve the big-endian integer representation, including unaligned pointers.
    for (uint32_t i = 0; i < 65; ++i) {
        values[i] = *(volatile uint8_t*)memory[i];
    }
    // Stage 2 replaces this identity body with the 68k run.
    for (uint32_t i = 0; i < 65; ++i) {
        *(volatile uint8_t*)memory[i] = values[i];
    }
    ctx->GPR[8] = ctx->GPR[4];
}
#endif

static struct PPCState *the_ctx;

/*
    Board devices doing the work of a DMA (SD card port): where the memory behind an effective address of the guest
    is in the address space of the emulator, as the guest would reach it right now (BAT or an entry of the TLB),
    valid to the end of the 4K page. NULL if there is no such translation or no plain memory behind it; the driver
    in the guest touches the page and asks again.
*/
extern "C" void *PPCMMUHostAddress(uint32_t ea, int write)
{
    Access a;
    uint64_t host, size;
    uint32_t first, last;

    if (!the_ctx || translate(the_ctx, ea, write ? WRITE : READ, &a))
        return nullptr;
    const uint64_t desc = hostDesc(a, &host, &size, &first, &last);
    if (!desc || (write && (desc & MMU_READ_ONLY)))
        return nullptr;
    /* host is an address in the tree of the 68k; the memory itself is where its descriptor says (board memory
       of the Blizzard PPC model is not at its own address in the RAM of the Pi) */
    return (void *)(0xffffff9000000000ULL + (desc & 0x0000fffffffff000ULL & ~(size - 1)) + (host & (size - 1)));
}

/* For the remote control: where the PPC is, as its context in memory has it */
extern "C" void PPCDebugState(uint32_t *out)
{
    out[0] = the_ctx ? the_ctx->PC : 0;
    out[1] = the_ctx ? the_ctx->MSR : 0;
    out[2] = the_ctx ? the_ctx->LR : 0;
    out[3] = the_ctx ? the_ctx->SRR0 : 0;
}

#if PPC_BRIDGE
/*
    Test bench diagnostics: read a long word of the guest at an effective address the way the guest would in
    supervisor mode with translation on. Unlike translate() this also walks the hashed page table (SDR1), the
    software TLB holds only what was touched recently. No side effects. False if there is no translation or no
    directly mapped memory.
*/
#if PPC_BOARD
extern "C" uint32_t BPPCBus(uint32_t addr, int size, int write, uint32_t value);
#endif

static bool peekPhysical(uint32_t pa, uint32_t *value)
{
    Access a;
    uint64_t host, size;
    uint32_t first, last;

    a.pa = pa & ~3;
    a.own = false;
    const uint64_t desc = hostDesc(a, &host, &size, &first, &last);
    if (!desc) {
#if PPC_BOARD
        /* Chip memory is behind the bus of the Amiga (ExecBase pointer for the task list) */
        if (pa < 0x00200000) {
            *value = BPPCBus(pa & ~3, 4, 0, 0);
            return true;
        }
#endif
        return false;
    }

    /* as in PPCMMUHostAddress(): the memory is where the descriptor says, not at the address in the tree of the 68k */
    *value = *(const uint32_t *)(0xffffff9000000000ULL + (desc & 0x0000fffffffff000ULL & ~(size - 1)) + (host & (size - 1)));
    return true;
}

bool PPCMMUPeek(struct PPCState *ctx, uint32_t ea, uint32_t *value)
{
    for (int i=0; i < 4; i++)
    {
        const uint32_t upper = ctx->DBAT[2 * i], lower = ctx->DBAT[2 * i + 1];
        const uint32_t mask = ~(((upper >> 2) & 0x7ff) << 17) & 0xfffe0000;

        if ((upper & 2) && (ea & mask) == (upper & mask))
            return peekPhysical((lower & mask) | (ea & ~mask), value);
    }

    const uint32_t vsid = ctx->SR[ea >> 28] & 0xffffff;
    const uint32_t sdr1 = ctx->SDR1;
    const uint32_t want = 0x80000000 | (vsid << 7) | ((ea >> 22) & 0x3f);
    uint32_t hash = (vsid & 0x7ffff) ^ ((ea >> 12) & 0xffff);

    for (int secondary=0; secondary < 2; secondary++, hash = ~hash & 0x7ffff)
    {
        const uint32_t pteg = (sdr1 & 0xffff0000) | (((hash >> 10) & sdr1 & 0x1ff) << 16) | ((hash & 0x3ff) << 6);

        for (int i=0; i < 8; i++)
        {
            uint32_t pte0, pte1;

            if (!peekPhysical(pteg + 8 * i, &pte0) || !peekPhysical(pteg + 8 * i + 4, &pte1))
                return false;
            if (pte0 == (want | (secondary << 6)))
                return peekPhysical((pte1 & 0xfffff000) | (ea & 0xfff), value);
        }
    }

    return false;
}

/* Test bench diagnostics: how the address translates right now and what the memory behind it holds */
void PPCMMUDescribe(struct PPCState *ctx, uint32_t ea)
{
    kprintf("[PPC]   MSR=%08x SR=%08x SDR1=%08x\n", ctx->MSR, ctx->SR[ea >> 28], ctx->SDR1);

    kprintf("[PPC]   own 1:1 pages: %d, last %08x from %p\n", own_count, own_last, (void *)own_elr);

    /* What the tree loaded right now shows at the address: where it points and what is read through it */
    {
        uint64_t ttbr, par;
        __asm__ volatile("mrs %0, TTBR0_EL1":"=r"(ttbr));
        __asm__ volatile("at s1e1r, %1; isb; mrs %0, PAR_EL1":"=&r"(par):"r"((uint64_t)ea));
        kprintf("[PPC]   tree %d (TTBR0 %08x%08x): PAR=%08x%08x", ctx->MMU_ROOT, (uint32_t)(ttbr >> 32), (uint32_t)ttbr, (uint32_t)(par >> 32), (uint32_t)par);
        if (!(par & 1))
            kprintf(" read=%08x", *(const volatile uint32_t *)(uintptr_t)(ea & ~3));
        kprintf("\n");
    }
    for (int instr=0; instr < 2; instr++)
        for (int w=0; w < PPC_TLB_WAYS; w++) {
            const TLBEntry &e = tlb[tlbSet(ea, instr)][w];
            kprintf("[PPC]   %cTLB way %d: cmp=%08x epn=%08x rpa=%08x\n", instr ? 'I' : 'D', w, e.cmp, e.epn, e.rpa);
        }
    for (int i=0; i < 4; i++)
        kprintf("[PPC]   IBAT%d=%08x %08x DBAT%d=%08x %08x\n", i, ctx->IBAT[2*i], ctx->IBAT[2*i+1], i, ctx->DBAT[2*i], ctx->DBAT[2*i+1]);

    for (int kind = READ; kind <= FETCH; kind += 2)
    {
        Access a;
        uint64_t host = 0, size = 0;
        uint32_t first, last;

        if (translate(ctx, ea, kind, &a)) {
            kprintf("[PPC]   %s: exception %04x\n", kind == FETCH ? "fetch" : "read", a.vec);
            continue;
        }

        uint64_t desc = hostDesc(a, &host, &size, &first, &last);
        kprintf("[PPC]   %s: pa=%08x span=%08x host=%08x desc=%08x%08x", kind == FETCH ? "fetch" : "read", a.pa, a.span,
            (uint32_t)host, (uint32_t)(desc >> 32), (uint32_t)desc);
        if (desc) {
            /* the memory is where the descriptor says, not at the 68k address */
            const uint32_t *p = (const uint32_t *)(0xffffff9000000000ULL + (desc & 0x0000fffffffff000ULL & ~(size - 1)) + (host & (size - 1) & ~3ULL));
            kprintf(" mem=%08x %08x %08x %08x", p[-1], p[0], p[1], p[2]);
        }
        kprintf("\n");
    }
}
#endif

/* Forget every cached translation, with tlb also the contents of the software TLB (reset of the PPC) */
void PPCMMUReset(struct PPCState *ctx, bool tlb)
{
    (void)ctx;

    if (tlb) {
        bzero(Emu68::PPC::tlb, sizeof(Emu68::PPC::tlb));
        bzero(tlb_victim, sizeof(tlb_victim));
#if PPC_TLB_SPARSE_INVALIDATE
        bzero(tlb_loaded, sizeof(tlb_loaded));
#endif
    }

    unmapRange(ROOT_REAL, 0, PIN_START);
    unmapRange(ROOT_REAL, PIN_END, SZ_4G);
    mmu_root_unmap(roots[ROOT_REAL], SZ_4G + PIN_START, PIN_END - PIN_START);
    for (int r=ROOT_DSUP; r < ROOT_COUNT; r++)
        unmapRange(r, 0, SZ_4G);

    invalidateCode();
}

void PPCMMUInit(struct PPCState *ctx)
{
    the_ctx = ctx;
    roots = ctx->MMU_TTBR;

    for (int r=0; r < ROOT_COUNT; r++)
    {
        roots[r] = mmu_ttbr_new(r + 1);

        for (uint64_t va = PIN_START; r == ROOT_REAL && va < PIN_END; )
        {
            const Access a = { (uint32_t)va, 0x200000, true, true, 0, 0, 0, 0, 0, 0 };
            const uint64_t mapped = install(r, va, a);

            va = mapped ? (va & ~(mapped - 1)) + mapped : va + SZ_4K;
        }
    }

    ppc_real_ttbr = roots[ROOT_REAL];
    ctx->MMU_ROOT = ROOT_COUNT;
    setRoot(ctx, ROOT_REAL);

    /* Entries of the shared tree are global, drop what this core has cached of them */
    __asm__ volatile("dsb ishst; tlbi vmalle1; dsb ish; isb":::"memory");
}

} // namespace Emu68::PPC

using namespace Emu68::PPC;

/* SYSHandler already saved the entire SIMD context before entering C.
   Do not spill a second copy around PPCDataAbortBody. */

/* Write watch of the remote control: effective address of the guest (0: none), and the address of the write in flight */
extern "C" { volatile uint32_t ppc_watch_ea, ppc_watch_hit, ppc_watch_pa; }
/* The access handed to the generic handler is to plain memory of the guest: PPCBridgeIO() does it there, not on the bus */
extern "C" { uint8_t ppc_memory_access; }

/*
    Access to directly mapped memory of the guest by its physical address, the long way (write watch). The value is
    the big-endian number at the address. False if there is no such memory.
*/
extern "C" bool PPCMMUPhysAccess(uint32_t pa, int size, int write, uint64_t *value, uint64_t *value2)
{
    Access a;
    uint64_t host, block;
    uint32_t first, last;

    a.pa = pa;
    a.own = false;
    const uint64_t desc = hostDesc(a, &host, &block, &first, &last);
    if (!desc)
        return false;

    uint8_t *m = (uint8_t *)(0xffffff9000000000ULL + (desc & 0x0000fffffffff000ULL & ~(block - 1)) + (host & (block - 1)));

    if (size <= 4) {
        if (write) for (int i = 0; i < size; i++) m[i] = *value >> (8 * (size - 1 - i));
        else { uint64_t v = 0; for (int i = 0; i < size; i++) v = (v << 8) | m[i]; *value = v; }
        return true;
    }
    for (int k = 0; k < size / 8; k++, m += 8) {
        uint64_t *v = k ? value2 : value;
        if (write) for (int i = 0; i < 8; i++) m[i] = *v >> (8 * (7 - i));
        else { uint64_t x = 0; for (int i = 0; i < 8; i++) x = (x << 8) | m[i]; *v = x; }
    }
    return true;
}

/*
    Data abort on the PPC core. Returns 1 if the access can be repeated or the exception path was set up, 0 if the
    generic handler has to deal with the access at the physical address left in *far_p.
*/
extern "C" __attribute__((used)) int PPCDataAbortBody(uint64_t *frame, uint64_t elr, uint64_t esr, uint64_t *far_p)
{
    static uint8_t zero_page[4096] __attribute__((aligned(4096)));
#if PPC_PERF
    PerfTimer perf(2);
#endif
#if PI5_RAMCOST
    RdTimer cost(2);
#endif
#if PI5_MMU_PROFILE
    pi5_mmu.event(13);
#endif
#if PI5_TRANSFER_TRACE
    struct AbortTime { uint32_t t; ~AbortTime() { xfer.aborts++; xfer.abort_ticks += tr_now()-t; } } timer{tr_now()};
#endif

    struct PPCState *ctx = GET_HOST_CTX();
    const uint64_t far = *far_p;
    const uint32_t ea = far;
    const uint32_t fsc = esr & 0x3c;
    const bool write = (esr & 0x40) && !(esr & 0x100);      /* Cache maintenance reports as a write, it is not */
    const uint64_t jit_base = (uintptr_t)globals.ppc_jit_virt_base | 0x0000001000000000ULL;
    Access a;

    /*
        Only translation, access flag and permission faults in the lower 8GB of a private tree are ours. And those in
        the top 4GB: a negative displacement from a small address in 64-bit arithmetics of translated code, which is
        the top of the address space of the PPC. There is no tree to map that into, the access is emulated.
    */
    const bool wrapped = far >= 0xffffffff00000000ULL;
    const bool unaligned = fsc == 0x20;     /* alignment fault: only the exclusive accesses (lwarx, stwcx.) have it */
    if ((far >= 2 * SZ_4G && !wrapped) || (fsc != 0x04 && fsc != 0x08 && fsc != 0x0c && !unaligned))
        return 0;

    const uint32_t active = ctx->MMU_ROOT;

    /*
        The whole pool, not total_size(): that leaves out the header of the allocator, so translated code in the
        last kilobytes of the pool was taken for the emulator and its accesses got a 1:1 page instead of the
        translation of the guest (A1200, kernel 53.89: a page of a task at 0x3d0cf000 became video memory).
    */
    static uint64_t jit_size;
    if (!jit_size)
        jit_size = (uint64_t)dt_get_property_value_u32(dt_find_node("/emu68"), "ppc-jit-size", 0, FALSE) << 20;

    if (elr < jit_base || elr >= jit_base + jit_size)
    {
#if PI5_MMU_PROFILE
        ++pi5_mmu.live[5][11];
#endif
        if (wrapped || unaligned)
            return 0;
        /*
            The emulator itself. While the translator reads PPC code (fetch window, or the real mode tree with
            MSR[IR] clear) the address is one of the PPC; everything else is the emulator's own business.
        */
        const bool code = !write && (active == ROOT_FETCH || active == ROOT_REAL) && translate(ctx, ea, FETCH, &a) == 0;
        const uint32_t pa = a.pa;
        (void)pa;

        if (code) {
            a.writable = false;
            if (install(active, far, a))
                return 1;
        }

        /*
            One page only. A whole block of the shared tree (1GB for RAM) would replace every translation of the
            guest in that range: its code would be fetched from, and its data go to, the same address of the host.
        */
        a.pa = ea;
        a.span = SZ_4K;
        a.writable = true;
        a.own = true;
        if (install(active, far, a)) {
            /* The distinct pages, the first 16 of them */
            {
                uint32_t i = 0, n = own_count < 16 ? own_count : 16;
                while (i < n && own_pages[i].page != (ea & ~0xfffu)) i++;
                if (i == n && n < 16) { own_pages[n] = { ea & ~0xfffu, active, elr }; own_count++; }
            }
            own_last = ea;
            own_elr = elr;
            return 1;
        }

#if PPC_BRIDGE
        /* PPC code in memory which is not mapped directly (at the moment): read it through the mailbox */
        if (code) {
            *far_p = pa;
            return 0;
        }
#endif

        if (active == ROOT_FETCH) {
            /* Translator looking past the end of the code it may read: let it see zeros */
            mmu_root_map(roots[ROOT_FETCH], far & ~0xfffULL, mmu_virt2phys((uintptr_t)zero_page) |
                MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED | MMU_NG | MMU_READ_ONLY, SZ_4K);
            return 1;
        }

        return 0;
    }

    if (unaligned) {
        a.vec = 0x600;
        a.srr1 = 0;
    }
    else if (translate(ctx, ea, write ? WRITE : READ, &a) == 0)
    {
        uint64_t size, host;
        uint32_t first, last;
        const uint64_t desc = hostDesc(a, &host, &size, &first, &last);

        if (desc && !(write && (desc & MMU_READ_ONLY))) {
            if (wrapped) {
                /* one translation for the access, as PPCMMUPhysAccess(). Split it if code does cross a page here */
                ppc_memory_access = 1;
                *far_p = a.pa;
                return 0;
            }
            /* Write watch (diagnostics): the page stays read-only, every write to it goes the long way and is seen */
            if (ppc_watch_ea && ((ea ^ ppc_watch_ea) & ~0xfffu) == 0 && watch_ppage != ((a.pa & ~0xfffu) | 1)) {
                /* now the physical page is known: drop what maps it under other addresses */
                watch_ppage = (a.pa & ~0xfffu) | 1;
                unmapRange(ROOT_DSUP, 0, SZ_4G);
                unmapRange(ROOT_DUSER, 0, SZ_4G);
            }
            if (ppc_watch_ea && (((ea ^ ppc_watch_ea) & ~0xfffu) == 0 || (watch_ppage && ((a.pa ^ watch_ppage) & ~0xfffu) == 0))) {
                if (write) {
                    ppc_watch_hit = (ppc_watch_ea & ~0xfffu) | (ea & 0xfff);
                    ppc_watch_pa = a.pa;
                    *far_p = a.pa;
                    return 0;
                }
                a.writable = false;
            }
#if PI5_MMU_PROFILE
            pi5_mmu.event(15);
#endif
            install(active, far, a);
            return 1;
        }

        /* Not plain memory of the host: bus access or a write to ROM */
#if PI5_MMU_PROFILE
        {
            const uint64_t e = frame[12];
            const PPCTranslationUnit *u = (PPCTranslationUnit *)((e & ~0x0000001000000000ULL) - sizeof(PPCTranslationUnit));
            pi5_mmu.bus(a.pa, elr >= e && u->ptu_HostEntryPoint == (void *)e ? u->ptu_PPCLow : 0, write);
        }
#endif
        *far_p = a.pa;
        return 0;
    }

#if PPC_ENGINE_OWN
    /* The PPC exception: the engine says which instruction this is, and its exit writes the registers back */
    {
        uint32_t pc;
        if (ppc_locate((const void *)elr, &pc) > 0) {
            raise(ctx, ea, a);
            ctx->PC = pc;
            frame[0] = PPC_EXIT_EVENT;
            __asm__ volatile("msr ELR_EL1, %0"::"r"(ppc_fault_exit()));
            return 1;
        }
    }
#else
    /* The PPC exception: leave the block through the exit stub of the instruction */
    const uint64_t entry = frame[12];
    const PPCTranslationUnit *unit = (PPCTranslationUnit *)((entry & ~0x0000001000000000ULL) - sizeof(PPCTranslationUnit));     /* The code follows the structure */
    const uint32_t offset = (elr - entry) / 4;

    if (elr >= entry && unit->ptu_HostEntryPoint == (void *)entry)
    {
        const uint32_t *table = &unit->ptu_HostCode[unit->ptu_FaultTable];

#if PI5_MMU_PROFILE
        pi5_mmu.fault(unit->ptu_FaultCount);
#endif
        table = findFaultRow<PPC_JIT_FAULT_SEARCH>(table, unit->ptu_FaultCount, offset);
        if (table) {
            raise(ctx, ea, a);
            frame[18] = table[3];
            __asm__ volatile("msr ELR_EL1, %0"::"r"(entry + 4 * table[2]));
            return 1;
        }
    }

#endif

    kprintf("[PPC] Memory exception %04x at %08x, but no exit stub for ARM code at %p\n", a.vec, ea, (void *)elr);
    return 0;
}

#endif /* PPC_SYSTEM_MODE */
