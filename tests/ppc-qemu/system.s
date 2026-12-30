# SPDX-License-Identifier: MPL-2.0
#
# Privileged tests: exceptions, address translation, mode switches, decrementer, and what they do to translated code
# which was linked before. rom.s includes this file, system.expected has the results.
#
# Memory (real addresses): V variables, PT1 and PT2 page tables, pages from PG on.
# V: +0 sum of the exceptions, +4 what the handler does next, +8 decrementer interrupts, +12 TLB misses,
#    +16 and +20 r5 and r6 of the handler, +24 next value of the decrementer
.set V,0x04018000
.set PT1,0x04020000
.set PT2,0x04021000
.set PG,0x04100000
.macro LI r,v
    lis \r,((\v)>>16)&0xffff
    ori \r,\r,(\v)&0xffff
.endm
.macro FOLD r
    rotlwi 20,20,7
    xor 20,20,\r
    addi 20,20,0x55
.endm
.macro OUT n
    li 3,\n
    mr 4,20
    bl reportm
.endm
    LI 28,V
    li 3,0
    li 4,2048
    mtctr 4
    LI 5,PT1-4
1:  stwu 3,4(5)
    bdnz 1b
    li 4,64
    mtctr 4
    addi 5,28,-4
1:  stwu 3,4(5)
    bdnz 1b
    LI 3,PT1
    mtspr 272,3
# BATs: ROM 1 MB, buffers 04000000 128K (user too), UART
    LI 3,0xfff0001f
    LI 4,0xfff00002
    mtspr 528,3
    mtspr 529,4
    mtspr 536,3
    mtspr 537,4
    LI 3,0x04000007
    LI 4,0x04000002
    mtspr 538,3
    mtspr 539,4
    li 3,0
    mtspr 530,3
    mtspr 532,3
    mtspr 534,3
    mtspr 540,3
    mtspr 542,3
    isync
    li 3,0
    li 4,0
    li 5,16
    mtctr 5
1:  addi 5,4,0x100
    mtsrin 5,3
    addi 4,4,1
    addis 3,3,0x1000
    bdnz 1b
    isync
    LI 3,0x7fffffff                 # one last decrementer interrupt, then none is pending: exits are chained again
    stw 3,24(28)
    li 3,0
    stw 3,8(28)
    mtspr 22,3
    li 5,0x2040
    ori 5,5,0x8000
    mtmsr 5
1:  lwz 3,8(28)
    cmpwi 3,1
    blt 1b
    li 5,0x2040
    mtmsr 5
    isync
# ---- 1000 sc
    li 20,0
    li 5,100
    mtctr 5
1:  sc
    addi 5,5,3
    bdnz 1b
    lwz 6,0(28)
    FOLD 6
    FOLD 5
    OUT 0x1000
# ---- 1001 decrementer against a loop of chained units
    li 3,3000
    stw 3,24(28)
    li 3,0
    stw 3,8(28)
    li 20,0
    LI 9,3000000
    li 7,1
    li 8,0
    mtspr 22,3
    li 5,0x2040
    ori 5,5,0x8000
    mtmsr 5
    isync
1:  addi 8,8,1
    andi. 6,8,3
    beq 2f
    cmpwi 6,2
    beq 3f
    add 7,7,8
    b 4f
2:  xor 7,7,8
    b 4f
3:  rotlwi 7,7,3
4:  cmpw 8,9
    blt 1b
    li 5,0x2040
    mtmsr 5
    isync
    FOLD 7
    FOLD 8
    lwz 3,8(28)
    cmpwi 3,0
    mfcr 3
    rlwinm 3,3,2,31,31
    FOLD 3
    OUT 0x1001
# ---- 1002 decrementer against an endless loop: the handler has to get in
    li 20,0
    li 3,0
    stw 3,8(28)
    li 3,3000
    mtspr 22,3
    li 5,0x2040
    ori 5,5,0x8000
    mtmsr 5
1:  lwz 3,8(28)
    cmpwi 3,50
    blt 1b
    li 5,0x2040
    mtmsr 5
    isync
    FOLD 5
    OUT 0x1002
    LI 3,0x7fffffff                 # one last decrementer interrupt, then none is pending: exits are chained again
    stw 3,24(28)
    li 3,0
    stw 3,8(28)
    mtspr 22,3
    li 5,0x2040
    ori 5,5,0x8000
    mtmsr 5
