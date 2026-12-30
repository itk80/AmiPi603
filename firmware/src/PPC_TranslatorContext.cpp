/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <emu68/ppc/PPCTranslatorContext>

#include "config.h"
#include "PPC.h"
#include "A64.h"
#include "support.h"

namespace Emu68::PPC {

/*
    System mode exception entry, 603e. REG_PC holds the address for SRR0. SRR1 gets MSR[16-31] and one cause bit,
    MSR keeps ME, IP and ILE only, the vector is in the 0xfff00000 space if IP is set.
*/
void PPCTranslatorContext::emitEnterException(uint8_t ctx, uint16_t type, uint32_t srr1_bit)
{
    tc_ForceCExit = true;
    uint8_t msr = allocARMRegister();
    uint8_t tmp = allocARMRegister();

    emit({
        ldr_offset(ctx, msr, __builtin_offsetof(PPCState, MSR)),
        uxth(tmp, msr)
    });

    if (srr1_bit)
        emit(orr_immed(tmp, tmp, 1, (32 - __builtin_ctz(srr1_bit)) & 31));

    emit({
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1)),
        str_offset(ctx, REG_PC, __builtin_offsetof(PPCState, SRR0)),
        mov_immed_u16(tmp, MSR_ME | MSR_IP, 0),
        movk_immed_u16(tmp, MSR_ILE >> 16, 1),
        and_reg(msr, msr, tmp, LSL, 0),
        str_offset(ctx, msr, __builtin_offsetof(PPCState, MSR)),
        mov_immed_u16(REG_PC, type, 0),
        tbz(msr, 6, 2),
        movk_immed_u16(REG_PC, 0xfff0, 1)
    });

    freeARMRegister(tmp);
    freeARMRegister(msr);
}

void PPCTranslatorContext::emitException(uint16_t type, uint32_t srr1_bit)
{
    /* When entering exception, all dirty registers must be stored! */
    flushAllFPRs();
    flushAllGPRs();

    /* Flush program counter */
    flushPC();

    /* Get PPCState to shuffle regs */
    uint8_t ctx = getCTX();
    uint8_t tmp = allocARMRegister();

#if EMU68_INSN_COUNTER
    uint8_t icnt_reg = allocARMRegister();
    if (tc_InsnCount != 0) {
        emit(mov_simd_to_reg(icnt_reg, CTX_INSN_COUNT));
    }
#endif

#if PPC_SYSTEM_MODE
    emitEnterException(ctx, type, srr1_bit);
#else
    (void)srr1_bit;
    emit({
        /* Store MSR into SRR1, Store PC into SRR0 */
        ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1)),
        str_offset(ctx, REG_PC, __builtin_offsetof(PPCState, SRR0)),
        
        /*
            Set supervisor mode and clear EE, as every PowerPC exception does. With EE
            left on, an external or decrementer interrupt could be taken inside the
            handler before it has saved SRR0/SRR1, and overwrite them.
        */
        bic_immed(tmp, tmp, 2, 18),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),

        /* Load new program counter */
        mov_immed_u16(REG_PC, type, 0),
        movk_immed_u16(REG_PC, 0xfff0, 1),
    });
#endif

    freeARMRegister(tmp);

#if EMU68_INSN_COUNTER
    if (tc_InsnCount != 0) {
        emit({
            add64_immed(icnt_reg, icnt_reg, tc_InsnCount & 0xfff),
            mov_reg_to_simd(CTX_INSN_COUNT, icnt_reg)
        });
    }
    freeARMRegister(icnt_reg);
#endif

    emit(bx_lr());
}

/* Called before an instruction which reaches memory is translated: remember what is dirty */
void PPCTranslatorContext::faultBegin()
{
    fault_dirty_count = 0;
    fault_evicted_count = 0;

    for (auto rn : gpr_lru) {
        if (rn->rn_Dirty)
            fault_dirty[fault_dirty_count++] = { rn->rn_RegNum, rn->rn_ARM, 0 };
    }
    for (auto rn : fpr_lru) {
        if (rn->rn_Dirty)
            fault_dirty[fault_dirty_count++] = { rn->rn_RegNum, rn->rn_ARM, 1 };
    }

    fault_watch = true;
}

