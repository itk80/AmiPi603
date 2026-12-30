/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    AmiPi603: what the 603e system mode (PPC_SYSTEM_MODE) and the Blizzard PPC board add to the PowerPC engine of
    Emu68. Included by PPC.h, after the headers of the engine itself.
*/

#pragma once

#include <stdint.h>

#include "config.h"
#include "support.h"

namespace Emu68::PPC {

#define MSR_TGPR    0x020000

/* Address translation, PPC_MMU.cpp */
enum { MMU_OP_TLBIE = 1, MMU_OP_TLBLD, MMU_OP_TLBLI, MMU_OP_SR, MMU_OP_BAT, MMU_OP_STRING, MMU_OP_DEC };

void PPCMMUInit(struct PPCState *ctx);
void PPCMMUOp(struct PPCState *ctx, uint8_t op);
bool PPCMMUFetch(struct PPCState *ctx, uint32_t pc);
bool PPCMMUPeek(struct PPCState *ctx, uint32_t ea, uint32_t *value);
void PPCMMUDescribe(struct PPCState *ctx, uint32_t ea);
extern uint32_t ppc_itlb_generation[32];
#if PPC_M68K_HCALL
void ppcM68kHypercall(struct PPCState* ctx);
#endif

/* Blizzard PPC board and test bench, PPC_Bridge.cpp */
void PPCBridgeInit(struct PPCState *ctx);
bool PPCBridgeEventPending();
void PPCBridgeEvents(struct PPCState *ctx);
bool PPCBridgeHost(uint32_t pa, uint64_t *host, uint32_t *first, uint32_t *last);
void PPCBridgeBreak(struct PPCState *ctx);
bool PPCBridgeBreakAt(uint32_t srr0);
bool PPCBridgeWatchAt(uint32_t pc);
bool PPCBridgeHaltAt(uint32_t srr0);
void PPCBridgeHalt(struct PPCState *ctx);
void PPCBridgeWatch(struct PPCState *ctx, uint32_t pc);
void PPCBridgeWatchVector(struct PPCState *ctx, uint32_t vector);

/*
    Instruction bytes of the PPC, as they are in memory. Not through cache_read_32(): below 16MB that is the model of
    the 68k instruction cache, which neither icbi nor a change of the PPC translations invalidates.
*/
#if PPC_SYSTEM_MODE
#define PPC_FETCH32(address) (*(const uint32_t *)(uintptr_t)(address))
#else
#define PPC_FETCH32(address) cache_read_32(ICACHE, (address))
#endif

/*
    JIT_EPOCH in system mode. The same address is different code with and without MSR[IR], and may be with and without
    MSR[PR]: IBATs and the keys of the segments depend on it. Therefore the lowest two bits of the units half carry
    IR and PR, and the units half advances in steps of 4. Chain slots compare all of JIT_EPOCH, so a link is followed
    only in the mode it was made in, and it is good again as soon as that mode is back.

    The links half never goes back to zero when the units half advances, as it does in Emu68, because the jump cache
    uses it as its key (see JumpCache::key()): a TLB change invalidates all links without clearing the cache.
*/
#define JIT_EPOCH_UNITS_STEP    4

extern JumpCache jump_cache;

/* Links between units are not good any more: a unit was removed, or an instruction TLB entry was replaced */
static inline void nextLinks(struct PPCState *ctx)
{
    ctx->JIT_EPOCH++;

#if PPC_SYSTEM_MODE
    /* Start over long before the carry reaches the units half. Old slots have another epoch there then */
    if (unlikely(ctx->JIT_EPOCH & 0x80000000ULL)) {
        jump_cache.invalidateAll();
        ctx->JIT_EPOCH = (uint64_t)(JIT_EPOCH_UNITS(ctx->JIT_EPOCH) + JIT_EPOCH_UNITS_STEP) << 32;
    }
#endif
}

/* Guest code may have changed: every unit has to be verified before it is used again */
static inline void nextUnits(struct PPCState *ctx)
{
#if PPC_SYSTEM_MODE
    ctx->JIT_EPOCH += (uint64_t)JIT_EPOCH_UNITS_STEP << 32;
    nextLinks(ctx);
#else
    ctx->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(ctx->JIT_EPOCH);
#endif
}

/* The LRU cache of units gets the mode in the unused low bits of the address */
#if PPC_SYSTEM_MODE
#define LRU_KEY(pc) ((pc) | (GET_EPOCH() & 3))
#else
#define LRU_KEY(pc) (pc)
#endif

/* A unit is gone: no way to it may be left */
template<typename Cache> static inline void forgetUnit(struct PPCState *ctx, Cache &cache, uint32_t address)
{
#if PPC_SYSTEM_MODE
    for (uint32_t mode=0; mode < 4; mode++)
        cache.invalidateByAddress(address | mode);
#else
    cache.invalidateByAddress(address);
#endif
    jump_cache.invalidate(address);
    nextLinks(ctx);
}

/* Load the tree for data accesses of translated code, by MSR[DR,PR]. No C call: the main loop uses it with live registers */
static inline __attribute__((always_inline)) void PPCMMUSelect(struct PPCState *ctx)
{
    const uint32_t root = !(ctx->MSR & MSR_DR) ? 0 : ((ctx->MSR & MSR_PR) ? 2 : 1);

    if (root != ctx->MMU_ROOT) {
        __asm__ volatile("msr TTBR0_EL1, %0; isb"::"r"(ctx->MMU_TTBR[root]));
        ctx->MMU_ROOT = root;
    }
}

namespace Emit {

#if PPC_VIRTUAL_DEC
void writeDEC(PPCState *ctx, uint32_t value);
#endif

class MSRCheck {
    PPCTranslatorContext *tc;
    uint32_t *exception_data;
    uint32_t exception_size;
    uint32_t *fixup_location;
    uint32_t fixup_type;
public:
    MSRCheck(PPCTranslatorContext *t, bool *checked, uint8_t bit, bool fault_if_set, uint16_t vector, uint32_t srr1_bit);
    ~MSRCheck();
};

/* Floating point instruction with MSR[FP] clear: FP unavailable exception */
struct FPCheck : MSRCheck {
    FPCheck(PPCTranslatorContext *t) : MSRCheck(t, &t->tc_FPChecked, 13, false, 0x800, 0) {}
};

int mtsr(PPCTranslatorContext *tc, uint32_t opcode);
int mtsrin(PPCTranslatorContext *tc, uint32_t opcode);
int mfsr(PPCTranslatorContext *tc, uint32_t opcode);
int mfsrin(PPCTranslatorContext *tc, uint32_t opcode);
int tlbie(PPCTranslatorContext *tc, uint32_t opcode);
int tlbsync(PPCTranslatorContext *tc, uint32_t opcode);
int tlbld(PPCTranslatorContext *tc, uint32_t opcode);
int tlbli(PPCTranslatorContext *tc, uint32_t opcode);

} // Emit

} // Emu68::PPC