1:  lwz 3,8(28)
    cmpwi 3,1
    blt 1b
    li 5,0x2040
    mtmsr 5
    isync
# ---- 1003 data pages: 48 pages, written through one mapping, read through another after tlbie
    li 20,0
    LI 26,0x10000000
    li 25,0
9:  li 24,0                         # map page i to frame (i*5+pass) mod 48
1:  mulli 4,24,5
    add 4,4,25
    li 5,48
    divwu 6,4,5
    mullw 6,6,5
    subf 4,6,4
    slwi 4,4,12
    addis 4,4,PG>>16
    mr 3,24
    li 5,0x102
    LI 6,PT1
    bl map
    slwi 3,24,12
    add 3,3,26
    tlbie 3
    addi 24,24,1
    cmpwi 24,48
    blt 1b
    sync
    li 5,0x2070
    mtmsr 5
    isync
    li 24,0
2:  slwi 3,24,12
    add 3,3,26
    lwz 4,0x20(3)
    cmpwi 25,0
    bne 3f
    li 4,0
3:  mulli 4,4,3
    add 4,4,24
    addi 4,4,1
    stw 4,0x20(3)
    lhz 6,0x22(3)
    FOLD 6
    addi 24,24,1
    cmpwi 24,48
    blt 2b
    li 5,0x2040
    mtmsr 5
    isync
    addi 25,25,1
    cmpwi 25,12
    blt 9b
    OUT 0x1003
# ---- 1004 code page remapped under a direct (chained) call
    li 20,0
    LI 3,PG+0x40000
    li 4,111
    bl putfn
    LI 3,PG+0x41000
    li 4,222
    bl putfn
# caller at PG+0x42000: mflr 30; bl +0x1000-4...; mtlr; blr
    LI 3,PG+0x42000
    LI 5,0x7fc802a6
    stw 5,0(3)
    LI 5,0x48000001+0xffc
    stw 5,4(3)
    LI 5,0x7fc803a6
    stw 5,8(3)
    LI 5,0x4e800020
    stw 5,12(3)
    dcbst 0,3
    sync
    icbi 0,3
    sync
    isync
    li 3,0x42
    LI 4,PG+0x42000
    li 5,0x182
    LI 6,PT1
    bl map
    li 25,0
8:  andi. 7,25,1
    slwi 7,7,12
    LI 4,PG+0x40000
    add 4,4,7
    li 3,0x43
    li 5,0x182
    LI 6,PT1
    bl map
    LI 3,0x10043000
    tlbie 3
    sync
    li 5,0x2070
    mtmsr 5
    isync
    li 24,0
7:  LI 3,0x10042000
    mtctr 3
    bctrl
    FOLD 3
    addi 24,24,1
    cmpwi 24,5
    blt 7b
    li 5,0x2040
    mtmsr 5
    isync
    addi 25,25,1
    cmpwi 25,40
    blt 8b
    OUT 0x1004
# ---- 1005 two address spaces by VSID and table, no tlbie, same addresses, code and data
    li 20,0
    li 25,0
8:  andi. 7,25,1
    slwi 4,7,12
    LI 6,PT1
    add 6,6,4
    mtspr 272,6
    addi 7,7,0x200
    lis 3,0x2000
    mtsrin 7,3
    isync
    slwi 4,25,31
    srwi 4,4,19                     # 0 or 0x1000
    cmpwi 25,2
    bge 6f
    addis 4,4,(PG+0x40000)>>16      # callee: other code in each space
    li 3,0x53
    li 5,0x182
    bl map
    LI 4,PG+0x42000
    li 3,0x52
    li 5,0x182
    bl map
    slwi 4,25,12
    addis 4,4,(PG+0x50000)>>16
    li 3,0x54
    li 5,0x182
    bl map
    b 6f
6:  li 5,0x2070
    mtmsr 5
    isync
    LI 3,0x20052000
    mtctr 3
    bctrl
    FOLD 3
    LI 4,0x20054000
    lwz 5,0(4)
    cmpwi 25,2
    bge 5f
    li 5,0
