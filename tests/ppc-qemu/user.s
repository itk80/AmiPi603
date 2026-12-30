/* SPDX-License-Identifier: MPL-2.0 */
/* Linux program around body.s of programs.py, the reference for qemu-ppc */
.globl _start
.text
_start: bl main
report: # r3 index r4 value
    mflr 31
    stw 4,-64(1)
    lis 5,line@ha
    addi 5,5,line@l
    li 6,8
    li 7,8
    bl hex
    mr 4,3
    li 7,0
    li 6,4
    bl hexlow
    li 0,4
    li 3,1
    mr 4,5
    li 5,14
    sc
    mtlr 31
    blr
hex: # value r4 to r5+5, 8 digits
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
hexlow: # 4 digits of r4 to r5
    addi 8,5,-1
    rotlwi 4,4,16
    b 1b
done: li 0,1
    li 3,0
    sc
.data
line: .ascii "0000 00000000\n"
.section .wx,"awx",@nobits
.balign 64
buf: .space 8192
.text
main: 
.include "body.s"
