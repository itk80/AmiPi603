/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <emu68/FPR>
#include <emu68/GPR>
#include <emu68/ppc/Opcode>

#include "config.h"
#include "PPC.h"
#include "A64.h"

namespace Emu68::PPC::Emit {

#if PPC_NAN_PROPAGATION
/*
    If the result is a NaN, PowerPC returns the first NaN operand (frA, frB, frC) made quiet, or the default NaN
    when no operand is a NaN. ARM picks a signaling NaN before a quiet one and may flip the sign of the addend.
    Operand 0xff is not used.
*/
static void fixNaN(PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_ra, uint8_t reg_rb, uint8_t reg_rc)
{
    FPR tmp = FPR::allocate();
    GPR nan = GPR::allocate();
    uint8_t ops[3] = { reg_rc, reg_rb, reg_ra };    // Lowest priority first
    int count = 0;

    for (int i = 0; i < 3; i++) {
        if (ops[i] != 0xff)
            count += 2;
    }

    tc->emit({
        fcmpd(reg_rd, reg_rd),
        b_cc(A64_CC_VC, 6 + count),                 // Not a NaN, skip all of it
        mov64_immed_u16(nan, 0x7ff8, 3),            // Default NaN
        fmov_from_reg(tmp, nan)
    });

    for (int i = 0; i < 3; i++) {
        if (ops[i] != 0xff) {
            tc->emit({
                fcmpd(ops[i], ops[i]),
                fcseld(tmp, ops[i], tmp, A64_CC_VS)
            });
        }
    }

    tc->emit({
        fmov_to_reg(nan, tmp),
        orr64_immed(nan, nan, 1, 13, 1),            // Make it quiet
        fmov_from_reg(reg_rd, nan)
    });
}
#endif

static void summarizeFPSCR(PPCTranslatorContext *tc, uint8_t reg_fpscr);
static void summarizeFPSCR(PPCTranslatorContext *tc, uint8_t reg_fpscr, uint8_t tmp, uint8_t mask);

// No host SIMD register is permanently free. Context memory survives both C and fast indirect dispatch.
static void deferFPRF(PPCTranslatorContext *tc, uint8_t result, bool single)
{
    GPR ctx = tc->getCTX();
    GPR pending = GPR::allocate();

    tc->emit({
        fstd_pimm(result, ctx, __builtin_offsetof(PPCState, fprf_result) >> 3),
        mov_immed_u16(pending, single ? 897 : 1, 0),
        str_offset(ctx, pending, __builtin_offsetof(PPCState, fprf_pending))
    });
}

// Classify raw bits: no host FP flags are changed, including for a NaN. Single results are already widened.
// Keep the integer-only C counterpart in fprf.hpp in sync.
static void resolveFPRF(PPCTranslatorContext *tc, uint8_t reg_fpscr)
{
    GPR ctx = tc->getCTX();
    GPR limit = GPR::allocate();
    GPR bits = GPR::allocate();
    GPR exponent = GPR::allocate();
    GPR sign = GPR::allocate();
    GPR result = GPR::allocate();

    // Allocate before the first branch: allocator spills must execute on every path.
    tc->emit(ldr_offset(ctx, limit, __builtin_offsetof(PPCState, fprf_pending)));
    uint32_t* done = tc->tc_CodePtr;
    tc->emit(cbz(limit, 0));
    tc->emit({
        ldr64_offset(ctx, bits, __builtin_offsetof(PPCState, fprf_result)),
        ubfx64(exponent, bits, 52, 11),
        lsr64(sign, bits, 63),
        mov_immed_u16(result, 4, 0),
        lslv(result, result, sign),                 // +normal = 4, -normal = 8
        cmp_immed(exponent, 0x7ff)
    });
    uint32_t* special = tc->tc_CodePtr;
    tc->emit(b_cc(A64_CC_EQ, 0));
    tc->emit(cmp_reg(exponent, limit, LSL, 0));
    uint32_t* normal = tc->tc_CodePtr;
    tc->emit(b_cc(A64_CC_CS, 0));
    tc->emit({
        orr_immed(result, result, 1, 28),           // Denormal: C = 1
        lsl64(bits, bits, 1),                      // Remove sign, test for zero
        ubfiz(sign, sign, 4, 1),
        orr_immed(sign, sign, 1, 31),               // +zero = 2, -zero = 0x12
        cmp64_immed(bits, 0),
        csel(result, sign, result, A64_CC_EQ)
    });
    uint32_t* tiny = tc->tc_CodePtr;
    tc->emit(b(0));
    *special = b_cc(A64_CC_EQ, tc->tc_CodePtr - special);
    tc->emit({
        lsl64(bits, bits, 12),                      // Fraction only
        orr_immed(result, result, 1, 0),            // Infinity: normal | FU
        mov_immed_u16(sign, 0x11, 0),               // Quiet NaN
        cmp64_immed(bits, 0),
        csel(result, sign, result, A64_CC_NE)
    });
    *normal = b_cc(A64_CC_CS, tc->tc_CodePtr - normal);
    *tiny = b(tc->tc_CodePtr - tiny);
    tc->emit({
        bfi(reg_fpscr, result, 12, 5),
        str_offset(ctx, 31, __builtin_offsetof(PPCState, fprf_pending))
    });
    *done = cbz(limit, tc->tc_CodePtr - done);
}

/*
    The exception bits of FPSCR are sticky, and so are the cumulative flags of the ARM (FPSR): the operations leave
    them there and whoever looks at FPSCR collects them first. OX, UX, ZX and XX map one to one; FX is set when a bit
    is new.
    the invalid operation flag of the ARM does not say which, it becomes VXSNAN (VX is right, the kind may
    not be); FR and FI are not kept; no exceptions for MSR[FE0,FE1]. FPRF is deferred separately.
*/
static void collectFlags(PPCTranslatorContext *tc, uint8_t reg_fpscr, bool resolve_class = true)
{
    if (resolve_class) {
        resolveFPRF(tc, reg_fpscr);
    }

    GPR fpsr = GPR::allocate();
    GPR bits = GPR::allocate();
    GPR tmp = GPR::allocate();

    tc->emit({
        mrs(fpsr, sys_FPSR),
        tst_immed(fpsr, 5, 0)
    });
    uint32_t* clean = tc->tc_CodePtr;
    tc->emit(b_cc(A64_CC_EQ, 0));
    tc->emit({
        ubfx(bits, fpsr, 2, 1),                     // OFC
        lsl(bits, bits, 28),                        // OX
        ubfx(tmp, fpsr, 3, 1),                      // UFC
        orr_reg(bits, bits, tmp, LSL, 27),          // UX
        ubfx(tmp, fpsr, 1, 1),                      // DZC
        orr_reg(bits, bits, tmp, LSL, 26),          // ZX
        ubfx(tmp, fpsr, 4, 1),                      // IXC
        orr_reg(bits, bits, tmp, LSL, 25),          // XX
        ubfx(tmp, fpsr, 0, 1),                      // IOC
        orr_reg(bits, bits, tmp, LSL, 24),          // VXSNAN
        bics_reg(tmp, bits, reg_fpscr, LSL, 0),
        cset(tmp, A64_CC_NE),
        orr_reg(reg_fpscr, reg_fpscr, tmp, LSL, 31),    // FX
        orr_reg(reg_fpscr, reg_fpscr, bits, LSL, 0),
        and_immed(fpsr, fpsr, 27, 27),              // the five flags are taken
        msr(fpsr, sys_FPSR)
    });
    // Reuse already allocated temporaries so the clean path cannot skip an allocator spill.
    summarizeFPSCR(tc, reg_fpscr, tmp, bits);
    *clean = b_cc(A64_CC_EQ, tc->tc_CodePtr - clean);
}

/* Rc forms: CR1 gets FX, FEX, VX and OX from FPSCR */
static void setCR1(PPCTranslatorContext *tc)
{
    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);
    GPR reg_cr = tc->mapGPRForReadAndWrite(CRn);
    GPR tmp = GPR::allocate();