/* One row of the fault table for ARM code [start, end), with the stub for the current fault_dirty set */
void PPCTranslatorContext::faultRow(uint32_t *start, uint32_t *end, uint32_t ppc_addr)
{
    if (start == end)
        return;

    bool same = fault_last_count == fault_dirty_count;

    for (int i=0; same && i < fault_dirty_count; i++) {
        same = fault_last_set[i].reg == fault_dirty[i].reg && fault_last_set[i].arm == fault_dirty[i].arm &&
               fault_last_set[i].fpr == fault_dirty[i].fpr;
    }

    if (!same)
    {
        uint32_t *code = &fault_code[fault_code_count];
        bool ctx_loaded = false;

        fault_last_stub = fault_code_count;
        fault_last_count = fault_dirty_count;
        memcpy(fault_last_set, fault_dirty, fault_dirty_count * sizeof(FaultReg));

        /* GPR14..GPR31, CR and XER live in consecutive lanes of v22..v26 */
        for (int i=0; i < fault_dirty_count; i++) {
            const FaultReg &r = fault_dirty[i];
            if (r.fpr) continue;
            if (r.reg == FPSCRn)
                *code++ = mov_reg_to_simd(REG_FPSCR, r.arm);
            else
                *code++ = mov_reg_to_simd(GPR14_VN + (r.reg - 14) / 4, TS_S, (r.reg - 14) % 4, r.arm);
        }

        /* All temporary registers are free by now, x0 serves as the context pointer */
        for (int i=0; i < fault_dirty_count; i++) {
            const FaultReg &r = fault_dirty[i];
            if (!r.fpr) continue;
            if (!ctx_loaded) {
                *code++ = mov_simd_to_reg(0, CTX_POINTER);
                ctx_loaded = true;
            }
            *code++ = fstd_pimm(r.arm, 0, (__builtin_offsetof(PPCState, FPR) >> 3) + r.reg);
        }

        *code++ = bx_lr();
        fault_code_count = code - fault_code;
    }

    uint32_t *row = fault_rows[fault_row_count++];
    row[0] = start - tc_CodeStart;
    row[1] = end - tc_CodeStart;
    row[2] = fault_last_stub;
    row[3] = ppc_addr;
}

/* Called after the instruction is translated, its code is [start, tc_CodePtr) */
void PPCTranslatorContext::faultEnd(uint32_t *start, uint32_t ppc_addr)
{
    fault_watch = false;

    for (int e=0; e < fault_evicted_count; e++)
    {
        uint32_t *pos = fault_evicted[e].pos;

        if (pos < start || pos >= tc_CodePtr)
            continue;

        for (int i=0; i < fault_dirty_count; i++)
        {
            if (fault_dirty[i].reg == fault_evicted[e].reg && fault_dirty[i].fpr == fault_evicted[e].fpr)
            {
                /* Up to the store of the evicted register the full set applies, behind it the register is done */
                faultRow(start, pos + 1, ppc_addr);
                start = pos + 1;
                fault_dirty[i] = fault_dirty[--fault_dirty_count];
                break;
            }
        }
    }

    faultRow(start, tc_CodePtr, ppc_addr);
}

/* Append the stubs and the table to the unit */
void PPCTranslatorContext::faultFinish()
{
    uint32_t stubs = tc_CodePtr - tc_CodeStart;

    for (uint32_t i=0; i < fault_code_count; i++)
        emit(fault_code[i]);

    tc_FaultTable = tc_CodePtr - tc_CodeStart;
    tc_FaultCount = fault_row_count;

    for (uint32_t i=0; i < fault_row_count; i++)
        emit({ fault_rows[i][0], fault_rows[i][1], fault_rows[i][2] + stubs, fault_rows[i][3] });
}


/*
    Leave the unit with the PPC context in sync. If target, the PPC address this exit leads to, is
    known and equal to the start of the unit, the code loops back there as long as no interrupt is
    pending. Returns true in that case, the caller has to add FIXUP_LOOP to the exit block. Exits to
    any other known target are chained, unknown targets are searched in the jump cache.

    Allocates CTX, therefore it shall be used between save() and restore() only.
*/
bool PPCTranslatorContext::emitLocalExit(uint32_t insn_fixup, uint32_t *target)
{
    /* An exit which changes MSR or enters an exception has to go through the main loop */
    const bool inner_loop = target != nullptr && target == tc_PPCCodeStart && !tc_ForceCExit;
    uint8_t int_reg = 0xff;

    flushAllGPRs();

    /* Get context here, flushAllFPRs can use it too */
    if (inner_loop)
        getCTX();

#if EMU68_INSN_COUNTER
    uint8_t icnt_reg = allocARMRegister();
    emit(mov_simd_to_reg(icnt_reg, CTX_INSN_COUNT));
#endif

    flushAllFPRs();

    flushPC();

    if (inner_loop)
    {
        int_reg = allocARMRegister();
        emit(ldr64_offset(getCTX(), int_reg, __builtin_offsetof(PPCState, INT64)));
    }

#if EMU68_INSN_COUNTER
    emit({
        add64_immed(icnt_reg, icnt_reg, (tc_InsnCount + insn_fixup) & 0xfff),
        mov_reg_to_simd(CTX_INSN_COUNT, icnt_reg)
    });
    freeARMRegister(icnt_reg);
#else
    (void)insn_fixup;
#endif

    if (inner_loop)
    {
        /* Offset will be set when the exit block is appended to the unit */
        emit(cbz_64(int_reg, 0));
        freeARMRegister(int_reg);
    }

    if (inner_loop || tc_ForceCExit)
        emit(bx_lr());
    else if (target != nullptr)
        emitChainJump(target);
    else
        emitIndirectJump();

    return inner_loop;
}

