#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""programs.py SEED: write body.s and names.txt, the instruction tests, into the current directory.

The same body goes into rom.s, which runs on the PowerPC engine of the firmware, and into user.s, which qemu-ppc runs as
the reference. Each test folds its results into r20 and reports one number. Left out is what the architecture leaves
undefined, and what the engine does not claim: the exception bits of FPSCR and the bits of a NaN.
"""
import random,sys
seed=int(sys.argv[1]); R=random.Random(seed); out=[]
E=out.append
EDGE=[0,1,2,0xffffffff,0x80000000,0x7fffffff,0x8000,0x7fff,0xffff,0xffff8000,0x100,31,32,33,63]
def val(): return R.choice(EDGE) if R.random()<.45 else R.getrandbits(32)
tests=[]
def rec(name): tests.append(name); return len(tests)-1
def fin(i): E(f"    li 3,{i}\n    mr 4,20\n    bl report")
def ha(l): return f"    lis {l[0]},{l[1]}@ha\n    addi {l[0]},{l[0]},{l[1]}@l"
# ---- 1. each integer instruction alone over a table
three=['add','addc','adde','subf','subfc','subfe','mullw','divw','divwu']
ops=[]
for o in three:
    for s in ('','.','o','o.'): ops.append((o+s,'d,a,b'))
for o in ('addme','addze','subfme','subfze','neg'):
    for s in ('','.','o','o.'): ops.append((o+s,'d,a'))
for o in ('mulhw','mulhwu','and','or','xor','nand','nor','eqv','andc','orc','slw','srw','sraw'):
    for s in ('','.'): ops.append((o+s,'d,a,b'))
for o in ('cntlzw','extsb','extsh'):
    for s in ('','.'): ops.append((o+s,'d,a'))
for o in ('addi','addic','addic.','mulli','subfic','addis'):
    for _ in range(3): ops.append((o,'d,a,%d'%R.choice([0,1,-1,32767,-32768,R.randrange(-32768,32768)])))
for o in ('andi.','andis.','ori','oris','xori','xoris'):
    for _ in range(3): ops.append((o,'d,a,%d'%R.choice([0,1,65535,32768,R.randrange(65536)])))
for s in ('','.'):
    for n in (0,1,15,31): ops.append(('srawi'+s,f'd,a,{n}'))
    for _ in range(10): ops.append(('rlwinm'+s,'d,a,%d,%d,%d'%tuple(R.randrange(32) for _ in range(3))))
    for _ in range(6): ops.append(('rlwnm'+s,'d,a,b,%d,%d'%tuple(R.randrange(32) for _ in range(2)))); ops.append(('rlwimi'+s,'d,a,%d,%d,%d'%tuple(R.randrange(32) for _ in range(3))))
for o in ('cmpw','cmplw'):
    for c in (0,3,7): ops.append((o,f'{c},a,b'))
for o,l in (('cmpwi',(-32768,0,1,32767)),('cmplwi',(0,1,32768,65535))):
    for i in l: ops.append((o,f'5,a,{i}'))
for o in ('crand','cror','crxor','crnand','crnor','creqv','crandc','crorc'): ops.append((o,'%d,%d,%d'%tuple(R.randrange(32) for _ in range(3))))
ops.append(('mcrf','2,5')); ops.append(('mcrxr','3')); ops.append(('mtcrf','0x5a,3'))
def inst(o,a,d,x,y):
    f=a.split(','); f=[{'d':str(d),'a':str(x),'b':str(y)}.get(q,q) for q in f]
    return o+' '+','.join(f)
N=48
def fold(r): return f"    rotlwi 20,20,7\n    xor 20,20,{r}\n    addi 20,20,{r}"
for o,a in ops:
    i=rec(o+' '+a)
    E(ha((30,'itab'))); E(f"    li 20,{i}\n    li 0,{N}\n    mtctr 0\n1:  lwz 3,0(30)\n    lwz 4,4(30)\n    lwz 10,8(30)\n    lwz 6,12(30)\n    rlwinm 7,6,0,0,2\n    mtcr 6\n    mtxer 7")
    # division by zero and overflow leave rD undefined
    if o.startswith('div'):
        E("    cmpwi 4,0\n    beq 2f\n    cmpwi 4,-1\n    beq 2f\n    mtcr 6")
    E("    "+inst(o,a,10,3,4)); E("    mfcr 11\n    mfxer 12"); E("    rlwinm 12,12,0,0,2")
    for r in (10,11,12): E(fold(r))
    E("2:  addi 30,30,16\n    bdnz 1b"); fin(i)
# ---- 2. load/store
ls=[]
for w,n in (('b',1),('h',2),('w',4)):
    for u in ('','u','x','ux'):
        ls.append(('l'+w+('z')+u,'st'+w+u,n)); 
    
ls+=[('lha','sth',2),('lhau','sthu',2),('lhax','sthx',2),('lhaux','sthux',2),('lwbrx','stwbrx',4),('lhbrx','sthbrx',2)]
for l,s,n in ls:
    for un in (0,1):
        i=rec(f'{l}/{s} +{un}')
        E(ha((30,'itab'))); E(ha((28,'buf'))); E(f"    addi 28,28,{256+un}\n    li 20,{i}\n    li 0,{N}\n    mtctr 0\n1:  lwz 3,0(30)\n    lwz 5,4(30)")
        E("    rlwinm 5,5,0,25,29\n    mr 27,28\n    stwx 3,27,5")
        x=lambda op,r: f"    {op} {r},27,5" if op.endswith('x') else f"    {op} {r},{R.choice([-8,0,4,64,100])}(27)"
        E(x(l,8)); E("    subf 26,28,27"); E(fold(8)); E(fold(26)); E("    mr 27,28"); E(x(s,3)); E("    subf 26,28,27"); E(fold(26))
        E("    lwz 9,-8(28)\n    lwz 10,0(28)\n    lwz 11,64(28)\n    lwzx 12,28,5"); 
        for r in (9,10,11,12): E(fold(r))
        E("    addi 30,30,16\n    bdnz 1b"); fin(i)
i=rec('lmw/stmw/lsw/stsw'); E(ha((30,'itab'))); E(ha((28,'buf')))
E(f"    li 20,{i}\n    mr 3,30\n    mr 4,28\n    lmw 22,16(3)\n    stmw 22,512(4)"); E(ha((28,'buf')))
E("    lwz 9,512(28)\n    lwz 10,520(28)\n    lwz 11,516(28)\n    addi 8,28,512\n    lswi 3,8,11"); 
for r in (9,10,11,3,4,5): E(fold(r))
E("    li 7,9\n    mtxer 7\n    li 16,3\n    lswx 9,8,16\n    addi 7,28,600\n    stswi 3,7,10\n    lwz 3,600(28)\n    lwz 4,604(28)\n    lhz 5,608(28)")
for r in (9,10,3,4,5): E(fold(r))
fin(i)
i=rec('lwarx/stwcx'); E(ha((28,'buf'))); E(f"    li 20,{i}\n    li 3,100\n    mtctr 3\n    li 3,0\n    stw 3,0(28)\n1:  lwarx 4,0,28\n    addi 4,4,3\n    stwcx. 4,0,28\n    bne- 1b\n    mfcr 5"); E(fold(5)); E("    bdnz 1b\n    lwz 4,0(28)"); E(fold(4))
E("    li 5,77\n    addi 6,28,4\n    lwarx 7,0,28\n    stwcx. 5,0,28\n    mfcr 8\n    stwcx. 4,0,28\n    mfcr 9\n    lwz 10,0(28)")
for r in (8,9,10): E(fold(r))
fin(i)
i=rec('dcbz'); E(ha((28,'buf'))); E(f"    li 20,{i}\n    li 3,-1\n    li 0,32\n    mtctr 0\n    addi 5,28,1020\n1:  stwu 3,4(5)\n    bdnz 1b\n    addi 6,28,1056\n    li 7,5\n    dcbz 7,6\n    addi 5,28,1020\n    li 0,32\n    mtctr 0\n2:  lwzu 3,4(5)"); E(fold(3)); E("    bdnz 2b"); fin(i)
# ---- 3. floating point
def dbl(): 
    import struct
    x=R.choice([0.0,-0.0,1.0,-1.0,1.5,2.0,3.0,1e300,-1e300,1e-300,1e-310,float('inf'),-float('inf'),1/3,1e38,1e39,1e-39,1e-46,16777217.0,2147483648.0,-2147483649.0,2.5,-0.5,0.5]) if R.random()<.55 else R.uniform(-1,1)*10**R.randrange(-30,30)
    return struct.unpack('>Q',struct.pack('>d',x))[0]
fops=[]
for o in ('fadd','fsub','fdiv','fadds','fsubs','fdivs'): fops.append((o,'d,a,b'))
for o in ('fmul','fmuls'): fops.append((o,'d,a,b'))
for o in ('fmadd','fmsub','fnmadd','fnmsub','fmadds','fmsubs','fnmadds','fnmsubs','fsel'): fops.append((o,'d,a,b,c'))
for o in ('fabs','fnabs','fneg','fmr','frsp','fctiw','fctiwz'): fops.append((o,'d,b'))
fops=[(o+s,a) for o,a in fops for s in ('','.')]+[('fcmpu','3,a,b'),('fcmpo','6,a,b')]
M=64
for rn in range(4):
  for o,a in fops:
    if rn and o.endswith('.'): continue
    i=rec(f'{o} {a} rn{rn}')
    fa=a.split(','); fa=[{'d':'10','a':'1','b':'2','c':'3'}.get(q,q) if k or q=='d' else q for k,q in enumerate(fa)]
    E(ha((30,'ftab'))); E(ha((28,'buf'))); E(f"    li 20,{i}\n    li 0,{M}\n    mtctr 0\n1:  mtfsfi 0,0\n    mtfsfi 1,0\n    mtfsfi 2,0\n    mtfsfi 3,0\n    mtfsfi 4,0\n    mtfsfi 5,0\n    mtfsfi 6,0\n    mtfsfi 7,{rn}\n    li 6,0\n    mtcr 6\n    lfd 1,0(30)\n    lfd 2,8(30)\n    lfd 3,16(30)\n    fmr 10,3")
    single=o.rstrip('.').endswith('s') and o.rstrip('.') not in ('fabs','fnabs')
    if single: E("    frsp 1,1\n    frsp 2,2\n    frsp 3,3") # other operands are undefined for these
    E("    "+o+" "+','.join(fa)); E("    mfcr 11\n    mffs 0\n    stfd 10,0(28)\n    stfd 0,8(28)\n    lwz 3,0(28)\n    lwz 4,4(28)\n    lwz 5,12(28)")
    E("    rlwinm 5,5,0,15,19") # FPRF only
    if 'fctiw' in o: E("    li 3,0\n    li 5,0")
    E("    rlwinm 7,3,12,21,31\n    cmplwi 1,7,0x7ff\n    bne 1,3f\n    rlwinm. 7,3,0,12,31\n    beq 3f\n    li 3,1\n    li 4,1\n    li 5,1\n3:") # NaN: only that it is one
    # A single which is denormalized: Emu68 reports that class, qemu-ppc the one of the same number as a double
    if single or o.startswith('frsp'):
        E("    cmplwi 1,7,0\n    beq 1,5f\n    cmplwi 1,7,897\n    bge 1,5f\n    li 5,0\n5:")
    # Emu68 rounds these to double and then to single. That is one unit in the last place off if the double lies exactly
    # between two singles and the sum did not: leave out these cases, and denormalized singles, where the place moves
    if single and 'm' in o and o.rstrip('.')!='fmuls':
        E(f"    {o.rstrip('.')[:-1]} 11,1,2,3\n    stfd 11,16(28)\n    lwz 7,16(28)\n    lwz 8,20(28)\n    rlwinm 7,7,12,21,31")
        E("    cmplwi 1,7,897\n    blt 1,6f\n    rlwinm 8,8,0,3,31\n    lis 7,0x1000\n    cmplw 1,7,8\n    bne 1,7f\n6:  li 3,0\n    li 4,0\n    li 5,0\n    li 11,0\n7:")
    if o.endswith('.'): E("    rlwinm 11,11,0,31,31")
    for r in (3,4,5)+(() if o.endswith('.') else (11,)): E(fold(r))
    E("    addi 30,30,8\n    bdnz 1b"); fin(i)
E("    mtfsfi 7,0")
i=rec('lfs/stfs/stfiwx'); E(ha((30,'ftab'))); E(ha((29,'itab'))); E(ha((28,'buf')))
E(f"    li 20,{i}\n    li 0,{M}\n    mtctr 0\n    li 6,8\n1:  lfsx 1,29,6\n    stfd 1,0(28)\n    lfd 2,0(30)\n    fabs 3,2\n    frsp 2,2\n    stfs 2,8(28)\n    lfdu 4,8(30)\n    stfiwx 4,28,6\n    stfsu 2,16(28)\n    lwz 7,0(28)\n    lwz 8,-8(28)\n    stfdu 4,-16(28)\n    lwz 9,4(28)\n    lwz 10,16(28)")
E("    rlwinm 3,10,9,24,31\n    cmpwi 3,255\n    beq 4f")
for r in (9,10): E(fold(r))
E("4:  addi 6,6,0\n    bdnz 1b"); fin(i)
# ---- 4. random programs
RG=[3,4,5,6,7,8,9,10,11,12]
def ri():
    while 1:
        o,a=R.choice(ops)
        if o.startswith('div') : continue
        break
    d,x,y=R.choice(RG),R.choice(RG),R.choice(RG)
    return "    "+inst(o,a,d,x,y)
lab=0
for p in range(260):
    i=rec(f'program {p}'); lab+=1; E(ha((30,'itab'))); E(ha((28,'buf'))); E(f"    addi 30,30,{16*R.randrange(8)}\n    li 20,{i}\n    li 0,{R.choice([2,5,40])}\n    mtctr 0")
    # A state of its own: flags and buffer do not depend on the tests before
    E(f"    lwz 26,40(30)\n    mtcr 26\n    lwz 26,44(30)\n    rlwinm 26,26,0,0,2\n    mtxer 26")
    for k in range(32): E(f"    lwz 26,{4*k}(30)\n    stw 26,{4*k}(28)")
    for k,r in enumerate(RG): E(f"    lwz {r},{4*k}(30)")
    E(f"P{lab}:"); n=0
    for _ in range(R.randrange(8,40)):
        c=R.random()
        if c<.72: E(ri())
        elif c<.80:
            r,off=R.choice(RG),4*R.randrange(32); E(f"    stw {r},{off}(28)"); E(f"    {R.choice(['lwz','lhz','lbz','lha'])} {R.choice(RG)},{4*R.randrange(32)}(28)")
        elif c<.90:
            n+=1; E(f"    bc {R.choice([4,12])},{R.randrange(32)},Q{lab}_{n}"); 
            for _ in range(R.randrange(1,4)): E(ri())
            E(f"Q{lab}_{n}:")
        elif c<.94: E(f"    bl sub{R.randrange(6)}")
        elif c<.97: E(f"    lis 27,ptab@ha\n    addi 27,27,ptab@l\n    rlwinm 26,{R.choice(RG)},2,28,29\n    lwzx 27,27,26\n    mtlr 27\n    blrl")
        else: E("    mfctr 0"); E(f"    add {R.choice(RG)},0,{R.choice(RG)}")
    E("    mfcr 25\n    mfxer 26\n    rlwinm 26,26,0,0,2")
    for r in RG+[25,26]: E(fold(r))
    E(f"    bdnz P{lab}"); fin(i)
# ---- 5. generated code, rewritten in place
i=rec('self modifying'); E(ha((28,'buf')))
E(f"""    li 20,{i}
    addi 27,28,2048
    lis 3,0x3860
    lis 5,0x4e80
    ori 5,5,0x20
    stw 5,4(27)
    li 0,300
    mtctr 0
    li 6,0
1:  addi 6,6,17
    or 4,3,6
    stw 4,0(27)
    dcbst 0,27
    sync
    icbi 0,27
    addi 7,27,4
    dcbst 0,7
    icbi 0,7
    sync
    isync
    mfctr 8
    mr 25,3
    mtctr 27
    bctrl
    mtctr 8
    mr 9,3
    mr 3,25"""); E(fold(9)); E("    bdnz 1b"); fin(i)
E("    b done")
for k in range(6):
    E(f"sub{k}:"); 
    for _ in range(3+k): E(ri())
    E("    blr")
E(".align 4\nptab: .long sub0,sub1,sub2,sub3\n.align 4\nitab:")
for _ in range(N*4+64): E(f"    .long {val()}")
E(".align 4\nftab:")
for _ in range(M+8): E("    .long 0x%x,0x%x"%(lambda d:(d>>32,d&0xffffffff))(dbl()))
open('body.s','w').write('\n'.join(out)+'\n'); open('names.txt','w').write('\n'.join(tests)+'\n')