    collectFlags(tc, reg_fpscr, false);

    tc->emit({
        lsr(tmp, reg_fpscr, 28),
        bfi(reg_cr, tmp, 24, 4)
    });
}

/*
    After a write to FPSCR: FEX and VX are not written, they are computed from the other bits. VX is the OR of all
    VX* bits, FEX is the OR of the exception bits which are enabled. Bit 20 is reserved and reads as zero.
*/
static void summarizeFPSCR(PPCTranslatorContext *tc, uint8_t reg_fpscr)
{
    GPR tmp = GPR::allocate();
    GPR mask = GPR::allocate();

    summarizeFPSCR(tc, reg_fpscr, tmp, mask);
}

static void summarizeFPSCR(PPCTranslatorContext *tc, uint8_t reg_fpscr, uint8_t tmp, uint8_t mask)
{
    tc->emitLoadImmediate(mask, 0x60000800);
    tc->emit(bic_reg(reg_fpscr, reg_fpscr, mask, LSL, 0));
    tc->emitLoadImmediate(mask, 0x01f80700);        // VXSNAN..VXVC, VXSOFT, VXSQRT, VXCVI
    tc->emit({
        tst_reg(reg_fpscr, mask, LSL, 0),
        cset(tmp, A64_CC_NE),
        orr_reg(reg_fpscr, reg_fpscr, tmp, LSL, 29),
        and_reg(tmp, reg_fpscr, reg_fpscr, LSR, 22),    // VX, OX, UX, ZX, XX line up with VE, OE, UE, ZE, XE
        and_immed(tmp, tmp, 5, 29),
        cmp_immed(tmp, 0),
        cset(tmp, A64_CC_NE),
        orr_reg(reg_fpscr, reg_fpscr, tmp, LSL, 30)
    });
}