/*
    Leave the unit with the PPC context in sync, all registers flushed and PC set to target, an
    address known at the translation time. Instead of going back to the main loop, the code branches
    directly to the unit linked in the chain slot. This is done only if the link was made in current
    epoch and no interrupt is pending. Otherwise the code returns to the main loop with address of
    the slot in x12, so that the main loop can link the slot with the unit it executes next. Bit 0
    is set then: x12 is the entry point of the running unit otherwise, also behind such a jump, since
    PPCDataAbortBody() finds the unit by it.
*/
void PPCTranslatorContext::emitChainJump(uint32_t *target)
{
#if EMU68_PPC_CHAINING
    static_assert(__builtin_offsetof(PPCState, JIT_EPOCH) == __builtin_offsetof(PPCState, INT64) + 8,
        "INT64 and JIT_EPOCH are loaded with single ldp");
    static_assert(__builtin_offsetof(PPCState, INT64) <= 504, "INT64 out of ldp range");

    uint8_t ctx = getCTX();
    uint8_t link_epoch = allocARMRegister();
    uint8_t interrupts = allocARMRegister();
    uint8_t epoch = allocARMRegister();

    emit({
        ldr64_pcrel(12, 9),
        ldr64_pcrel(link_epoch, 10),
        ldp64(ctx, interrupts, epoch, __builtin_offsetof(PPCState, INT64)),
        cmp64_reg(link_epoch, epoch, LSL, 0),
        ccmp64_reg(interrupts, 31, 0, A64_CC_EQ),
        b_cc(A64_CC_NE, 2),
        br(12),
        adr(12, 9),
        bx_lr()
    });

    ChainSlot *slot = reinterpret_cast<ChainSlot *>(tc_CodePtr);

    emit({ 0, 0, 0, 0, 0 });

    slot->cs_HostEntry = 0;
    slot->cs_Epoch = CHAIN_EPOCH_NONE;
    slot->cs_PPCAddress = (uint32_t)(uintptr_t)target;

    freeARMRegister(epoch);
    freeARMRegister(interrupts);
    freeARMRegister(link_epoch);
#else
    (void)target;

    emit(bx_lr());
#endif
}

/*
    Leave the unit with the PPC context in sync, all registers flushed and PC set to an address which
    is not known at the translation time. If the address is found in the jump cache and no interrupt is
    pending, the code branches directly to the next unit. Otherwise it returns to the main loop, which
    puts the unit into the jump cache.
*/
void PPCTranslatorContext::emitIndirectJump()
{
#if EMU68_PPC_CHAINING
    static_assert(sizeof(JumpTarget) == 16 && __builtin_offsetof(JumpTarget, jt_HostEntry) == 8,
        "JumpTarget is loaded with single ldp");

    uint8_t ctx = getCTX();
    uint8_t tmp = allocARMRegister();
    uint8_t key = allocARMRegister();
    uint8_t target = allocARMRegister();

    emit({
        /* Pending interrupts and epoch, one half of the latter is a part of the key */
        ldp64(ctx, tmp, key, __builtin_offsetof(PPCState, INT64)),
        ldr64_offset(ctx, target, __builtin_offsetof(PPCState, JUMP_CACHE)),
        cbnz_64(tmp, PPC_SYSTEM_MODE ? 11 : 9)
    });

    /* Build the key in the same way as JumpCache::key() */
#if PPC_SYSTEM_MODE
    emit({
        ror64(key, key, 32),
        lsr(tmp, REG_PC, 2),
        bfi64(key, tmp, 2, 30)
    });
#else
    emit(bfi64(key, REG_PC, 0, 32));
#endif

    emit({
        /* Get the entry, the index is calculated in the same way as in JumpCache::get() */
        eor_reg(tmp, REG_PC, REG_PC, LSR, EMU68_PPC_JUMP_CACHE_BITS),
        ubfx(tmp, tmp, 2, EMU68_PPC_JUMP_CACHE_BITS),
        add64_reg(target, target, tmp, LSL, 4),
        ldp64(target, tmp, 12, 0),

        /* Compare the key, go to the unit if it matches */
        cmp64_reg(tmp, key, LSL, 0),
        b_cc(A64_CC_NE, 2),
        br(12),
        bx_lr()
    });

    freeARMRegister(target);
    freeARMRegister(key);
    freeARMRegister(tmp);
#else
    emit(bx_lr());
#endif
}

void PPCTranslatorContext::storeDirtyFPRs()
{
    uint8_t ctx = tryCTX();
    bool must_flush_ctx = ctx == 0xff;

    for(auto rn : fpr_lru)
    {
        /* If dirty, store it back to PPC context */
        if (rn->rn_Dirty) {
            if (ctx == 0xff) {
                ctx = allocARMRegister();
                emit(mov_simd_to_reg(ctx, CTX_POINTER));
            }

            uint16_t base_offset = __builtin_offsetof(PPCState, FPR) >> 3;
            
            /* Store value from ARM register back into PPC context */
            if (rn->rn_RegNum >= 14 && rn->rn_RegNum <= 31)
            {
                emit(fstd_pimm(rn->rn_ARM, ctx, base_offset + rn->rn_RegNum));
            }
            else
            {
                kprintf("[PPC] Illegal reg %d in FlushAllFPRs()\n", rn->rn_ARM);
            }

            freeARMRegister(ctx);
        }
    }

    if (must_flush_ctx)
        freeARMRegister(ctx);
}

