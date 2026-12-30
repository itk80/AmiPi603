/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    AmiPi603: 603e supervisor state, included at the end of struct PPCState. The offsets above are used by the WarpOS
    ROM. See emu68/ppc/system_mode.hpp for the functions which work on it.
*/
    uint32_t SR[16];
    uint32_t SDR1;
    uint32_t IBAT[8];   /* IBAT0U, IBAT0L, IBAT1U, ... as SPR 528..535 */
    uint32_t DBAT[8];   /* SPR 536..543 */
    uint32_t HID0;
    uint32_t HID1;
    uint32_t DMISS;
    uint32_t DCMP;
    uint32_t HASH1;
    uint32_t HASH2;
    uint32_t IMISS;
    uint32_t ICMP;
    uint32_t RPA;
    uint32_t IABR;
    uint32_t EAR;
    uint32_t TBW[2];    /* mtspr TBL/TBU: time base of the guest minus the scaled timer of the ARM, upper and lower half */
    uint32_t TGPR[4];   /* r0..r3 not in use at the moment: the shadows, or the normal ones while MSR[TGPR] is set */
    uint32_t MSR_APPLIED; /* MSR for which the address space, block cache key and r0..r3 are currently set up */
    uint32_t FAULT_VEC; /* Pending memory exception: vector and SRR1 cause bits */
    uint32_t ALIGN_DSISR;   /* DSISR of an alignment exception of the lwarx or stwcx. in flight */
    uint32_t FAULT_SRR1;
    uint32_t MMU_ARG;   /* Operand of the pending MMU operation */
    uint32_t MMU_ROOT;  /* Tree loaded in TTBR0: index to MMU_TTBR */
    uint64_t MMU_TTBR[4]; /* TTBR0 values: real mode, data in supervisor mode, data in user mode, fetch window */
#if PPC_M68K_HCALL
    uint32_t M68K_HCALL; /* 1: call, 2: probe; consumed at a translated-unit boundary */
#endif
    // Lazy FPRF: the final, widened result and its minimum normal binary64 exponent.
    // Zero means no pending result; 1 means double, 897 means single.
    uint64_t fprf_result;
    uint32_t fprf_pending;
#if PPC_VIRTUAL_DEC
    Decrementer dec;
#endif