/* Rounding mode from FPSCR (RN: 0 nearest, 1 zero, 2 +inf, 3 -inf) to FPCR (0 nearest, 1 +inf, 2 -inf, 3 zero) */
static void updateFPCR(PPCTranslatorContext *tc, uint8_t reg_fpscr)
{
    GPR tmp = GPR::allocate();
    GPR rn = GPR::allocate();
    GPR fpcr = GPR::allocate();

    tc->emit({
        ubfiz(rn, reg_fpscr, 1, 2),                 // RN * 2, two bits per entry in the table below
        mov_immed_u16(tmp, 0x9c, 0),                // 0 -> 0, 1 -> 3, 2 -> 1, 3 -> 2
        lsrv(tmp, tmp, rn),
        get_fpcr(fpcr),
        bfi(fpcr, tmp, 22, 2),
        set_fpcr(fpcr)
    });
}

/*
    Moves the result to frD. Without PPC_NAN_PROPAGATION the operation wrote frD already. With it the operation
    wrote a temporary, since frD may be an operand fixNaN still needs. Group 59 rounds to single precision.
*/
static void writeResult(PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t result, uint8_t reg_ra, uint8_t reg_rb, uint8_t reg_rc, bool single)
{
#if PPC_NAN_PROPAGATION
    fixNaN(tc, result, reg_ra, reg_rb, reg_rc);
#else
    (void)reg_ra;
    (void)reg_rb;
    (void)reg_rc;
#endif

    if (single) {
        tc->emit({
            fcvtsd(reg_rd, result),
            fcvtds(reg_rd, reg_rd)
        });
    }
    else if (result != reg_rd) {
        tc->emit(fcpyd(reg_rd, result));
    }
}