GPR PPCTranslatorContext::getCTX()
{
    if (reg_ctx == 0xff)
    {
        reg_ctx = allocARMRegister();
        emit(mov_simd_to_reg(reg_ctx, CTX_POINTER));
    }

    return GPR(reg_ctx);
}

void PPCTranslatorContext::flushCTX()
{
    if (reg_ctx != 0xff)
    {
        freeARMRegister(reg_ctx);
    }

    reg_ctx = 0xff;
}


uint8_t PPCTranslatorContext::allocARMRegister()
{
    static int last_allocated = 0;

    for (int i=1; i <= 12; i++)
    {
        int reg = (last_allocated + i) % 12;

        if (((gpr_tmp_pool) & (1 << reg)) == 0)
        {
            gpr_tmp_pool |= 1 << reg;
            last_allocated = reg;
            return reg;
        }
    }

    /* No free ARM register. Remove last entry from GPR_LRU */
    struct RegisterNode *rn = gpr_lru.remTail();

    /* If dirty, store it back to PPC context */
    if (rn->rn_Dirty) {
        faultEvicted(rn, 0);
        /* Store value from ARM register back into PPC context */
        switch(rn->rn_RegNum) {
            case GPRn(14): emit(mov_reg_to_simd(GPR14, rn->rn_ARM)); break;
            case GPRn(15): emit(mov_reg_to_simd(GPR15, rn->rn_ARM)); break;
            case GPRn(16): emit(mov_reg_to_simd(GPR16, rn->rn_ARM)); break;
            case GPRn(17): emit(mov_reg_to_simd(GPR17, rn->rn_ARM)); break;
            case GPRn(18): emit(mov_reg_to_simd(GPR18, rn->rn_ARM)); break;
            case GPRn(19): emit(mov_reg_to_simd(GPR19, rn->rn_ARM)); break;
            case GPRn(20): emit(mov_reg_to_simd(GPR20, rn->rn_ARM)); break;
            case GPRn(21): emit(mov_reg_to_simd(GPR21, rn->rn_ARM)); break;
            case GPRn(22): emit(mov_reg_to_simd(GPR22, rn->rn_ARM)); break;
            case GPRn(23): emit(mov_reg_to_simd(GPR23, rn->rn_ARM)); break;
            case GPRn(24): emit(mov_reg_to_simd(GPR24, rn->rn_ARM)); break;
            case GPRn(25): emit(mov_reg_to_simd(GPR25, rn->rn_ARM)); break;
            case GPRn(26): emit(mov_reg_to_simd(GPR26, rn->rn_ARM)); break;
            case GPRn(27): emit(mov_reg_to_simd(GPR27, rn->rn_ARM)); break;
            case GPRn(28): emit(mov_reg_to_simd(GPR28, rn->rn_ARM)); break;
            case GPRn(29): emit(mov_reg_to_simd(GPR29, rn->rn_ARM)); break;
            case GPRn(30): emit(mov_reg_to_simd(GPR30, rn->rn_ARM)); break;
            case GPRn(31): emit(mov_reg_to_simd(GPR31, rn->rn_ARM)); break;
            case CRn: emit(mov_reg_to_simd(REG_CR, rn->rn_ARM)); break;
            case XERn: emit(mov_reg_to_simd(REG_XER, rn->rn_ARM)); break;
            case FPSCRn: emit(mov_reg_to_simd(REG_FPSCR, rn->rn_ARM)); break;
            default: kprintf("[PPC] Illegal reg %d in IntMapGpr()\n", rn->rn_ARM);
        }
    }

    free_pool.addTail(rn);

    return rn->rn_ARM;
}


void PPCTranslatorContext::freeARMRegister(uint8_t arm_reg)
{
    if (arm_reg > 11)
        return;

    gpr_tmp_pool &= ~(1 << arm_reg);
}

uint8_t PPCTranslatorContext::allocFPRegister()
{
    static int last_allocated = 0;

    for (int i=1; i <= 8; i++)
    {
        int reg = (last_allocated + i) % 8;

        if ((fpr_tmp_pool & (1 << reg)) == 0)
        {
            fpr_tmp_pool |= 1 << reg;
            last_allocated = reg;
            return reg;
        }
    }

    /* No free FP register. Remove last entry from FPR_LRU */
    struct RegisterNode *rn = fpr_lru.remTail();

    /* If dirty, store it back to PPC context */
    if (rn->rn_Dirty) {
        uint8_t ctx = getCTX();
        uint16_t base_offset = __builtin_offsetof(PPCState, FPR) >> 3;

        faultEvicted(rn, 1);
        
        /* Store value from ARM register back into PPC context */
        if (rn->rn_RegNum >= 14 && rn->rn_RegNum <= 31)
        {
            emit(fstd_pimm(rn->rn_ARM, ctx, base_offset + rn->rn_RegNum));
        }
        else
        {
            kprintf("[PPC] Illegal reg %d in IntMapFpr()\n", rn->rn_ARM);
        }
    }

    free_pool.addTail(rn);

    return rn->rn_ARM;
}

