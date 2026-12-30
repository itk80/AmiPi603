/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__


#if PI5_RAMPERF
#include "ramperf.h"
#endif
#include <span>

#include <emu68/LRUCache>
#include <emu68/ReturnStack>
#include <emu68/GPR>
#include <emu68/FPR>

#include "config.h"
#include "PPC.h"
#if PPC_IRQ_TIMING
#include "ppc_diagnostics.h"
#endif
#include "A64.h"

namespace Emu68::PPC {

extern ReturnStack return_stack;
extern LRUCache cache;

namespace Emit {

/*
    Checks one MSR bit and raises an exception if the instruction is not allowed. The check is emitted once per
    block: MSR changes only in mtmsr, rfi and on exception entry, and all of them end the block. The object must
    live until the code of the instruction is emitted, the destructor appends the exception path after it.
*/
MSRCheck::MSRCheck(PPCTranslatorContext *t, bool *checked, uint8_t bit, bool fault_if_set, uint16_t vector, uint32_t srr1_bit)
    : tc(t), exception_data(nullptr), exception_size(0)
{
    if (!*checked)
    {
        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();

        /* We need to flush PC now, just in case */
        tc->flushPC();

        tc->emit({
            ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),
            fault_if_set ? tbnz(tmp, bit, 0) : tbz(tmp, bit, 0)
        });

        /* Remember jump location and fixup type */
        fixup_type = FIXUP_TBZ;
        fixup_location = tc->tc_CodePtr - 1;

        /* Now insert the exception path */
        uint32_t *exit_code_start = tc->save();
        tc->emitException(vector, srr1_bit);
        uint32_t *exit_code_end = tc->restore();
        exception_size = exit_code_end - exit_code_start;

        exception_data = new uint32_t[exception_size];

        for (size_t i=0; i < exception_size; i++) {
            exception_data[i] = tc->tc_CodePtr[i];
        }

        *checked = true;
    }
}

MSRCheck::~MSRCheck()
{
    if (exception_data)
    {
        tc->emit(std::span<uint32_t>(exception_data, exception_size));

        uint32_t *exit_code_end = tc->tc_CodePtr;

        tc->emit({
            (uint32_t)(exit_code_end - fixup_location),
            fixup_type,
            1,
            (uint32_t)(exception_size),
            INSN_TO_LE(MARKER_EXIT_BLOCK)
        });

        delete exception_data;
    }
}

extern "C" {
#include "devicetree.h"
}

/*
    Time base and decrementer of the guest count the timer of the ARM core times /emu68/ppc-tb-mul (experiment:
    AmigaOS 4 on the Blizzard PPC model takes its time 12 to 15 times too slowly, as if it expected a time base that
    much faster than the 54 MHz of the Pi 4).
    a factor found by timing "Wait 15"; replace it by the right frequency once it is known where the
    kernel takes its figure from.
*/
static uint32_t tbMul()
{
    static uint32_t mul;
    if (!mul) {
        mul = dt_get_property_value_u32(dt_find_node("/emu68"), "ppc-tb-mul", 1, 0);
        if (!mul) mul = 1;
        if (mul > 1) kprintf("[PPC] time base: ARM timer times %d\n", mul);
    }
    return mul;
}
#if PPC_VIRTUAL_DEC
/* Called from the existing deferred system-operation path with guest state saved.
   Serialize with the timer IRQ so an expired deadline cannot be lost on mtdec. */
void writeDEC(PPCState *ctx, uint32_t value)
{
    const uint32_t scale = tbMul();
    uint64_t flags, now;
    __asm__ volatile("mrs %0, DAIF; msr daifset, #3; isb; mrs %1, CNTPCT_EL0"
                     : "=r"(flags), "=r"(now) :: "memory");
#if PPC_IRQ_TIMING || PI5_RAMPERF
    // Exclude software edges. Keep an earlier deadline if its IRQ raced mtdec.
    const uint64_t due = ctx->dec.scale && now >= ctx->dec.deadline ? ctx->dec.deadline : 0;
#endif
    if (ctx->dec.write(now, value, scale)) {
#if PI5_RAMPERF
        if (!ctx->INT.DEC) rd_deadline(due);
#endif

#if PPC_IRQ_TIMING
        if (!ctx->INT.DEC) {
            ppc_dec_due = due;
#if PPC_IRQ_SPANS
            ppcIrqSeen(&ppc_irq_dec, due, now, PPC_IRQ_MTDEC);
#endif
        }
#endif
        ctx->INT.DEC = 1;
    }
    __asm__ volatile("msr CNTP_CVAL_EL0, %0; msr CNTP_CTL_EL0, %1; isb; msr DAIF, %2"
                     :: "r"(ctx->dec.deadline), "r"(1ULL), "r"(flags) : "memory");
}
#endif

/* reg = reg * factor (64 bits) or reg / factor, in translated code */
static void emitTbScale(PPCTranslatorContext *tc, uint8_t reg, bool divide)
{
    if (tbMul() > 1) {
        GPR k = GPR::allocate();
        tc->emit(mov_immed_u16(k, tbMul(), 0));
        tc->emit(divide ? udiv64(reg, reg, k) : mul64(reg, reg, k));
    }
}

/*
    reg = time base of the guest: the scaled timer of the ARM plus what mtspr TBL/TBU moved it by (PPCState.TBW,
    upper and lower half of a 64-bit offset).
*/
static void emitTimeBase(PPCTranslatorContext *tc, uint8_t reg, bool offset = true)
{
    tc->emit(mrs(reg, sys_CNTPCT_EL0));
    emitTbScale(tc, reg, false);

    if (PPC_SYSTEM_MODE && offset) {
        GPR half = GPR::allocate();

        tc->emit({
            ldr_offset(tc->getCTX(), half, __builtin_offsetof(PPCState, TBW[1])),
            add64_reg(reg, reg, half, LSL, 0),
            ldr_offset(tc->getCTX(), half, __builtin_offsetof(PPCState, TBW[0])),
            add64_reg(reg, reg, half, LSL, 32)
        });
    }
}

/* mtspr TBL (upper = false) or TBU: the other half stays, the offset to the timer of the ARM takes the difference */
[[maybe_unused]] static void emitTimeBaseWrite(PPCTranslatorContext *tc, uint8_t value, bool upper)
{
    GPR timer = GPR::allocate();
    GPR tb = GPR::allocate();
    GPR ctx = tc->getCTX();

    emitTimeBase(tc, timer, false);
    tc->emit({
        ldr_offset(ctx, tb, __builtin_offsetof(PPCState, TBW[1])),
        add64_reg(tb, timer, tb, LSL, 0),
        ldr_offset(ctx, timer, __builtin_offsetof(PPCState, TBW[0])),    /* timer is free for a moment: read again below */
        add64_reg(tb, tb, timer, LSL, 32),
        upper ? bfi64(tb, value, 32, 32) : bfi64(tb, value, 0, 32)
    });
    emitTimeBase(tc, timer, false);
    tc->emit({
        sub64_reg(tb, tb, timer, LSL, 0),
        str_offset(ctx, tb, __builtin_offsetof(PPCState, TBW[1])),
        lsr64(tb, tb, 32),
        str_offset(ctx, tb, __builtin_offsetof(PPCState, TBW[0]))
    });
}

/*
    Hand an MMU operation over to the main loop (PPCMMUOp) and end the block: the address translation is different
    from here on. Call it after advancePC(), the stop marker has to be the last thing emitted.
*/
static void emitMMUOp(PPCTranslatorContext *tc, uint8_t op, uint8_t arg)
{
    if (!PPC_SYSTEM_MODE) return;

    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

    tc->emit({
        str_offset(ctx, arg, __builtin_offsetof(PPCState, MMU_ARG)),
        mov_immed_u16(tmp, op, 0),
        strb_offset(ctx, tmp, __builtin_offsetof(PPCState, INT.MMU)),
        INSN_TO_LE(MARKER_STOP)
    });
}

/* Privileged instruction in user mode: program exception */
struct SupervisorCheck : MSRCheck {
    SupervisorCheck(PPCTranslatorContext *t) : MSRCheck(t, &t->tc_SupervisorChecked, 14, true, 0x700, 0x00040000) {}
};

/*
    PowerPC 750 raises the program exception for every SPR (or TBR) it does not know. Emu68 does
    the same, regardless of the privilege level.

    The functions below return true for registers which are either implemented by Emu68, or exist
    in PowerPC 750. The latter do not raise an exception even if they are not implemented: such
    registers read as zero, writes to them are ignored.
*/
static bool isReadableSPR(uint32_t spr)
{
    switch (spr) {
        case 1:             /* XER */
        case 8:             /* LR */
        case 9:             /* CTR */
        case 18:            /* DSISR */
        case 19:            /* DAR */
        case 22:            /* DEC */
        case 25:            /* SDR1 - not implemented */
        case 26:            /* SRR0 */
        case 27:            /* SRR1 */
        case 268:           /* TBL, user read - same as mftb */
        case 269:           /* TBU, user read - same as mftb */
        case 272 ... 279:   /* SPRG0..SPRG7 */
        case 282:           /* EAR - not implemented */
        case 287:           /* PVR */
        case 528 ... 543:   /* IBAT0..IBAT3, DBAT0..DBAT3 - not implemented */
        case 900 ... 906:   /* Emu68 counters */
        case 916 ... 921:   /* Emu68 JIT status and control */
        case 936 ... 943:   /* Performance monitor, user access - not implemented */
        case 944:           /* BASE */
        case 952 ... 959:   /* Performance monitor - not implemented */
        case 1008:          /* HID0 - not implemented */
        case 1009:          /* HID1 - not implemented */
        case 1010:          /* IABR - not implemented */
        case 1013:          /* DABR - not implemented */
        case 1017:          /* L2CR - not implemented */
        case 1019:          /* ICTC - not implemented */
        case 1020 ... 1022: /* THRM1..THRM3 - not implemented */
            return true;
        default:
            return false;
    }
}

static bool isWritableSPR(uint32_t spr)
{
    switch (spr) {
        case 284:           /* TBL - not implemented */
        case 285:           /* TBU - not implemented */
            return true;
        case 268:           /* TBL/TBU are read here, written through 284/285 */
        case 269:
        case 900 ... 906:   /* Read only on user level, there is no such register for mtspr */
        case 936 ... 943:
            return false;
        default:
            /* Writes to privileged read only registers are ignored, as for PVR in PowerPC 750 */
            return isReadableSPR(spr);
    }
}

/*
    Raise program exception at the current instruction and end the unit. No register may be mapped
    for the instruction before, otherwise its target would be modified.
*/
int emitIllegalInstruction(PPCTranslatorContext *tc)
{
    tc->flushPC();
    tc->emitException(0x700, 0x00080000);       /* illegal instruction */
    tc->emitStop();

    return 1;
}

/*
    eciwx and ecowx. There is no external device and EAR[E] is always 0, therefore both raise
    DSI exception, as PowerPC does in that case.
*/
int externalControl(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

#if PPC_SYSTEM_MODE
    /* EAR is a register there: PPCMMUOp() looks at EAR[E] and at the translation of the address */
    GPR insn = GPR::allocate();

    tc->emit({
        mov_immed_u16(insn, opcode & 0xffff, 0),
        movk_immed_u16(insn, opcode >> 16, 1)
    });
    tc->advancePC(4);
    emitMMUOp(tc, MMU_OP_STRING, insn);

    return 1;
#endif

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    bool store = ((opcode >> 1) & 0x3ff) == 438;

    {
        GPR reg_rb = tc->mapGPRForRead(rb);
        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();

        if (ra == 0) {
            tc->emit(mov_reg(tmp, reg_rb));
        } else {
            tc->emit(add_reg(tmp, tc->mapGPRForRead(ra), reg_rb, LSL, 0));
        }

        tc->emit({
            str_offset(ctx, tmp, __builtin_offsetof(PPCState, DAR)),
            /* Bit 11: EAR[E] was 0, bit 6: store */
            mov_immed_u16(tmp, store ? 0x0210 : 0x0010, 1),
            str_offset(ctx, tmp, __builtin_offsetof(PPCState, DSISR))
        });
    }

    tc->flushPC();
    tc->emitException(0x300);
    tc->emitStop();

    return 1;
}

int mftb(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint32_t tbr = (opcode >> 11) & 0x3ff;
    uint8_t rd = (opcode >> 21) & 31;

    /* tbr is a split field, fix it */
    tbr = ((tbr >> 5) & 0x1f) | ((tbr & 0x1f) << 5);

    if (tbr != 268 && tbr != 269) return emitIllegalInstruction(tc);

    GPR reg_rd = tc->mapGPRForWrite(rd);
    GPR tmp = GPR::allocate();

    emitTimeBase(tc, tmp);

    if (tbr == 268) // TBL
        tc->emit( mov_reg(reg_rd, tmp));
    else // TBH
        tc->emit( lsr64(reg_rd, tmp, 32));

    tc->advancePC(4);

    return 1;
}

#if PPC_SYSTEM_MODE
/* Supervisor SPRs of the 603e which are plain storage in PPCState, -1 if there is no such SPR */
static int systemSPROffset(uint32_t spr)
{
    if (spr >= 528 && spr <= 535) return __builtin_offsetof(PPCState, IBAT) + 4 * (spr - 528);
    if (spr >= 536 && spr <= 543) return __builtin_offsetof(PPCState, DBAT) + 4 * (spr - 536);

    switch (spr) {
        case 25:    return __builtin_offsetof(PPCState, SDR1);
        case 282:   return __builtin_offsetof(PPCState, EAR);
        case 284:   return __builtin_offsetof(PPCState, TBW[0]);
        case 285:   return __builtin_offsetof(PPCState, TBW[1]);
        case 976:   return __builtin_offsetof(PPCState, DMISS);
        case 977:   return __builtin_offsetof(PPCState, DCMP);
        case 978:   return __builtin_offsetof(PPCState, HASH1);
        case 979:   return __builtin_offsetof(PPCState, HASH2);
        case 980:   return __builtin_offsetof(PPCState, IMISS);
        case 981:   return __builtin_offsetof(PPCState, ICMP);
        case 982:   return __builtin_offsetof(PPCState, RPA);
        case 1008:  return __builtin_offsetof(PPCState, HID0);
        case 1009:  return __builtin_offsetof(PPCState, HID1);
        case 1010:  return __builtin_offsetof(PPCState, IABR);
    }

    return -1;
}
#endif

int mfmsr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff801) return -1;

    SupervisorCheck sc(tc);

    uint8_t rd = (opcode >> 21) & 31;

    GPR reg_rd = tc->mapGPRForWrite(rd);
    GPR ctx = tc->getCTX();

    tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, MSR)));

    tc->advancePC(4);

    return 1;
}