/* frD = frA op frB, fmul takes frC in place of frB */
static int arithmetic(PPCTranslatorContext *tc, Opcode opcode, uint32_t (*op)(uint8_t, uint8_t, uint8_t), bool mul, bool single)
{
    /* Sanity check */
    if (opcode.illegal(mul ? 0x0000f800 : 0x000007c0)) return -1;

    uint8_t rd = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    uint8_t rb = mul ? opcode.u8(21, 25) : opcode.u8(16, 20);
    uint8_t rc = opcode.u8(31, 31);

    FPR reg_ra = tc->mapFPRForRead(ra);
    FPR reg_rb = tc->mapFPRForRead(rb);
    FPR reg_rd = tc->mapFPRForWrite(rd);

#if PPC_NAN_PROPAGATION
    FPR result = FPR::allocate();
#else
    uint8_t result = reg_rd;
#endif

    tc->emit(op(result, reg_ra, reg_rb));
    writeResult(tc, reg_rd, result, reg_ra, reg_rb, 0xff, single);
    deferFPRF(tc, reg_rd, single);

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

/* frD = frA * frC + frB, or - frB. fnmadd and fnmsub negate the result, not the operands */
static int multiplyAdd(PPCTranslatorContext *tc, Opcode opcode, bool subtract, bool negate, bool single)
{
    uint8_t rd = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    uint8_t rb = opcode.u8(16, 20);
    uint8_t rc = opcode.u8(21, 25);
    uint8_t c = opcode.u8(31, 31);

    FPR reg_ra = tc->mapFPRForRead(ra);
    FPR reg_rb = tc->mapFPRForRead(rb);
    FPR reg_rc = tc->mapFPRForRead(rc);
    FPR reg_rd = tc->mapFPRForWrite(rd);

#if PPC_NAN_PROPAGATION
    FPR result = FPR::allocate();
#else
    uint8_t result = reg_rd;
#endif

    if (subtract)
        tc->emit(fnmsubd(result, reg_ra, reg_rc, reg_rb));     // ARM fnmsub is frA * frC - frB
    else
        tc->emit(fmaddd(result, reg_ra, reg_rc, reg_rb));

    writeResult(tc, reg_rd, result, reg_ra, reg_rb, reg_rc, single);

    /* The negation comes after rounding to single precision, and a NaN keeps its sign */
    if (negate) {
        FPR neg = FPR::allocate();

        tc->emit({
            fnegd(neg, reg_rd),
            fcmpd(reg_rd, reg_rd),
            fcseld(reg_rd, reg_rd, neg, A64_CC_VS)
        });
    }

    deferFPRF(tc, reg_rd, single);

    if (c)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

/* Instructions with frD and frB only, emit() writes frD */
static int unary(PPCTranslatorContext *tc, Opcode opcode, uint32_t illegal, void (*emit)(PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb))
{
    /* Sanity check */
    if (opcode.illegal(illegal)) return -1;

    uint8_t rd = opcode.u8(6, 10);
    uint8_t rb = opcode.u8(16, 20);
    uint8_t rc = opcode.u8(31, 31);

    FPR reg_rb = tc->mapFPRForRead(rb);
    FPR reg_rd = tc->mapFPRForWrite(rd);

    emit(tc, reg_rd, reg_rb);

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

/* fctiw and fctiwz: low word of frD gets the integer, NaN gives 0x80000000 */
static void convertToInt(PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb, bool round_to_zero)
{
    GPR tmp = GPR::allocate();
    GPR nan = GPR::allocate();

    if (round_to_zero) {
        tc->emit(fcvtzs_Dto32(tmp, reg_rb));
    }
    else {
        FPR tmp_f = FPR::allocate();

        tc->emit({
            frintxd(tmp_f, reg_rb),                 // Round with current mode
            fcvtzs_Dto32(tmp, tmp_f)
        });
    }

    tc->emit({
        sxtw64(tmp, tmp),                           // Upper half is undefined, give the sign as qemu does
        fcmpd(reg_rb, reg_rb),
        mov_immed_u16(nan, 0x8000, 1),
        csel64(tmp, nan, tmp, A64_CC_VS),
        fmov_from_reg(reg_rd, tmp)
    });
}

/* mtfsb0 and mtfsb1 */
static int setFPSCRBit(PPCTranslatorContext *tc, Opcode opcode, bool set)
{
    /* Sanity check */
    if (opcode.illegal(0x001ff800)) return -1;

    uint8_t bt = opcode.u8(6, 10);
    uint8_t rc = opcode.u8(31, 31);

    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);

    collectFlags(tc, reg_fpscr);        /* before the write: a flag cleared here stays cleared */
    if (set)
        tc->emit(orr_immed(reg_fpscr, reg_fpscr, 1, (bt + 1) & 31));
    else
        tc->emit(bic_immed(reg_fpscr, reg_fpscr, 1, (bt + 1) & 31));

    summarizeFPSCR(tc, reg_fpscr);

    /* RN is in bits 30 and 31 */
    if (bt >= 30)
        updateFPCR(tc, reg_fpscr);

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

int fsubx(PPCTranslatorContext *tc, Opcode opcode)
{
    return arithmetic(tc, opcode, fsubd, false, false);
}

int faddx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, faddd, false, false);
}

int fmulx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, fmuld, true, false);
}