5:  add 5,5,3
    stw 5,0(4)
    FOLD 5
    li 5,0x2040
    mtmsr 5
    isync
    addi 25,25,1
    cmpwi 25,300
    blt 8b
    LI 6,PT1
    mtspr 272,6
    OUT 0x1005
# ---- 1006 the same address with and without translation is other code
    li 20,0
    LI 3,PG+0x60000
    li 4,333
    bl putfn
    LI 3,PG+0x61000
    li 4,444
    bl putfn
    li 3,0x160                      # EA PG+0x60000 -> index (0x4160 & 0x3ff) = 0x160
    LI 4,PG+0x61000
    li 5,0x182
    LI 6,PT1
    bl map
    li 25,0
8:  LI 3,PG+0x60000
    mtctr 3
    bctrl
    FOLD 3
    li 5,0x2070
    mtmsr 5
    isync
    LI 3,PG+0x60000
    mtctr 3
    bctrl
    FOLD 3
    li 5,0x2040
    mtmsr 5
    isync
    addi 25,25,1
    cmpwi 25,50
    blt 8b
    OUT 0x1006
# ---- 1007 faults: unmapped load/store with update, read-only page, map and retry
    li 20,0
    li 3,0
    stw 3,0(28)
    li 3,0x70
    LI 4,PG+0x70000
    li 5,0x103                      # read only
    LI 6,PT1
    bl map
    li 5,0x2070
    mtmsr 5
    isync
    LI 26,0x10071000                # unmapped
    LI 27,0x10070000                # read only
    li 25,20
    mtctr 25
    li 9,7
1:  addi 9,9,1
    lwzu 9,8(26)
    FOLD 9
    FOLD 26
    stwu 9,4(27)
    FOLD 27
    lbz 10,0(27)
    FOLD 10
    stfd 1,16(26)
    lfdu 1,24(26)
    FOLD 26
    lhax 11,26,25
    FOLD 11
    bdnz 1b
    li 3,1
    stw 3,4(28)
    LI 26,0x10080000
    stw 9,64(26)                    # mapped by the handler, then again
    lwz 10,64(26)
    FOLD 10
    li 3,1
    stw 3,4(28)
    LI 26,0x10080ff0                # crosses into an unmapped page
    LI 24,0x01234567
    li 25,1
    li 27,3
    mr 29,20
    mr 3,26
    stmw 24,0(3)
    LI 24,0
    lwz 25,0x10(3)
    mr 20,29
    LI 28,V
    lwz 6,0(28)
    FOLD 25
    FOLD 6
    li 5,0x2040
    mtmsr 5
    isync
    OUT 0x1007
# ---- 1008 problem state: privileged instructions, protected page, sc
    li 20,0
    li 3,0
    stw 3,0(28)
    stw 3,4(28)
    li 3,0x90
    LI 4,PG+0x90000
    li 5,0x180                      # supervisor only with key
    LI 6,PT1
    bl map
    LI 3,0x20000300                 # Kp
    lis 4,0x1000
    mtsrin 3,4
    isync
    li 25,10
8:  lis 3,usercode@ha
    addi 3,3,usercode@l
    mtspr 26,3
    LI 3,0xe070
    mtspr 27,3
    rfi
usercode:
    mfmsr 5
    li 5,1
    mtspr 26,5
    LI 6,0x10090000
    li 7,5
    lwz 7,0(6)
    FOLD 7
    stw 7,0(6)
    li 0,1
    sc
    li 0,99
    sc
    li 5,0x2040
    mtmsr 5
    isync
    addic. 25,25,-1
    bne 8b
    lwz 6,0(28)
    FOLD 6
    LI 3,0x101
    lis 4,0x1000
    mtsrin 3,4
    isync
    OUT 0x1008
# ---- 1009 program and floating point unavailable
    li 20,0
    li 3,0
    stw 3,0(28)
    li 25,30
8:  twi 31,3,5
    twllei 25,15
    tw 4,25,25
    .long 0
    .long 0x7c0000a6+0x00100000
    li 5,0x0040
    mtmsr 5
    isync
    lis 4,ftab@ha
    addi 4,4,ftab@l
    lfd 1,8(4)
    fadd 2,1,1
    mfmsr 5
    FOLD 5
    li 5,0x0040
    mtmsr 5
    isync
    fmr 3,2
    LI 6,0x04000100
    stfd 3,0(6)
    lwz 7,0(6)
    FOLD 7
    addic. 25,25,-1
    bne 8b
    lwz 6,0(28)
    FOLD 6
    OUT 0x1009