int mtmsr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff801) return -1;

    SupervisorCheck sc(tc);
    tc->tc_ForceCExit = true;

    uint8_t rs = (opcode >> 21) & 31;

    GPR reg_rs = tc->mapGPRForRead(rs);
    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

#if PPC_SYSTEM_MODE
    /* All 603e bits are kept, except POW: the core is never put to sleep by the guest */
    tc->emitLoadImmediate(tmp, 0x0003ff73);
    tc->emit({
        and_reg(tmp, reg_rs, tmp, LSL, 0),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR))
    });
#else
    tc->emit({
        /* Clear top + POW, ILE */
        bic_immed(tmp, reg_rs, 16, 16),
        /* Clear IP, IR, DR, RI, LE */
        bic_immed(tmp, tmp, 8, 0),
        /* Set IP again */
        orr_immed(tmp, tmp, 1, 26),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR))
    });
#endif

    /* Stop here */
    tc->advancePC(4);
    tc->emitStop();

    return 1;
}

int mtspr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint32_t spr = (opcode >> 11) & 0x3ff;
    uint8_t rs = (opcode >> 21) & 31;
    /* tbr is a split field, fix it */
    spr = ((spr >> 5) & 0x1f) | ((spr & 0x1f) << 5);

    /* The 603e ignores supervisor SPRs it does not have. The privilege is checked below */
    if (!isWritableSPR(spr) && !(PPC_SYSTEM_MODE && (spr & 0x10))) return emitIllegalInstruction(tc);

    GPR reg_rs = tc->mapGPRForRead(rs);

    if (spr & 0x10) {
        SupervisorCheck sc(tc);

        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();
        GPR tmp2;

        switch(spr) {
            case 18:   /* DSISR */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, DSISR)));
                break;
            case 19:   /* DAR */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, DAR)));
                break;
            case 22:    /* DEC */