int fdivx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, fdivd, false, false);
}

int faddsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, faddd, false, true);
}

int fsubsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, fsubd, false, true);
}

int fmulsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, fmuld, true, true);
}

int fdivsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, fdivd, false, true);
}

int fmadd(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, false, false);
}

int fmsubx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, false, false);
}

int fnmaddx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, true, false);
}

int fnmsubx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, true, false);
}

int fmaddsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, false, true);
}

int fmsubsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, false, true);
}

int fnmaddsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, true, true);
}

int fnmsubsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, true, true);
}

int fsqrtx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f07c0, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        tc->emit(fsqrtd(reg_rd, reg_rb));
        deferFPRF(tc, reg_rd, false);
    });
}

int fsqrtsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f07c0, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        tc->emit({
            fsqrtd(reg_rd, reg_rb),
            fcvtsd(reg_rd, reg_rd),
            fcvtds(reg_rd, reg_rd)
        });
        deferFPRF(tc, reg_rd, true);
    });
}

/*
    PowerPC 750 returns estimates of fres and frsqrte with 12-bit precision. Software written for it makes less
    Newton-Raphson steps than the 8-bit estimates of AArch64 would need, therefore the results have to be at least
    that good.
*/

/* frD = 1 / frB in single precision, calculated exactly since the refined estimate would not be much faster */
int fresx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f07c0, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        FPR one = FPR::allocate();

        tc->emit({
            fmov_f64(one, 0x70),                        // 1.0
            fdivd(reg_rd, one, reg_rb),
            fcvtsd(reg_rd, reg_rd),
            fcvtds(reg_rd, reg_rd)
        });
        deferFPRF(tc, reg_rd, true);
    });
}

/* frD = 1 / sqrt(frB), estimate with one Newton-Raphson step, precision of about 15 bits */
int frsqrtex(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f07c0, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        FPR estimate = FPR::allocate();
        FPR step = FPR::allocate();

        tc->emit({
            frsqrted(estimate, reg_rb),
            fmuld(step, estimate, estimate),
            frsqrtsd(step, reg_rb, step),
            fmuld(reg_rd, estimate, step),

            /*
                Square of the estimate overflows for the smallest denormals and the step gives -inf. Use the
                estimate itself then. It is also right in the other cases found here, -0 (-inf) and NaN.
            */
            fcmpzd(reg_rd),
            fcseld(reg_rd, estimate, reg_rd, A64_CC_LT)
        });
        deferFPRF(tc, reg_rd, false);
    });
}

int fctiwx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f0000, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        convertToInt(tc, reg_rd, reg_rb, false);
    });
}

int fctiwzx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f0000, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        convertToInt(tc, reg_rd, reg_rb, true);
    });
}