void PPCTranslatorContext::freeFPRegister(uint8_t fp_reg)
{
    if (fp_reg > 7)
        return;

    fpr_tmp_pool &= ~(1 << fp_reg);
}


void PPCTranslatorContext::emitAddImmediate(uint8_t rd, int32_t delta)
{
    if (delta < 0) {
        delta = -delta;
        if ((delta & 0xfffff000) == 0) {
            emit(sub_immed(rd, rd, delta));
        } else if ((delta & 0xff000fff) == 0) {
            emit(sub_immed_lsl12(rd, rd, delta >> 12));
        } else {
            uint8_t tmp = allocARMRegister();
            emitLoadImmediate(tmp, (uint32_t)delta);
            emit(sub_reg(rd, rd, tmp, LSL, 0));
            freeARMRegister(tmp);
        }
    } else if (delta > 0) {
        if ((delta & 0xfffff000) == 0) {
            emit(add_immed(rd, rd, delta));
        } else if ((delta & 0xff000fff) == 0) {
            emit(add_immed_lsl12(rd, rd, delta >> 12));
        } else {
            uint8_t tmp = allocARMRegister();
            emitLoadImmediate(tmp, (uint32_t)delta);
            emit(add_reg(rd, rd, tmp, LSL, 0));
            freeARMRegister(tmp);
        }
    }
}

uint8_t PPCTranslatorContext::intMapFPR(uint8_t reg, int load, int set_dirty)
{
    struct RegisterNode *rn;

    /* If register is a fixed-assigned one, return ASAP */
    if (FP_REG_MAPPING[reg] != 0xff) {
        return FP_REG_MAPPING[reg];
    }

    /* Check if register is already in LRU */
    for(auto rn : fpr_lru)
    {
        if (rn->rn_RegNum == reg)
        {
            /* Found it, move it to the top of LRU, return ARM reg number */
            rn->remove();
            fpr_lru.addHead(rn);

            /* Update dirty flag but does not allow to reset it */
            rn->rn_Dirty |= set_dirty;
            return rn->rn_ARM;
        }
    }

    /* Not found. Get a free ARM register */
    uint8_t arm_reg = allocFPRegister();
    if (arm_reg != 0xff)
    {
        /* Get free RegisterNode, we must have some! */
        rn = free_pool.remHead();

        /* Update values in RegisterNode */
        rn->rn_Dirty = set_dirty;
        rn->rn_ARM = arm_reg;
        rn->rn_RegNum = reg;

        if (load) {
            uint8_t ctx = getCTX();
            uint16_t base_offset = __builtin_offsetof(PPCState, FPR) >> 3;
        
            /* Load value from PPC context into ARM register */
            if (reg >= 14 && reg <= 31)
            {
                emit(fldd_pimm(arm_reg, ctx, base_offset + FPR(reg)));
            }
            else
            {
                kprintf("[PPC] Illegal reg %d in IntMapFpr()\n", reg);
            }
        }

        /* Put into FPR_LRU */
        fpr_lru.addHead(rn);

        return arm_reg;
    }
    
    kprintf("[PPC] Run out of free FP registers. That should never happen\n");
    while(1) asm volatile("wfi");
}


FPR PPCTranslatorContext::tryGetFPR(uint8_t reg)
{
    /* If register is a fixed-assigned one, return ASAP */
    if (FP_REG_MAPPING[reg] != 0xff) {
        return FPR(FP_REG_MAPPING[reg]);
    }

    /* Not fixed mapped, check FPR_LRU now */
    for(auto rn : fpr_lru)
    {
        if (rn->rn_RegNum == reg) {
            return FPR(rn->rn_ARM);
        }
    }

    return FPR();
}

void PPCTranslatorContext::setDirtyFPR(uint8_t reg)
{
    /* Register with fixed mapping does not need to be set dirty */
    if (FP_REG_MAPPING[reg] != 0xff) return;

    /* Check if register is already in LRU */
    for(auto rn : fpr_lru)
    {
        if (rn->rn_RegNum == reg) {
            rn->rn_Dirty = 1;
            return;
        }
    }
}

void PPCTranslatorContext::flushAllFPRs()
{
    struct RegisterNode *rn;//, *next;
    uint8_t ctx = tryCTX();
    bool must_flush_ctx = ctx == 0xff;

    while((rn = fpr_lru.remHead()) != nullptr)
    {
        /* If dirty, store it back to PPC context */
        if (rn->rn_Dirty) {
            if (ctx == 0xff) {
                ctx = allocARMRegister();
                emit(mov_simd_to_reg(ctx, CTX_POINTER));
            }

            uint16_t base_offset = __builtin_offsetof(PPCState, FPR) >> 3;
            
            /* Store value from ARM register back into PPC context */
            if (rn->rn_RegNum >= 14 && rn->rn_RegNum <= 31)
            {
                emit(fstd_pimm(rn->rn_ARM, ctx, base_offset + rn->rn_RegNum));
            }
            else
            {
                kprintf("[PPC] Illegal reg %d in FlushAllFPRs()\n", rn->rn_ARM);
            }
        }
        
        /* Mark ARM register as free */
        freeFPRegister(rn->rn_ARM);

        /* Add the node itself to free pool */
        free_pool.addTail(rn);
    }

    if (must_flush_ctx)
        freeARMRegister(ctx);
}