#if PPC_VIRTUAL_DEC
                tc->advancePC(4);
                emitMMUOp(tc, MMU_OP_DEC, reg_rs);
                return 1;
#elif PPC_SYSTEM_MODE
            {
                /*
                    The value is unsigned: 0x80000000 and above is a long time, not a timer which already expired
                    (the signed TVAL would fire at once; AmigaOS 4 writes such values). Use the 64-bit compare value.
                */
                GPR cnt = GPR::allocate();
                tc->emit(mov_reg(tmp, reg_rs));
                emitTbScale(tc, tmp, true);
                tc->emit({
                    mrs(cnt, sys_CNTPCT_EL0),
                    add64_reg(cnt, cnt, tmp, LSL, 0),
                    msr(cnt, sys_CNTP_CVAL_EL0),
                    mov_immed_u16(tmp, 1, 0),
                    msr(tmp, sys_CNTP_CTL_EL0)
                });
                break;
            }
#else
                tc->emit({
                    /* Set new counter value, starts immediately counting */
                    msr(reg_rs, sys_CNTP_TVAL_EL0),
                    mov_immed_u16(tmp, 1, 0),
                    /* Set 1 to CNTP_CTL_EL0 to enable timer and unmask interrupt */
                    msr(tmp, sys_CNTP_CTL_EL0)
                });
                break;