int fmrx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001f0000) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    uint8_t rc = opcode & 1;

    FPR reg_rb = tc->mapFPRForRead(rb);
    FPR reg_rd = tc->mapFPRForWrite(rd);

    tc->emit(fcpyd(reg_rd, reg_rb));

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

int fnegx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f0000, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        tc->emit(fnegd(reg_rd, reg_rb));
    });
}

int fabsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f0000, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        tc->emit(fabsd(reg_rd, reg_rb));
    });
}

int fnabsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f0000, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        tc->emit({
            fabsd(reg_rd, reg_rb),
            fnegd(reg_rd, reg_rd)
        });
    });
}

int frspx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return unary(tc, opcode, 0x001f0000, [](PPCTranslatorContext *tc, uint8_t reg_rd, uint8_t reg_rb) {
        tc->emit({
            fcvtsd(reg_rd, reg_rb),
            fcvtds(reg_rd, reg_rd)
        });
        deferFPRF(tc, reg_rd, true);
    });
}

/* fcmpu and fcmpo, CR field gets LT, GT, EQ or FU (unordered); so does FPSCR[FPCC], which the 68k JIT of
   AmigaOS 4 reads with mffs after each compare (test: harness/t27fpcc) */
/* fcmpu and fcmpo (XO 32): the ordered one is invalid for any NaN, as the signalling compare of the ARM is */
int fcmpu(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x00600001) return -1;

    const bool ordered = ((opcode >> 1) & 0x3ff) == 32;

    uint8_t crn = (opcode >> 23) & 7;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    FPR reg_rb = tc->mapFPRForRead(rb);
    FPR reg_ra = tc->mapFPRForRead(ra);
    GPR reg_cr = tc->mapGPRForReadAndWrite(CRn);
    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);
    resolveFPRF(tc, reg_fpscr);
    GPR tmp = GPR::allocate();
    GPR val = GPR::allocate();

    tc->emit({
        fcmpd(reg_ra, reg_rb) | (ordered ? INSN_TO_LE(0x10) : 0),      // fcmpe
        mov_immed_u16(tmp, 1, 0),                   // FU
        mov_immed_u16(val, 8, 0),
        csel(tmp, val, tmp, A64_CC_MI),             // LT
        mov_immed_u16(val, 4, 0),
        csel(tmp, val, tmp, A64_CC_GT),             // GT
        mov_immed_u16(val, 2, 0),
        csel(tmp, val, tmp, A64_CC_EQ),             // EQ
        bfi(reg_cr, tmp, 4 * (7 - crn), 4),
        bfi(reg_fpscr, tmp, 12, 4)                  // FPCC
    });

    /* An unordered fcmpo is an invalid operation (VXVC): with the exception disabled FPRF becomes C|FU, the class
       of a quiet NaN, as the reference QEMU has it. The 68k JIT of AmigaOS 4 reads C and FU together after fcmpo. */
    if (ordered)
        tc->emit({
            ubfx(val, tmp, 0, 1),                   // FU
            orr_reg(reg_fpscr, reg_fpscr, val, LSL, 16)     // C
        });

    tc->advancePC(4);

    return 1;
}

/* frD = frA >= 0 ? frC : frB, a NaN in frA gives frB */
int fselx(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    uint8_t rc = (opcode >> 6) & 31;
    uint8_t c = opcode & 1;

    FPR reg_ra = tc->mapFPRForRead(ra);
    FPR reg_rb = tc->mapFPRForRead(rb);
    FPR reg_rc = tc->mapFPRForRead(rc);
    FPR reg_rd = tc->mapFPRForWrite(rd);
    GPR fpsr = GPR::allocate();

    tc->emit({
        mrs(fpsr, sys_FPSR),                       // fsel must not raise IOC for a signaling NaN
        fcmpzd(reg_ra),
        fcseld(reg_rd, reg_rc, reg_rb, A64_CC_GE),
        msr(fpsr, sys_FPSR)
    });

    if (c)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

/* frD = FPSCR, upper half zero */
int mffsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff800) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t rc = opcode & 1;

    FPR reg_rd = tc->mapFPRForWrite(rd);
    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);
    GPR tmp = GPR::allocate();

    collectFlags(tc, reg_fpscr);
    tc->emit({
        mov_reg(tmp, reg_fpscr),
        fmov_from_reg(reg_rd, tmp)
    });

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