uint8_t PPCTranslatorContext::intMapGPR(uint8_t reg, int load, int set_dirty)
{
    struct RegisterNode *rn;

    /* If register is a fixed-assigned one, return ASAP */
    if (INT_REG_MAPPING[reg] != 0xff) {
        return INT_REG_MAPPING[reg];
    }

    /* Check if register is already in LRU */
    for(auto rn : gpr_lru)
    {
        if (rn->rn_RegNum == reg)
        {
            /* Found it, move it to the top of LRU, return ARM reg number */
            rn->remove();
            gpr_lru.addHead(rn);

            /* Update dirty flag but does not allow to reset it */
            rn->rn_Dirty |= set_dirty;
            return rn->rn_ARM;
        }
    }

    /* Not found. Check if we have free ARM register */
    uint8_t arm_reg = allocARMRegister();
    if (arm_reg != 0xff)
    {
        /* Get free RegisterNode, we must have some! */
        rn = free_pool.remHead();

        /* Update values in RegisterNode */
        rn->rn_Dirty = set_dirty;
        rn->rn_ARM = arm_reg;
        rn->rn_RegNum = reg;

        if (load) {
            /* Load value from PPC context into ARM register */
            switch(reg) {
                case GPRn(14): emit(mov_simd_to_reg(arm_reg, GPR14)); break;
                case GPRn(15): emit(mov_simd_to_reg(arm_reg, GPR15)); break;
                case GPRn(16): emit(mov_simd_to_reg(arm_reg, GPR16)); break;
                case GPRn(17): emit(mov_simd_to_reg(arm_reg, GPR17)); break;
                case GPRn(18): emit(mov_simd_to_reg(arm_reg, GPR18)); break;
                case GPRn(19): emit(mov_simd_to_reg(arm_reg, GPR19)); break;
                case GPRn(20): emit(mov_simd_to_reg(arm_reg, GPR20)); break;
                case GPRn(21): emit(mov_simd_to_reg(arm_reg, GPR21)); break;
                case GPRn(22): emit(mov_simd_to_reg(arm_reg, GPR22)); break;
                case GPRn(23): emit(mov_simd_to_reg(arm_reg, GPR23)); break;
                case GPRn(24): emit(mov_simd_to_reg(arm_reg, GPR24)); break;
                case GPRn(25): emit(mov_simd_to_reg(arm_reg, GPR25)); break;
                case GPRn(26): emit(mov_simd_to_reg(arm_reg, GPR26)); break;
                case GPRn(27): emit(mov_simd_to_reg(arm_reg, GPR27)); break;
                case GPRn(28): emit(mov_simd_to_reg(arm_reg, GPR28)); break;
                case GPRn(29): emit(mov_simd_to_reg(arm_reg, GPR29)); break;
                case GPRn(30): emit(mov_simd_to_reg(arm_reg, GPR30)); break;
                case GPRn(31): emit(mov_simd_to_reg(arm_reg, GPR31)); break;
                case CRn: emit(mov_simd_to_reg(arm_reg, REG_CR)); break;
                case XERn: emit(mov_simd_to_reg(arm_reg, REG_XER)); break;
                case FPSCRn: emit(mov_simd_to_reg(arm_reg, REG_FPSCR)); break;
                default: kprintf("[PPC] Illegal reg %d in IntMapGpr()\n", reg);
            }
        }

        /* Put into GPR_LRU */
        gpr_lru.addHead(rn);

        return arm_reg;
    }
    
    /* No free ARM register? Impossible since AllocARMRegister should flush something! */
    kprintf("[PPC] Run out of free GP registers. That should never happen\n");
    while(1) asm volatile("wfi");
}

GPR PPCTranslatorContext::tryGetGPR(uint8_t reg)
{
    /* If register is a fixed-assigned one, return ASAP */
    if (INT_REG_MAPPING[reg] != 0xff) {
        return GPR(INT_REG_MAPPING[reg]);
    }

    /* Not fixed mapped, check GPR_LRU now */
    for(auto rn : gpr_lru)
    {
        if (rn->rn_RegNum == reg) {
            return GPR(rn->rn_ARM);
        }
    }

    return GPR();
}

void PPCTranslatorContext::setDirtyGPR(uint8_t reg)
{
    /* Register with fixed mapping does not need to be set dirty */
    if (INT_REG_MAPPING[reg] != 0xff) return;

    /* Check if register is already in LRU */
    for(auto rn : gpr_lru)
    {
        if (rn->rn_RegNum == reg) {
            rn->rn_Dirty = 1;
            return;
        }
    }
}