#endif
            case 26:    /* SRR0 */
#if PPC_SYSTEM_MODE
                /* All bits are kept, rfi drops the low two */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SRR0)));
#else
                tc->emit({
                    bic_immed(tmp, reg_rs, 2, 0), 
                    str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR0))
                });
#endif
                break;
            case 27:    /* SRR1 */
#if PPC_SYSTEM_MODE
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SRR1)));
                break;
#else
                tc->emit({
                    /* Set IP */
                    orr_immed(tmp, reg_rs, 1, 26),
                    str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1))
                });
                break;
#endif
            case 272:   /* SPRG0 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[0])));
                break;
            case 273:   /* SPRG1 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[1])));
                break;
            case 274:   /* SPRG2 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[2])));
                break;
            case 275:   /* SPRG3 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[3])));
                break;
            case 276:   /* SPRG4 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[4])));
                break;
            case 277:   /* SPRG5 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[5])));
                break;
            case 278:   /* SPRG6 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[6])));
                break;
            case 279:   /* SPRG7 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[7])));
                break;
            case 920:   /* JIT_CONTROL */
                //kprintf("[PPC] JIT_CONTROL written to, need update\n");
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, JIT_CONTROL)));
                break;
            case 921:   /* JIT_CONTROL_2 */
                //kprintf("[PPC] JIT_CONTROL2 written to, need update\n");
                tmp2 = GPR::allocate();
                tc->emit({
                    /* Test if topmost bit was set, if not, skip causing m68k interrupt */
                    tbz(reg_rs, 31, 6),
                        ldr64_offset(ctx, tmp, __builtin_offsetof(PPCState, M68K_FLAG)),
                        mov_immed_u16(tmp2, 255, 0),
                        strb_offset(tmp, tmp2, 0),
                        dsb_ishst(),
                        sev(),
                    and_immed(tmp, reg_rs, 31, 0),
                    str_offset(ctx, tmp, __builtin_offsetof(PPCState, JIT_CONTROL2))
                });
                break;
            case 944:   /* BASE */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, BASEREG)));
                break;
#if PPC_SYSTEM_MODE
            default:
            {
                /* An SPR the 603e does not have is ignored in supervisor mode */
                int offset = systemSPROffset(spr);
                if (spr >= 528 && spr <= 543) {
                    /* BAT: reserved bits read back as zero. Upper: BEPI, BL, Vs, Vp. Lower: BRPN, WIMG, PP */
                    tc->emitLoadImmediate(tmp, (spr & 1) ? 0xfffe007b : 0xfffe1fff);
                    tc->emit({
                        and_reg(tmp, reg_rs, tmp, LSL, 0),
                        str_offset(ctx, tmp, offset)
                    });
                    tc->advancePC(4);
                    emitMMUOp(tc, MMU_OP_BAT, tmp);
                    return 1;
                }
                else if (spr == 284 || spr == 285)
                    emitTimeBaseWrite(tc, reg_rs, spr == 285);
                else if (offset >= 0)
                    tc->emit(str_offset(ctx, reg_rs, offset));
                break;
            }
#else
            default:    /* Read only or not implemented, ignore */
                break;
#endif
        }

        tc->advancePC(4);

        return 1;
    } else {
        /* Accessing user level SPRs */
        switch(spr) {
            case 1:
            {
                /* SO, OV, CA and the byte count: the other bits of XER are not there */
                GPR reg_xer = tc->tryGetGPR(XERn);
                if (reg_xer.isValid()) {
                    tc->emit( and_immed(reg_xer, reg_rs, 10, 3));
                    tc->setDirtyGPR(XERn);
                } else {
                    GPR bits = GPR::allocate();
                    tc->emit({ and_immed(bits, reg_rs, 10, 3), mov_reg_to_simd(REG_XER, bits) });
                }
                break;
            }
            case 8:
                tc->emit( mov_reg(tc->mapGPRForWrite(LRn), reg_rs));
                return_stack.reset();
                break;
            case 9:
                tc->emit( mov_reg(tc->mapGPRForWrite(CTRn), reg_rs));
                break;
            default:
                return -1;
        }
    }

    tc->advancePC(4);

    return 1;
}

int mfspr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint32_t spr = (opcode >> 11) & 0x3ff;
    uint8_t rd = (opcode >> 21) & 31;
    /* tbr is a split field, fix it */
    spr = ((spr >> 5) & 0x1f) | ((spr & 0x1f) << 5);

    if (!isReadableSPR(spr) && !(PPC_SYSTEM_MODE && (spr & 0x10))) return emitIllegalInstruction(tc);

    if (spr & 0x10)
    {
        SupervisorCheck sc(tc);

        GPR reg_rd = tc->mapGPRForWrite(rd);
        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();

        switch(spr) {
            case 18:    /* DSISR */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, DSISR)));
                break;
            case 19:    /* DAR */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, DAR)));
                break;
            case 22:    /* DEC */