int mtfsfx(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t fm = (opcode >> 17) & 0xff;
    uint8_t rb = (opcode >> 11) & 31;
    uint8_t rc = opcode & 1;
    uint32_t mask = 0;

    for (int i = 0; i < 8; i++) {
        if (fm & (1 << i))
            mask |= 15 << (4 * i);
    }

    FPR reg_rb = tc->mapFPRForRead(rb);
    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);
    GPR tmp = GPR::allocate();
    GPR reg_mask = GPR::allocate();

    collectFlags(tc, reg_fpscr);        /* before the write: a flag cleared here stays cleared */
    tc->emit(mov_simd_to_reg(tmp, reg_rb, TS_S, 0));
    tc->emitLoadImmediate(reg_mask, mask);
    tc->emit({
        and_reg(tmp, tmp, reg_mask, LSL, 0),
        bic_reg(reg_fpscr, reg_fpscr, reg_mask, LSL, 0),
        orr_reg(reg_fpscr, reg_fpscr, tmp, LSL, 0)
    });

    summarizeFPSCR(tc, reg_fpscr);

    /* RN is in the last field */
    if (fm & 1)
        updateFPCR(tc, reg_fpscr);

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

int mtfsfix(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x007f0800) return -1;

    uint8_t bf = (opcode >> 23) & 7;
    uint8_t imm = (opcode >> 12) & 15;
    uint8_t rc = opcode & 1;

    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);
    GPR tmp = GPR::allocate();

    collectFlags(tc, reg_fpscr);
    tc->emit({
        mov_immed_u16(tmp, imm, 0),
        bfi(reg_fpscr, tmp, 4 * (7 - bf), 4)
    });

    summarizeFPSCR(tc, reg_fpscr);

    /* RN is in the last field */
    if (bf == 7)
        updateFPCR(tc, reg_fpscr);

    if (rc)
        setCR1(tc);

    tc->advancePC(4);

    return 1;
}

/* CR field = FPSCR field, then the exception bits of that field are cleared. FEX and VX are recomputed */
int mcrfs(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x0063f801) return -1;

    uint8_t crfd = (opcode >> 23) & 7;
    uint8_t crfs = (opcode >> 18) & 7;
    uint32_t clear = 0x9ff80700 & (15u << (4 * (7 - crfs)));    // FX, OX, UX, ZX, XX and the VX* bits

    GPR reg_fpscr = tc->mapGPRForReadAndWrite(FPSCRn);
    GPR reg_cr = tc->mapGPRForReadAndWrite(CRn);
    GPR tmp = GPR::allocate();

    collectFlags(tc, reg_fpscr);
    tc->emit({
        lsr(tmp, reg_fpscr, 4 * (7 - crfs)),
        bfi(reg_cr, tmp, 4 * (7 - crfd), 4)
    });

    if (clear) {
        tc->emitLoadImmediate(tmp, clear);
        tc->emit(bic_reg(reg_fpscr, reg_fpscr, tmp, LSL, 0));
        summarizeFPSCR(tc, reg_fpscr);
    }

    tc->advancePC(4);

    return 1;
}

int mtfsb0x(PPCTranslatorContext *tc, uint32_t opcode)
{
    return setFPSCRBit(tc, opcode, false);
}

int mtfsb1x(PPCTranslatorContext *tc, uint32_t opcode)
{
    return setFPSCRBit(tc, opcode, true);
}

} // Emu68::PPC::Emit
