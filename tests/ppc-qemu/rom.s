/* SPDX-License-Identifier: MPL-2.0 */
/*
    ROM for the PowerPC engine without the Blizzard board: starts at 0xfff00100 and reports on the serial port of the
    Raspberry Pi 3. Contains body.s of programs.py, or with SYSTEM defined the tests in system.s.
    The last line is "7fff 00000000".
*/
.text
.globl _start
_start: .org 0x100
    b go
.ifdef SYSTEM
/* The handlers are in system.s. SPRG1-3 keep r3, r4 and CR */
.macro VECTOR at,to
.org \at
    mtspr 273,3
    mtspr 274,4
    mfcr 3
    mtspr 275,3
    li 3,\at
    b \to
.endm
.irp v,0x200,0x300,0x400,0x500,0x600,0x700,0x800
    VECTOR \v,exc
.endr
    VECTOR 0x900,decexc
.irp v,0xa00,0xb00,0xc00,0xd00,0xe00
    VECTOR \v,exc
.endr
.org 0x1000
    b imiss
.org 0x1100
    b dmiss
.org 0x1200
    b smiss
.irp v,0x1300,0x1400
    VECTOR \v,exc
.endr
vec300 = _start+0x300
vec400 = _start+0x400
.else
/* No exception is expected: report the vector and SRR0, and stop */
.irp v,0x200,0x300,0x400,0x500,0x600,0x700,0x800,0x900,0xa00,0xb00,0xc00,0xd00,0xe00,0x1000,0x1100,0x1200,0x1300,0x1400
.org \v
    li 3,\v
    mfsrr0 4
    b crash
.endr
.endif
.org 0x2000
.set buf,0x04000000
.set line,0x04010000
crash: lis 1,0x0402
    bl report
    b stop
go: li 3,0x2040
    mtmsr 3
    isync
    lis 1,0x0402
    bl main
report:
    mflr 31
    lis 5,line@ha
    addi 5,5,line@l
    li 6,8
    bl hex
    mr 4,3
    li 6,4
    bl hexlow
    li 6,32
    stb 6,4(5)
    li 6,10
    stb 6,13(5)
    li 6,0
    lis 7,0xf220
    ori 7,7,0x1000
3:  li 8,0x18
    lwbrx 8,7,8
    andi. 8,8,0x20
    bne 3b
    lbzx 8,5,6
    stwbrx 8,0,7
    addi 6,6,1
    cmpwi 6,14
    bne 3b
    mtlr 31
    blr
hex:
    addi 8,5,4
1:  rotlwi 4,4,4
    andi. 9,4,15
    cmpwi 9,10
    blt 2f
    addi 9,9,39
2:  addi 9,9,48
    stbu 9,1(8)
    addic. 6,6,-1
    bne 1b
    blr
hexlow:
    addi 8,5,-1
    rotlwi 4,4,16
    b 1b
done:
stop: li 3,0x7fff
    li 4,0
    bl report
9:  b 9b
main:
.ifdef SYSTEM
.include "system.s"
.else
.include "body.s"
.endif