# ---- 100a code changed in a mapped page
    li 20,0
    LI 3,PG+0xa0000
    li 4,5
    bl putfn
    li 3,0xa0
    LI 4,PG+0xa0000
    li 5,0x182
    LI 6,PT1
    bl map
    li 5,0x2070
    mtmsr 5
    isync
    LI 27,0x100a0000
    li 25,100
8:  mtctr 27
    bctrl
    FOLD 3
    lis 4,0x3860
    add 4,4,25
    stw 4,0(27)
    dcbst 0,27
    sync
    icbi 0,27
    sync
    isync
    addic. 25,25,-1
    bne 8b
    li 5,0x2040
    mtmsr 5
    isync
    OUT 0x100a
# ---- 100b lwarx and unaligned: alignment exceptions
    li 20,0
    li 3,0
    stw 3,0(28)
    LI 27,0x04000100
    li 25,10
8:  addi 26,27,2
    li 5,1
    lwarx 5,0,26
    FOLD 5
    lmw 29,0(26)
    FOLD 30
    stwcx. 5,0,26
    LI 28,V
    addic. 25,25,-1
    bne 8b
    LI 28,V
    lwz 6,0(28)
    FOLD 6
    OUT 0x100b
# ---- 100d code page remapped by tlbie with translation left on (tables mapped too): same mode, links must go
    li 20,0
    li 3,0xc0                       # EA 0x100c0000 -> page table PT1 itself
    LI 4,PT1
    li 5,0x182
    LI 6,PT1
    bl map
    li 3,0x42
    LI 4,PG+0x42000
    li 5,0x182
    bl map
    li 3,0x43
    LI 4,PG+0x40000
    li 5,0x182
    bl map
    LI 3,0x10043000
    tlbie 3
    LI 3,0x10042000
    tlbie 3
    LI 3,0x100c0000
    tlbie 3
    sync
    li 5,0x2070
    mtmsr 5
    isync
    LI 27,0x10042000
    LI 26,0x100c0000+0x43*4
    LI 23,PG+0x40182
    li 25,60
8:  li 24,6
7:  mtctr 27
    bctrl
    FOLD 3
    addic. 24,24,-1
    bne 7b
    xori 23,23,0x1000               # the other callee
    stw 23,0(26)
    LI 3,0x10043000
    tlbie 3
    sync
    isync
    addic. 25,25,-1
    bne 8b
    li 5,0x2040
    mtmsr 5
    isync
    OUT 0x100d
# ---- 100c single step and special registers
    li 20,0
    LI 3,0x12345678
    .irp s,272,273,274,275,25,1008
    mfspr 4,\s
    .if \s!=272
    mtspr \s,3
    mfspr 5,\s
    .if \s!=1008
    FOLD 5
    .endif
    .if \s==1008
    mtspr \s,4
    .endif
    .endif
    .endr
    mfpvr 5
    FOLD 5
    mftb 5
    mftb 6
    cmplw 5,6
    mfcr 7
    rlwinm 7,7,2,31,31
    FOLD 7
    li 4,0
    li 3,77
    mtspr 284,4
    mtspr 285,3
    mtspr 284,4
    mftbu 5
    FOLD 5
    OUT 0x100c
    b done

.balign 8
ftab: .double 1.5, 2.25

reportm: # report with translation off, everything else kept
    mflr 21
    mfmsr 22
    li 5,0x2040
    mtmsr 5
    isync
    bl report
    mtmsr 22
    isync
    mtlr 21
    blr
# common exception: fold vector, SRR0, SRR1, DAR, DSISR. r3 = vector, old r3 SPRG1, r4 SPRG2, cr in SPRG3
exc:
    LI 4,V
    stw 5,16(4)
    stw 6,20(4)
    lwz 5,0(4)
    rotlwi 5,5,3
    xor 5,5,3
    mfspr 6,26
    rotlwi 5,5,3
    xor 5,5,6
    mfspr 6,27
    rotlwi 5,5,3
    xor 5,5,6
    cmpwi 3,0x300
    beq 1f
    cmpwi 3,0x600
    bne 2f
