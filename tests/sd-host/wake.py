#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise production JIT exit emission with a tiny instruction recorder.

No firmware build or target execution. We extract the actual loop epilogue and
wait translator, then interpret their exit/loop instructions. The board raises
INT.BOARD, a part of INT64, with each of its events: a loop or a wait has to
reach the dispatcher when it is set. The bench without the board does not know
INT64, there the endless loop and the wait return to the dispatcher every time.
"""
from itertools import product
from pathlib import Path
import re
import subprocess
import sys

root = Path(__file__).resolve().parents[2]
translator = (root / "firmware/src/PPC_Translator.cpp").read_text()
system = (root / "firmware/src/PPC_SystemInstructions.cpp").read_text()
# Exercise the exact production policy, not a second copy.
end = translator.index("    uint32_t *main_block_end = local_translator.tc_CodePtr;")
start = translator.index("    if (orig_ppccodeptr != local_translator.getPC()) inner_loop = FALSE;")
block = translator[start:end]
wait = system[system.index("int wait(PPCTranslatorContext"):system.index("int eieio(PPCTranslatorContext")]
wait = wait.replace("int wait(", "int emit_wait(", 1)
program = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#define FALSE false
enum { CTX_INSN_COUNT=0, LSL=0, sys_CNTPCT_EL0=0 };
#define kprintf(...) ((void)0)
struct PPCState { uint64_t INT64, IDLE_TIME; };
struct GPR {
    operator int() const { return 0; }
    static GPR allocate() { return {}; }
};
enum { LOAD=1, LOOP=2, RETURN=3, SLEEP=4, STOP=5, BRANCH=6, PENDING=7, CHAIN=8, INDIRECT=9 };
uint32_t mov_simd_to_reg(int,int) { return 0; }
uint32_t mov_reg_to_simd(int,int) { return 0; }
uint32_t ldr64_offset(int,int,int) { return LOAD; }
uint32_t str64_offset(int,int,int) { return 0; }
uint32_t mrs(int,int) { return 0; }
uint32_t sub64_reg(int,int,int,int,int) { return 0; }
uint32_t add64_reg(int,int,int,int,int) { return 0; }
uint32_t cbz_64(int,int) { return LOOP; }
uint32_t bx_lr() { return RETURN; }
uint32_t wfe() { return SLEEP; }
uint32_t add64_immed(int,int,int) { return 0; }
uint32_t ldxr64(int,int) { return LOAD; }
uint32_t cbnz_64(int,int) { return PENDING; }
uint32_t b(int) { return BRANCH; }
struct PPCTranslatorContext {
    uint32_t storage[64]{}, guest[4]{0x48000000};
    uint32_t *tc_CodeStart=storage, *tc_CodePtr=storage, *pc=guest;
    int tc_InsnCount=4, advanced=0;
    bool tc_ForceCExit=false, known=true;
    uint32_t *getPC() { return pc; }
    GPR getCTX() { return {}; }
    void emit(uint32_t op) { *tc_CodePtr++ = op; }
    void emit(std::initializer_list<uint32_t> ops) { for (auto op:ops) emit(op); }
    void flushAllFPRs() {} void flushAllGPRs() {} void flushPC() {}
    uint8_t allocARMRegister() { return 0; }
    void freeARMRegister(int) {}
    void advancePC(int bytes) { advanced += bytes; }
    void emitStop() { emit(STOP); }
    bool isTargetKnown() { return known; }
    void emitChainJump(uint32_t *) { emit(CHAIN); }
    void emitIndirectJump() { emit(INDIRECT); }
    bool has(uint32_t op) { for (auto p=tc_CodeStart; p<tc_CodePtr; ++p) if (*p == op) return true; return false; }
};
static void epilogue(PPCTranslatorContext &local_translator, bool inner_loop, uint32_t *orig_ppccodeptr, bool break_loop=false) {
''' + block + r'''
    (void)out_code;
}
''' + wait + r'''
// pending: INT64 is not zero. Chained and indirect exits test it themselves and return to the dispatcher then.
static bool reaches_dispatcher(PPCTranslatorContext &tc, bool pending) {
    for (auto p=tc.tc_CodeStart; p<tc.tc_CodePtr; ++p) {
        if (*p == PENDING && pending) { while (*p != BRANCH) ++p; continue; }
        if ((*p == LOOP || *p == BRANCH) && !pending) return false;
        if (*p == RETURN || *p == STOP) return true;
        if (*p == CHAIN || *p == INDIRECT) return pending;
    }
    return false;
}
int main() {
    const bool bench = PPC_BRIDGE && !PPC_BOARD;
    for (int length: {1, 2, 4, 32}) {
        PPCTranslatorContext tc;
        tc.tc_InsnCount=length;
        tc.emit(0);
        epilogue(tc, true, tc.getPC());
        assert(reaches_dispatcher(tc, true));
        // On the bench "b ." is no loop but a chained exit, and chaining is off there.
        assert(tc.has(LOOP) == !(bench && length == 1));
        assert(tc.has(SLEEP) == (length == 1 && !bench));   // "b ." sleeps, its event wakes it
        assert(!reaches_dispatcher(tc, false));
    }
    PPCTranslatorContext normal;
    epilogue(normal, false, normal.getPC());
    assert(normal.has(CHAIN) && !normal.has(LOOP));
    PPCTranslatorContext different_end;
    epilogue(different_end, true, different_end.getPC()+1);
    assert(different_end.has(CHAIN) && !different_end.has(LOOP));
    PPCTranslatorContext unknown;
    unknown.known = false;
    epilogue(unknown, false, unknown.getPC(), true);
    assert(unknown.has(INDIRECT) && !unknown.has(CHAIN));
    // Changes of MSR and exceptions go through the dispatcher, whatever the target is.
    for (bool known: {false, true}) {
        PPCTranslatorContext forced;
        forced.tc_ForceCExit = true; forced.known = known;
        epilogue(forced, false, forced.getPC(), true);
        assert(reaches_dispatcher(forced, false));
    }
    PPCTranslatorContext tc;
    assert(emit_wait(&tc, 0) == 1);
    assert(tc.advanced == 4); // SRR0/resume must not skip the following instruction.
    assert(reaches_dispatcher(tc, true));
    assert(reaches_dispatcher(tc, false) == bench);
    assert(emit_wait(&tc, 1) == -1);
    puts("PASS: production loop, exit and wait policies; PC advances once");
}
'''
out = Path(sys.argv[1])
(out / "wake.cpp").write_text(program)
for (bridge, board), counter in product(((0, 0), (1, 0), (1, 1)), (0, 1)):
    subprocess.run([sys.argv[2], "-x", "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    f"-DPPC_BRIDGE={bridge}", f"-DPPC_BOARD={board}", f"-DEMU68_INSN_COUNTER={counter}",
                    str(out / "wake.cpp"), "-o", str(out / "wake")], check=True)
    subprocess.run([str(out / "wake")], check=True)

# The board publishes the event first, then raises INT.BOARD, then wakes the core. The dispatcher clears the flag
# before it reads the control words.
board = (root / "firmware/src/boards/blizzardppc.c").read_text()
event = board[board.index("static void event(void)"):]
event = event[:event.index("\n}")]
assert event.index("put(BR_EVENT_SEQ") < event.index("ppc_own_kick()") < event.index("sev")
loop = (root / "firmware/include/emu68/ppc/system_loop.hpp").read_text()
taken = loop[loop.index("ctx->INT.BOARD = 0;"):]
assert taken.index("dmb ish") < taken.index("PPCBridgeEvents(")

# Compile the production accessors, then check the ordering instructions. A
# native stress test alone cannot prove ordering on a strongly ordered host.
bridge_source = (root / "firmware/src/PPC_Bridge.cpp").read_text()
def accessors(source):
    start = source.index('#if PPC_BRIDGE_ORDERED')
    return source[start:source.index('#endif', start) + len('#endif')]
publication = '''#include <stdint.h>
#define LE32(x) (x)
uint32_t bppc_page[64];
namespace Board {
''' + accessors(board) + '''
}
namespace Bridge {
static volatile uint32_t *const br = bppc_page;
''' + accessors(bridge_source) + '''
}
extern "C" void board_publish(uint32_t level, uint32_t seq) { Board::put(4,level); Board::put(6,seq); }
extern "C" uint32_t bridge_read() { return Bridge::get(6) ^ Bridge::get(4); }
extern "C" uint32_t board_read() { return Board::get(7); }
extern "C" void bridge_publish(uint32_t value) { Bridge::put(7,value); }
'''
(out / 'publication.cpp').write_text(publication)
for ordered in (0, 1):
    subprocess.run([sys.argv[2], '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-S',
                    f'-DPPC_BRIDGE_ORDERED={ordered}', str(out / 'publication.cpp'),
                    '-o', str(out / 'publication.s')], check=True)
    assembly = (out / 'publication.s').read_text()
    acquires = len(re.findall(r'\b(?:ldar|ldapr)\b', assembly))
    releases = len(re.findall(r'\bstlr\b', assembly))
    if ordered:
        assert acquires >= 3, 'bridge publication lacks acquire loads'
        assert releases >= 3, 'bridge publication lacks release stores'
    else:
        assert acquires == releases == 0, 'isolation switch retained ordered accessors'
print('PASS: production board/bridge ordered and legacy accessors compile as selected')