void PPCTranslatorContext::purgeFlushStore()
{
    struct FlushItem flush_store_sorted[20];
    struct FlushItem *last = flush_store_sorted;

    bzero(flush_store_sorted, sizeof(flush_store_sorted));

    /* Naive sorting by usage of lanes */
    for (int lanes = 4; lanes > 0; lanes--)
    {
        for (int i=0; i < 5; i++)
        {
            int count = 0;
            for (int j=0; j < 4; j++) {
                if (flush_store[4 * i + j].Vn != 0) count++;
            }

            if (count == lanes) {
                *last++ = flush_store[4 * i];
                *last++ = flush_store[4 * i + 1];
                *last++ = flush_store[4 * i + 2];
                *last++ = flush_store[4 * i + 3];
            }
        }
    }

    /* Emit stores, register by register, starting at first lane for given register which is there to be stored. */
    int stored = 0;
    do
    {
        stored = 0;
        for (unsigned int vn=0; vn < 5; vn++)
        {
            for (unsigned int lane=0; lane < 4; lane++) {
                if (flush_store_sorted[4 * vn + lane].Vn != 0)
                {
                    /* EMIT actual store */
                    emit(mov_reg_to_simd(
                                flush_store_sorted[4 * vn + lane].Vn,
                                (TS)flush_store_sorted[4 * vn + lane].Size,
                                flush_store_sorted[4 * vn + lane].Pos,
                                flush_store_sorted[4 * vn + lane].ARM)
                    );

                    flush_store_sorted[4 * vn + lane].Vn = 0;
                    stored = 1;
                    break;
                }
            }
        }
    } while(stored);
}

void PPCTranslatorContext::flushAllGPRs()
{
    struct RegisterNode *rn;//, *next;

    bzero(flush_store, sizeof(flush_store));

    while((rn = gpr_lru.remHead()) != nullptr)
    {
        /* If dirty, store it back to PPC context */
        if (rn->rn_Dirty) {
            /* Store value from ARM register back into PPC context */
            switch(rn->rn_RegNum) {
                case GPRn(14): markForFlush(GPR14, rn->rn_ARM); break;
                case GPRn(15): markForFlush(GPR15, rn->rn_ARM); break;
                case GPRn(16): markForFlush(GPR16, rn->rn_ARM); break;
                case GPRn(17): markForFlush(GPR17, rn->rn_ARM); break;
                case GPRn(18): markForFlush(GPR18, rn->rn_ARM); break;
                case GPRn(19): markForFlush(GPR19, rn->rn_ARM); break;
                case GPRn(20): markForFlush(GPR20, rn->rn_ARM); break;
                case GPRn(21): markForFlush(GPR21, rn->rn_ARM); break;
                case GPRn(22): markForFlush(GPR22, rn->rn_ARM); break;
                case GPRn(23): markForFlush(GPR23, rn->rn_ARM); break;
                case GPRn(24): markForFlush(GPR24, rn->rn_ARM); break;
                case GPRn(25): markForFlush(GPR25, rn->rn_ARM); break;
                case GPRn(26): markForFlush(GPR26, rn->rn_ARM); break;
                case GPRn(27): markForFlush(GPR27, rn->rn_ARM); break;
                case GPRn(28): markForFlush(GPR28, rn->rn_ARM); break;
                case GPRn(29): markForFlush(GPR29, rn->rn_ARM); break;
                case GPRn(30): markForFlush(GPR30, rn->rn_ARM); break;
                case GPRn(31): markForFlush(GPR31, rn->rn_ARM); break;
                case CRn: markForFlush(REG_CR, rn->rn_ARM); break;
                case XERn: markForFlush(REG_XER, rn->rn_ARM); break;
                case FPSCRn: emit(mov_reg_to_simd(REG_FPSCR, rn->rn_ARM)); break;
                default: kprintf("[PPC] Illegal reg %d in IntMapGpr()\n", rn->rn_ARM);
            }
        }
        
        /* Mark ARM register as free */
        freeARMRegister(rn->rn_ARM);

        /* Add the node itself to free pool */
        free_pool.addTail(rn);
    }

    purgeFlushStore();
}