1:  mfspr 6,19
    rotlwi 5,5,3
    xor 5,5,6
    mfspr 6,18
    rotlwi 5,5,3
    xor 5,5,6
2:  addi 5,5,0x77
    stw 5,0(4)
    lwz 5,4(4)
    cmpwi 5,1                   # 1: map the page of DAR and retry
    beq 5f
    cmpwi 3,0xc00
    beq 4f
    cmpwi 3,0x400
    beq 6f
    cmpwi 3,0x800
    beq 7f
    mfspr 5,26
    addi 5,5,4
    mtspr 26,5
    b 4f
6:  mflr 5
    mtspr 26,5
    b 4f
7:  mfspr 5,27
    ori 5,5,0x2000
    mtspr 27,5
    b 4f
5:  mfspr 5,19
    rlwinm 5,5,22,20,29
    mfspr 6,272
    add 6,6,5
    rlwinm 5,5,10,10,19
    oris 5,5,PG>>16
    ori 5,5,0x182
    stw 5,0(6)
    mfspr 5,19
    tlbie 5
    li 5,0
    stw 5,4(4)
4:  cmpwi 3,0xc00               # sc with r0=99: back to supervisor
    bne 3f
    cmpwi 0,99
    bne 3f
    mfspr 5,27
    rlwinm 5,5,0,18,16
    mtspr 27,5
3:  lwz 5,16(4)
    lwz 6,20(4)
    mfspr 3,275
    mtcr 3
    mfspr 3,273
    mfspr 4,274
    rfi
decexc:
    LI 4,V
    stw 5,16(4)
    lwz 5,8(4)
    addi 5,5,1
    stw 5,8(4)
    lwz 5,24(4)
    mtspr 22,5
    lwz 5,16(4)
    mfspr 3,275
    mtcr 3
    mfspr 3,273
    mfspr 4,274
    rfi
.macro MISS spr,ld,vec
    mfspr 2,\spr
    rlwinm 1,2,22,20,29
    mfspr 3,272
    lwzx 1,3,1
    cmpwi 1,0
    beq 1f
    mtspr 982,1
    \ld 2
    lis 3,V@ha
    lwz 1,V@l+12(3)
    addi 1,1,1
    stw 1,V@l+12(3)
    mfspr 3,27
    mtcrf 0x80,3
    rfi
1:
.endm
imiss: MISS 980,tlbli,0x400
    mfspr 3,27
    rlwinm 2,3,0,16,31
    oris 2,2,0x4000
    mtspr 27,2
    mfmsr 0
    xoris 0,0,2
    mtcrf 0x80,3
    mtmsr 0
    isync
    LI 0,0
    b vec400
dmiss: MISS 976,tlbld,0x300
    b dfault
smiss:
    mfspr 2,976
    rlwinm 1,2,22,20,29
    mfspr 3,272
    lwzx 1,3,1
    cmpwi 1,0
    beq dfault
    andi. 0,1,3
    cmpwi 0,3
    beq pfault
    ori 1,1,0x180
    mtspr 982,1
    tlbld 2
    rlwinm 2,2,22,20,29
    stwx 1,3,2
    mfspr 3,27
    mtcrf 0x80,3
    rfi
pfault: lis 1,0x0800
    b 1f
dfault: lis 1,0x4000
1:  mfspr 3,27
    rlwinm 2,3,9,6,6
    or 2,2,1
    mtspr 18,2
    mfspr 2,976
    mtspr 19,2
    rlwinm 2,3,0,16,31
    mtspr 27,2
    mfmsr 0
    xoris 0,0,2
    mtcrf 0x80,3
    mtmsr 0
    isync
    b vec300
# fill page r3 (real) with a function: li 3,r4 ; blr
putfn: oris 5,4,0x3860
    stw 5,0(3)
    LI 5,0x4e800020
    stw 5,4(3)
    dcbst 0,3
    sync
    icbi 0,3
    sync
    isync
    blr
# map: r3 = index, r4 = real page, r5 = flags, r6 = table
map: or 4,4,5
    slwi 3,3,2
    stwx 4,6,3
    blr