#if PPC_VIRTUAL_DEC
                emitTimeBase(tc, reg_rd, false);
                tc->emit({
                    ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, dec.bias)),
                    sub_reg(reg_rd, tmp, reg_rd, LSL, 0)
                });
#else
                tc->emit(mrs(reg_rd, sys_CNTP_TVAL_EL0));
                if (tbMul() > 1) {
                    GPR k = GPR::allocate();
                    tc->emit(mov_immed_u16(k, tbMul(), 0));
                    tc->emit(mul(reg_rd, reg_rd, k));
                }
#endif
                break;
            case 26:    /* SRR0 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SRR0)));
                break;
            case 27:    /* SRR1 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SRR1)));
                break;
            case 272:   /* SPRG0 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[0])));
                break;
            case 273:   /* SPRG1 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[1])));
                break;
            case 274:   /* SPRG2 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[2])));
                break;
            case 275:   /* SPRG3 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[3])));
                break;
            case 276:   /* SPRG4 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[4])));
                break;
            case 277:   /* SPRG5 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[5])));
                break;
            case 278:   /* SPRG6 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[6])));
                break;
            case 279:   /* SPRG7 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[7])));
                break;
            case 287:   /* PVR */
#if PPC_SYSTEM_MODE
                tc->emitLoadImmediate(reg_rd, PPC_SYSTEM_PVR);
#else
                tc->emit({
                    mov_immed_u16(reg_rd, (EMU68_VERSION_MAJOR << 8) | EMU68_VERSION_MINOR, 0),
                    movk_immed_u16(reg_rd, 0xee68, 1)
                });
#endif
                break;
            case 916:   /* JIT_CACHE_TOTAL */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CACHE_TOTAL)));
                break;
            case 917:   /* JIT_CACHE_FREE */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CACHE_FREE)));
                break;
            case 918:   /* JIT_CACHE_MISS */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CACHE_MISS)));
                break;
            case 919:   /* JIT_UNIT_COUNT */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_UNIT_COUNT)));
                break;
            case 920:   /* JIT_CONTROL */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CONTROL)));
                break;
            case 921:   /* JIT_CONTROL_2 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CONTROL2)));
                break;
            case 944:   /* BASE */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, BASEREG)));
                break;
#if PPC_SYSTEM_MODE
            default:
            {
                int offset = systemSPROffset(spr);
                tc->emit(offset >= 0 ? ldr_offset(ctx, reg_rd, offset) : mov_immed_u16(reg_rd, 0, 0));
                break;
            }
#else
            default:    /* Not implemented, reads as zero */
                tc->emit(mov_immed_u16(reg_rd, 0, 0));
                break;