void PPCTranslatorContext::storeDirtyGPRs()
{
    bzero(flush_store, sizeof(flush_store));

    for(auto rn : gpr_lru)
    {
        /* If dirty, store it back to PPC context */
        if (rn->rn_Dirty) {
            /* Store value from ARM register back into PPC context */
            switch(rn->rn_RegNum) {
                case GPRn(14): markForFlush(GPR14, rn->rn_ARM); break;
                case GPRn(15): markForFlush(GPR15, rn->rn_ARM); break;
                case GPRn(16): markForFlush(GPR16, rn->rn_ARM); break;
                case GPRn(17): markForFlush(GPR17, rn->rn_ARM); break;
                case GPRn(18): markForFlush(GPR18, rn->rn_ARM); break;
                case GPRn(19): markForFlush(GPR19, rn->rn_ARM); break;
                case GPRn(20): markForFlush(GPR20, rn->rn_ARM); break;
                case GPRn(21): markForFlush(GPR21, rn->rn_ARM); break;
                case GPRn(22): markForFlush(GPR22, rn->rn_ARM); break;
                case GPRn(23): markForFlush(GPR23, rn->rn_ARM); break;
                case GPRn(24): markForFlush(GPR24, rn->rn_ARM); break;
                case GPRn(25): markForFlush(GPR25, rn->rn_ARM); break;
                case GPRn(26): markForFlush(GPR26, rn->rn_ARM); break;
                case GPRn(27): markForFlush(GPR27, rn->rn_ARM); break;
                case GPRn(28): markForFlush(GPR28, rn->rn_ARM); break;
                case GPRn(29): markForFlush(GPR29, rn->rn_ARM); break;
                case GPRn(30): markForFlush(GPR30, rn->rn_ARM); break;
                case GPRn(31): markForFlush(GPR31, rn->rn_ARM); break;
                case CRn: markForFlush(REG_CR, rn->rn_ARM); break;
                case XERn: markForFlush(REG_XER, rn->rn_ARM); break;
                case FPSCRn: emit(mov_reg_to_simd(REG_FPSCR, rn->rn_ARM)); break;
                default: kprintf("[PPC] Illegal reg %d in IntMapGpr()\n", rn->rn_ARM);
            }
        }
    }

    purgeFlushStore();
}

void PPCTranslatorContext::putToLocalState(PPCLocalState *local_state)
{
    local_state->pls_HostOffset = tc_CodePtr - tc_CodeStart;
    local_state->pls_PPCPtr = tc_PPCCodePtr;
    local_state->pls_PCRel = tc_pc_rel;
    for (unsigned i=0; i < sizeof(INT_REG_MAPPING); i++)
    {
        uint8_t map = INT_REG_MAPPING[i];
        if (map == 0xff) {
            for(const auto rn : gpr_lru)
            {
                if (rn->rn_RegNum == i) {
                    map = rn->rn_RegNum;
                    if (rn->rn_Dirty) map |= 0x80;
                    break;
                }
            }
        }
        local_state->pls_RegMap[i] = map;
    }
}
#if 0
static const char* regs[] = { 
    "r00", "r01", "r02", "r03", "r04", "r05", "r06", "r07",
    "r08", "r09", "r10", "r11", "r12", "r13", "r14", "r15",
    "r16", "r17", "r18", "r19", "r20", "r21", "r22", "r23",
    "r24", "r25", "r26", "r27", "r28", "r29", "r30", "r31",
    "cr", "xer", "lr", "ctr", "fpscr" };
#endif
uint32_t* PPCTranslatorContext::save()
{
    RegisterSnapshot *snap = new RegisterSnapshot();

    snap->tc_pc_rel = tc_pc_rel;
    snap->reg_ctx = reg_ctx;
    snap->gpr_tmp_pool = gpr_tmp_pool;
    snap->fpr_tmp_pool = fpr_tmp_pool;

    snap->code_ptr = tc_CodePtr;
    snap->force_c_exit = tc_ForceCExit;

    memcpy(&snap->rn, &rn, sizeof(rn));
    memcpy(&snap->free_pool, &free_pool, sizeof(free_pool));
    memcpy(&snap->gpr_lru, &gpr_lru, sizeof(gpr_lru));
    memcpy(&snap->fpr_lru, &fpr_lru, sizeof(fpr_lru));
#if 0
    kprintf("[PPC] save() dirty regs: ");
    for (auto rn : gpr_lru) {
        if (rn->rn_Dirty) {
            kprintf("%s(w%02d)  ", regs[rn->rn_RegNum], rn->rn_ARM);
        }
    }
    kprintf("\n");
#endif
    snapshots.addHead(snap);
    snap_depth++;

    return tc_CodePtr;
}

uint32_t* PPCTranslatorContext::restore()
{
    RegisterSnapshot *snap = snapshots.remHead();

    if (snap == nullptr) {
        kprintf("[PPC] PPCTranslatorContext: restore() attempted without previous save()\n");
        while(1) asm volatile("wfi");
    }

    uint32_t* old_ptr = tc_CodePtr;

    snap_depth--;
    memcpy(&rn, &snap->rn, sizeof(rn));
    memcpy(&free_pool, &snap->free_pool, sizeof(free_pool));
    memcpy(&gpr_lru, &snap->gpr_lru, sizeof(gpr_lru));
    memcpy(&fpr_lru, &snap->fpr_lru, sizeof(fpr_lru));

    tc_pc_rel = snap->tc_pc_rel;
    reg_ctx = snap->reg_ctx;
    gpr_tmp_pool = snap->gpr_tmp_pool;
    fpr_tmp_pool = snap->fpr_tmp_pool;
    tc_CodePtr = snap->code_ptr;
    tc_ForceCExit = snap->force_c_exit;

    delete snap;

    return old_ptr;
}

} // namespace Emu68::PPC