#endif
        }

        tc->advancePC(4);
    
        return 1;
    }
    else
    {
        GPR tmp;
        GPR reg_rd = tc->mapGPRForWrite(rd);

        /* Accessing user level SPRs */
        switch(spr) {
            case 1:
                tc->emit( mov_reg(reg_rd, tc->mapGPRForRead(XERn)));
                break;
            case 8:
                tc->emit( mov_reg(reg_rd, tc->mapGPRForRead(LRn)));
                break;
            case 9:
                tc->emit( mov_reg(reg_rd, tc->mapGPRForRead(CTRn)));
                break;
            case 900: /* INSNCNTLO - lower 32 bits of PPC instruction counter */
                tmp = GPR::allocate();
                tc->emit({ 
                    mov_simd_to_reg(tmp, CTX_INSN_COUNT),
                    add64_immed(tmp, tmp, tc->tc_InsnCount & 0xfff)
                });
                if (tc->tc_InsnCount & 0xfff000)
                    tc->emit(add64_immed_lsl12(tmp, tmp, tc->tc_InsnCount >> 12));
                tc->emit(mov_reg(reg_rd, tmp));
                break;
            case 901: /* INSNCNTHI - higher 32 bits of PPC instruction counter */
                tmp = GPR::allocate();
                tc->emit({
                    mov_simd_to_reg(tmp, CTX_INSN_COUNT),
                    add64_immed(tmp, tmp, tc->tc_InsnCount & 0xfff)
                });
                if (tc->tc_InsnCount & 0xfff000)
                    tc->emit(add64_immed_lsl12(tmp, tmp, tc->tc_InsnCount >> 12));
                tc->emit(lsr64(reg_rd, tmp, 32));
                break;
            case 902: /* ARMCNTLO - lower 32 bits of ARM instruction counter */
                tmp = GPR::allocate();
                tc->emit({
                    mrs(tmp, sys_PMCCNTR_EL0),
                    mov_reg(reg_rd, tmp)
                });
                break;
            case 903: /* ARMCNTHI - higher 32 bits of ARM instruction counter */
                tmp = GPR::allocate();
                tc->emit({
                    mrs(tmp, sys_PMCCNTR_EL0),
                    lsr64(reg_rd, tmp, 32)
                });
                break;
            case 268: /* TBL - mfspr form of mftb, emitted by newer compilers (Power ISA 2.x) */
                tmp = GPR::allocate();
                emitTimeBase(tc, tmp);
                tc->emit(mov_reg(reg_rd, tmp));
                break;
            case 269: /* TBU */
                tmp = GPR::allocate();
                emitTimeBase(tc, tmp);
                tc->emit(lsr64(reg_rd, tmp, 32));
                break;
            case 904: /* CNTFRQ - Decrementer counter frequency */
                tc->emit(mrs(reg_rd, sys_CNTFRQ_EL0));
                break;
            case 905: /* IDLELO - lower 32 bits of the time spent in wait/waitrsv (CNTPCT ticks) */
                tmp = GPR::allocate();
                tc->emit({
                    ldr64_offset(tc->getCTX(), tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
                    mov_reg(reg_rd, tmp)
                });
                break;
            case 906: /* IDLEHI - higher 32 bits of the time spent in wait/waitrsv (CNTPCT ticks) */
                tmp = GPR::allocate();
                tc->emit({
                    ldr64_offset(tc->getCTX(), tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
                    lsr64(reg_rd, tmp, 32)
                });
                break;
            default:    /* Not implemented, reads as zero */
                tc->emit(mov_immed_u16(reg_rd, 0, 0));
                break;
        }
    }

    tc->advancePC(4);

    return 1;
}

int tw(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* sanity check */
    if (opcode & 0x00000001) return -1;

    uint8_t to = (opcode >> 21) & 31;

    if (to == 0)
    {
        /* Not expecting any condition generating exception so skip */
        tc->emit(nop());
        tc->advancePC(4);
        return 1;
    }
    else if (to == 31)
    {
        /* All bits set, trap always */
        tc->flushPC();
        tc->emitException(0x700, 0x00020000);    /* trap */
        tc->emitStop();
        return 1;
    }
    else
    {
        tc->flushPC();
    }

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = tc->mapGPRForRead(ra);
    GPR reg_rb = tc->mapGPRForRead(rb);
    int number_of_cases = 0;
    uint32_t *locations[5];

    /* Emit comparison */
    tc->emit(cmp_reg(reg_ra, reg_rb, LSL, 0));
    
    if (to & 1) {
        tc->emit(b_cc(A64_CC_HI, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 2) {
        tc->emit(b_cc(A64_CC_CC, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 4) {
        tc->emit(b_cc(A64_CC_EQ, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 8) {
        tc->emit(b_cc(A64_CC_GT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 16) {
        tc->emit(b_cc(A64_CC_LT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }

    /* The exception path is executed conditionally, it must not change state of the main path */
    uint32_t *exit_code_start = tc->save();
    tc->emitException(0x700, 0x00020000);
    uint32_t *exit_code_end = tc->restore();
    tc->tc_CodePtr = exit_code_end;

    /* Insert additional exit points */
    for (int i=0; i < number_of_cases; i++) {
        tc->emit({ 
            (uint32_t)(exit_code_end - locations[i]),
            FIXUP_BCC
        });
    }

    tc->emit({
        (uint32_t)number_of_cases,
        (uint32_t)(exit_code_end - exit_code_start),
        INSN_TO_LE(MARKER_EXIT_BLOCK)
    });

    tc->advancePC(4);

    return 1;
}

int twi(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t to = (opcode >> 21) & 31;

    if (to == 0)
    {
        /* Not expecting any condition generating exception so skip */
        tc->emit(nop());
        tc->advancePC(4);
        return 1;
    }
    else if (to == 31)
    {
        /* All bits set, trap always */
        tc->flushPC();
        tc->emitException(0x700, 0x00020000);    /* trap */
        tc->emitStop();
        return 1;
    }
    else
    {
        tc->flushPC();
    }

    uint8_t ra = (opcode >> 16) & 31;
    uint16_t imm = opcode & 0xffff;
    int32_t simm = (int16_t)imm;

    GPR reg_ra = tc->mapGPRForRead(ra);

    int number_of_cases = 0;
    uint32_t *locations[5];

    /* Is the immediate in range for CMP? */
    if ((simm & 0xfffff000) == 0) {
        tc->emit( cmp_immed(reg_ra, simm));
    }
    else if ((simm & 0xff000fff) == 0) {
        tc->emit( cmp_immed_lsl12(reg_ra, simm >> 12));
    }
    else {
        GPR tmp = GPR::allocate();

        tc->emitLoadImmediate(tmp, simm);
        tc->emit(cmp_reg(reg_ra, tmp, LSL, 0));
    }

    if (to & 1) {
        tc->emit(b_cc(A64_CC_HI, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 2) {
        tc->emit(b_cc(A64_CC_CC, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 4) {
        tc->emit(b_cc(A64_CC_EQ, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 8) {
        tc->emit(b_cc(A64_CC_GT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 16) {
        tc->emit(b_cc(A64_CC_LT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }

    /* The exception path is executed conditionally, it must not change state of the main path */
    uint32_t *exit_code_start = tc->save();
    tc->emitException(0x700, 0x00020000);
    uint32_t *exit_code_end = tc->restore();
    tc->tc_CodePtr = exit_code_end;

    /* Insert additional exit points */
    for (int i=0; i < number_of_cases; i++) {
        tc->emit({ 
            (uint32_t)(exit_code_end - locations[i]),
            FIXUP_BCC
        });
    }

    tc->emit({
        (uint32_t)number_of_cases,
        (uint32_t)(exit_code_end - exit_code_start),
        INSN_TO_LE(MARKER_EXIT_BLOCK)
    });

    tc->advancePC(4);

    return 1;
}

int wait(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check: reserved bits 6-8, 11-20 and 31 must be zero */
    if (opcode & 0x039ff801) return -1;

    uint8_t wc = (opcode >> 21) & 3;
    GPR timereg = GPR::allocate();
    GPR tmp = GPR::allocate();
    GPR ctx = tc->getCTX();
    
    tc->emit(mrs(timereg, sys_CNTPCT_EL0));

    switch (wc) {
        case 0: {
#if PPC_BRIDGE && !PPC_BOARD
            /* The emulator behind the test bench does not know INT64, only the main loop looks for its events */
            (void)ctx;
#else
            GPR base = GPR::allocate();
            tc->emit({
                add64_immed(base, ctx, __builtin_offsetof(PPCState, INT64)),
                ldxr64(base, tmp),
                cbnz_64(tmp, 3),
                wfe(),
                b(-3),

                /* Account the time spent waiting, as for waitrsv below */
                mrs(tmp, sys_CNTPCT_EL0),
                sub64_reg(timereg, tmp, timereg, LSL, 0),
                ldr64_offset(ctx, tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
                add64_reg(timereg, timereg, tmp, LSL, 0),
                str64_offset(ctx, timereg, __builtin_offsetof(PPCState, IDLE_TIME))
            });
#endif
            tc->advancePC(4);
            tc->flushPC();
            tc->emitStop();

            /* PC is already advanced and flushed, do not advance it again below */
            return 1;
        }
        case 1: /* waitrsv: wait until the reservation (exclusive monitor) is lost */
            tc->emit(wfe());
            break;
        default:
            return -1;
    }

    tc->emit({
        mrs(tmp, sys_CNTPCT_EL0),
        sub64_reg(timereg, tmp, timereg, LSL, 0),
        ldr64_offset(ctx, tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
        add64_reg(timereg, timereg, tmp, LSL, 0),
        str64_offset(ctx, timereg, __builtin_offsetof(PPCState, IDLE_TIME))
    });

    tc->advancePC(4);

    return 1;
}

int eieio(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03fff800) return -1;

    tc->emit(dmb_sy());

    tc->advancePC(4);

    return 1;
}

int isync(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03fff801) return -1;

    /* advancePC() may emit code, the stop marker has to be the last thing */
    tc->emit(isb());
    tc->advancePC(4);
    tc->emitStop();

    return 1;
}

int icbi(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    GPR ctx = tc->getCTX();
    GPR base = GPR::allocate();
    GPR cnt = GPR::allocate();
    GPR fill = GPR::allocate();

    /*
        PPC Architecture allows that icbi flushes more than requested. This is what
        will be done here.
    */
    tc->emit({
        /* Load offset for LRU cache */
        mov_immed_u16(base, (uint16_t)(uintptr_t)cache.cacheLoc(), 0),
        movk_immed_u16(base, (uint16_t)((uintptr_t)cache.cacheLoc() >> 16), 1),

        /* make "high" address from offset */
        orr64_immed(base, base, 25, 25, 1),

        /* Load fill values */
        movn64_immed_u16(fill, 0, 0),

        /* Load counter */
        mov_immed_u16(cnt, EMU68_LRU_SET_COUNT * EMU68_LRU_WAY_COUNT, 0),

        /* In the loop: */
        stp64_postindex(base, fill, XZR, 16),
        subs_immed(cnt, cnt, 1),
        b_cc(A64_CC_NE, -2),

        /* Upper base bits are still valid, update lower ones */
        movk64_immed_u16(base, (uint16_t)(uintptr_t)cache.allocLoc(), 0),
        movk64_immed_u16(base, (uint16_t)((uintptr_t)cache.allocLoc() >> 16), 1),

        /* Load counter, we clear 4 items with one stp */
        mov_immed_u16(cnt, EMU68_LRU_SET_COUNT / 4, 0),

        /* In the loop: */
        stp64_postindex(base, fill, fill, 16),
        subs_immed(cnt, cnt, 1),
        b_cc(A64_CC_NE, -2),

#if PPC_SYSTEM_MODE
        /* Last but not least - next epoch, same as nextUnits() */
        mov64_immed_u16(fill, JIT_EPOCH_UNITS_STEP, 2),
        ldr64_offset(ctx, cnt, __builtin_offsetof(PPCState, JIT_EPOCH)),
        add64_reg(cnt, cnt, fill, LSL, 0),
        add64_immed(cnt, cnt, 1),
        str64_offset(ctx, cnt, __builtin_offsetof(PPCState, JIT_EPOCH)),
#else
        /* Last but not least - increase epoch, same as JIT_EPOCH_NEXT_UNITS */
        ldr64_offset(ctx, cnt, __builtin_offsetof(PPCState, JIT_EPOCH)),
        orr64_immed(cnt, cnt, 32, 0, 1),
        add64_immed(cnt, cnt, 1),
        str64_offset(ctx, cnt, __builtin_offsetof(PPCState, JIT_EPOCH)),
#endif
    });

    tc->advancePC(4);

#if PPC_SYSTEM_MODE
    /*
        End the block here. Code after icbi may branch straight into the invalidated range without isync,
        and a branch target already inlined in this block would still be the old code.
    */
    tc->emitStop();
#endif

    return 1;
}

int sync(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff800) return -1;

    uint8_t op = (opcode >> 21) & 31;

    switch(op) {
        case 0:
            tc->emit(dmb_sy());
            break;
        case 1:
            tc->emit(dmb_ish());
            break;
        default:
            return -1;
    }

    tc->advancePC(4);

    return 1;
}

int dcbst(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit({
        dsb_sy(),
        dc_cvac(base),
        dsb_sy()
    });

    tc->advancePC(4);

    return 1;
}

int dcbtst(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit(prfm_pst(base));

    tc->advancePC(4);

    return 1;
}

int dcbt(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit(prfm_pld(base));

    tc->advancePC(4);

    return 1;
}

int dcbf(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit({
        dsb_sy(),
        dc_civac(base),
        dsb_sy()
    });

    tc->advancePC(4);

    return 1;
}

int dcbz(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base = GPR::allocate();

    if (ra == 0) {
        GPR reg = GPR(reg_rb.get());
        tc->emit(bic_immed(base, reg, 5, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit({
            add_reg(base, reg_ra, reg_rb, LSL, 0),
            bic_immed(base, base, 5, 0)
        });
    }

    tc->emit({
        stp64(base, XZR, XZR, 0),
        stp64(base, XZR, XZR, 16)
    });

    tc->advancePC(4);

    return 1;
}

int dcba(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit({
        prfm_pst(base)
    });

    tc->advancePC(4);

    return 1;
}

int dcbi(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    SupervisorCheck sc(tc);

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    /*
        The host cache line is 64 bytes, the PowerPC one 32. A plain DC IVAC would
        discard dirty data in the neighbouring 32 bytes, which a real PowerPC never
        touches, so the line is written back before it is invalidated. This differs
        from a real dcbi only in that modified data in the block itself reaches
        memory instead of being discarded.
    */
    tc->emit({
        dc_civac(base)
    });
    
    tc->advancePC(4);
    
    return 1;
}

int sc(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode != 0x44000002) return -1;

    /* Advance program counter by 4 */
    tc->advancePC(4);

    /* Flush it - this is a point of no return */
    tc->flushPC();

    /* Emit exception itself */
    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

#if PPC_SYSTEM_MODE
    (void)tmp;
    tc->emitEnterException(ctx, 0xc00, 0);
#else
    tc->emit({
        /* Store MSR into SRR1, Store PC into SRR0 */
        ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1)),
        str_offset(ctx, REG_PC, __builtin_offsetof(PPCState, SRR0)),
        
        /* Set supervisor mode in MSR, clear EE to disable interrupts */
        bic_immed(tmp, tmp, 2, 18),

        /* Load new program counter */
        mov_immed_u16(REG_PC, 0xc00, 0),
        movk_immed_u16(REG_PC, 0xfff0, 1),

        /* Store updated MSR */
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR))
    });

#endif

    tc->emitStop();

    return 1;
}

/* Segment registers. mtsr/mfsr name the register in the opcode, mtsrin/mfsrin take it from the top 4 bits of rB */
static int segmentRegister(PPCTranslatorContext *tc, uint32_t opcode, bool store, bool indirect)
{
    /* Sanity check */
    if (opcode & (indirect ? 0x001f0001 : 0x0010f801)) return -1;

    SupervisorCheck sc(tc);

    uint8_t rs = (opcode >> 21) & 31;
    GPR reg = store ? tc->mapGPRForRead(rs) : tc->mapGPRForWrite(rs);
    GPR ctx = tc->getCTX();

    GPR seg = GPR::allocate();

    if (indirect) {
        GPR reg_rb = tc->mapGPRForRead((opcode >> 11) & 31);
        GPR tmp = GPR::allocate();

        tc->emit({
            lsr(seg, reg_rb, 28),
            add64_reg(tmp, ctx, seg, LSL, 2),
            store ? str_offset(tmp, reg, __builtin_offsetof(PPCState, SR[0]))
                  : ldr_offset(tmp, reg, __builtin_offsetof(PPCState, SR[0]))
        });
    } else {
        uint8_t sr = (opcode >> 16) & 15;

        tc->emit({
            mov_immed_u16(seg, sr, 0),
            store ? str_offset(ctx, reg, __builtin_offsetof(PPCState, SR) + 4 * sr)
                  : ldr_offset(ctx, reg, __builtin_offsetof(PPCState, SR) + 4 * sr)
        });
    }

    tc->advancePC(4);

    if (store)
        emitMMUOp(tc, MMU_OP_SR, seg);

    return 1;
}

int mtsr(PPCTranslatorContext *tc, uint32_t opcode) { return segmentRegister(tc, opcode, true, false); }
int mtsrin(PPCTranslatorContext *tc, uint32_t opcode) { return segmentRegister(tc, opcode, true, true); }
int mfsr(PPCTranslatorContext *tc, uint32_t opcode) { return segmentRegister(tc, opcode, false, false); }
int mfsrin(PPCTranslatorContext *tc, uint32_t opcode) { return segmentRegister(tc, opcode, false, true); }

/* TLB maintenance: tlbie, tlbld and tlbli work on the software TLB of PPC_MMU.cpp, rB is the effective address */
static int tlbOperation(PPCTranslatorContext *tc, uint32_t opcode, uint32_t illegal, uint8_t op)
{
    /* Sanity check */
    if (opcode & illegal) return -1;

    SupervisorCheck sc(tc);

    if (op) {
        GPR reg_rb = tc->mapGPRForRead((opcode >> 11) & 31);

        tc->advancePC(4);
        emitMMUOp(tc, op, reg_rb);
    } else {
        tc->emit(nop());
        tc->advancePC(4);
    }

    return 1;
}

int tlbie(PPCTranslatorContext *tc, uint32_t opcode) { return tlbOperation(tc, opcode, 0x03ff0001, MMU_OP_TLBIE); }
int tlbsync(PPCTranslatorContext *tc, uint32_t opcode) { return tlbOperation(tc, opcode, 0x03fff801, 0); }
int tlbld(PPCTranslatorContext *tc, uint32_t opcode) { return tlbOperation(tc, opcode, 0x03ff0001, MMU_OP_TLBLD); }
int tlbli(PPCTranslatorContext *tc, uint32_t opcode) { return tlbOperation(tc, opcode, 0x03ff0001, MMU_OP_TLBLI); }

int rfi(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode != 0x4c000064) return -1;

    SupervisorCheck sc(tc);
    tc->tc_ForceCExit = true;

    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();
#if PPC_SYSTEM_MODE
    GPR tmp2 = GPR::allocate();
#endif

    tc->emit({
        /* Load SRR1, store into MSR */
        ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1)),
#if PPC_SYSTEM_MODE
        /* 603e: MSR[16-31] come from SRR1, without the two reserved bits. POW, TGPR and ILE are cleared */
        mov_immed_u16(tmp2, 0xff73, 0),
        and_reg(tmp, tmp, tmp2, LSL, 0),
#else
        bic_immed(tmp, tmp, 1, 14),
#endif
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),

        /* Load SRR0, store into PC */
        ldr_offset(ctx, REG_PC, __builtin_offsetof(PPCState, SRR0)),
        bic_immed(REG_PC, REG_PC, 2, 0),
    });

    tc->resetOffsetPC();

    /* This instruction exits the JIT loop */
    tc->emitStop();

    return 1;
}

} // Emit

} // Emu68::PPC
