/* MPL-2.0. Execute the production Paula-only bounded bus adapter with fake GPIO,
 * time and lock ownership. No electrical/timing claim is made. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define PIN_KBRESET 4
#define PIN_TXN 3
#define PIN_D(n) (8+(n))
#define PISTORM_MODEL_32 32
#define PISTORM_MODEL_16 16
#ifndef PPC_PAULA_PS16
#define PPC_PAULA_PS16 0
#endif
#define REG_SLOT 5
#define REG_ADDR_LO 2
#define REG_ADDR_HI 3
#define REG_DATA_LO 0
#define REG_DATA_HI 1
#define TXN_READ (1<<10)
#define TXN_FC_SHIFT 11
#define TXN_SIZE_SHIFT 8
#define SIZE_BYTE 0
#define SIZE_WORD 1
#define SIZE_LONG 3
static uint32_t bus_owner,bus_depth,rc_bus_count,rc_bus_last,rc_bus_ring[16];
static unsigned housekeeper_enabled,ignore_reset,pistorm_model=32,g_fc=5;
static unsigned use_2slot=1,slot_active[2],next_slot,write_pending;
static uint64_t now;
static unsigned clock_step=1;
static unsigned pin_reads,port_writes,issued,inputs,outputs,strobe,strobe_off;
static unsigned captures,events,last_address,last_value,last_bytes;
static unsigned blocked,clock_stalled,reset_line=1,fail_at,ready_check_reset;
static unsigned paulaBusCore(void) { return 2; }
static uint64_t paulaBusUs(void) { if (!clock_stalled) { now+=clock_step; } return now; }
static unsigned paulaBusPins(void) {
    pin_reads++;
    if (ready_check_reset && pin_reads>=ready_check_reset) { reset_line=0; }
    return (0xccddu<<8)|(reset_line?1u<<PIN_KBRESET:0)|((blocked || (fail_at && issued>=fail_at))?1u<<PIN_TXN:0);
}
static void set_input(void) { inputs++; }
static void set_output(void) { outputs++; }
static void write_ps_reg_ps32(unsigned reg,unsigned value) {
    port_writes++;
    if (reg==REG_ADDR_HI) { assert(value&TXN_READ); issued++; }
}
static unsigned port16;
static void write_ps_reg_ps16(unsigned reg,unsigned value) {
    port16++;
    if (reg==REG_ADDR_HI) { assert(value&TXN_READ); issued++; }
}
static unsigned read_ps_reg_ps32(unsigned reg) { return reg==REG_DATA_HI?0xaabb:0xccdd; }
static void paulaBusReadStrobe(unsigned on,unsigned reg) { assert(reg==REG_DATA_LO); strobe=on; if (!on) { strobe_off++; } }
static void bus_give(int* guard) { (void)guard; assert(bus_depth==1 && bus_owner==3); bus_depth=0; bus_owner=0; }
static void paulaHdmiCapture(unsigned on) { (void)on; captures++; }
static void paulaHdmiObserve(unsigned a,unsigned v,unsigned n) { events++; last_address=a; last_value=v; last_bytes=n; }
#include "paula_bus.inc"
static void ready(void) {
    paulaBusResetBegin(); assert(!psPaulaBusReady());
    paula_protocol_ready=1; housekeeper_enabled=1; ignore_reset=0; reset_line=1;
    paulaBusResetEnd(); rc_bus_count+=64;
    assert(psPaulaBusReady());
}
static void early(void) {
    unsigned before=issued,ports=port_writes,old_events=events;
    assert(!psPaulaCapture(1)); assert(!psPaulaSeedDmacon()); assert(!psPaulaSeedCia()); assert(!psPaulaSnapshot(0,16));
    assert(issued==before && port_writes==ports && events==old_events && bus_owner==0);
}
int main(void) {
    early(); assert(!pin_reads); // No GPIO access before initialized/reset gates.
    paula_protocol_ready=1; early(); assert(!pin_reads);
    paulaBusResetEnd(); early(); assert(!pin_reads);
    housekeeper_enabled=1; early(); assert(!pin_reads); // Not enough post-reset traffic.
    rc_bus_count+=64; ignore_reset=1; early(); assert(!pin_reads);
    ignore_reset=0; reset_line=0; early();
    ready(); assert(psPaulaCapture(1) && captures==1);
    for (use_2slot=0;use_2slot<2;use_2slot++) {
        assert(psPaulaSeedDmacon());
        assert(last_address==0xdff096 && last_value==(0x8000|(0xccdd&0x020f)) && last_bytes==2);
        assert(psPaulaSeedCia()); assert(last_address==0xbfe001 && last_value==0xdd && last_bytes==1);
        assert(psPaulaSnapshot(0x100,16)==16 && last_address==0x13c && last_value==0xaabbccdd && last_bytes==4);
        assert(!bus_owner && !bus_depth && !write_pending && !strobe);
    }
    unsigned before=issued;
    assert(!psPaulaSnapshot(1,16) && !psPaulaSnapshot(0,17) && !psPaulaSnapshot(0x1ffffc,2));
    assert(issued==before);
    bus_owner=1; bus_depth=1; uint64_t start=now;
    assert(!psPaulaSeedCia() && issued==before && now-start<=1002 && paula_bus_result==PB_LOCK_TIMEOUT);
    assert(bus_owner==1 && bus_depth==1); // Never release another core's lock.
    assert(psPaulaCapture(0));
    clock_stalled=1; assert(!psPaulaSeedDmacon() && bus_owner==1 && bus_depth==1);
    clock_stalled=0; bus_owner=bus_depth=0;
    for (use_2slot=0;use_2slot<2;use_2slot++) {
        ready(); blocked=1; start=now;
        assert(!psPaulaSeedCia() && now-start<=1005 && !bus_owner && !strobe && paula_bus_result==PB_TXN_TIMEOUT);
        assert(use_2slot?slot_active[next_slot]:write_pending);
        assert(!psPaulaBusReady()); early(); // Poison prevents repeated hardware attempts.
        blocked=0; slot_active[0]=slot_active[1]=write_pending=0;
        ready(); blocked=1;
        if (use_2slot) { slot_active[next_slot]=1; } else { write_pending=1; }
        before=issued;
        assert(!psPaulaSnapshot(0,16) && issued==before && !bus_owner); // Pending CPU write drain timeout.
        blocked=0; slot_active[0]=slot_active[1]=write_pending=0;
    }
    use_2slot=1; ready(); clock_step=200;
    assert(!psPaulaSnapshot(0,16) && paula_bus_result==PB_BATCH_TIMEOUT && !bus_owner && !paula_poison);
    clock_step=1;
    use_2slot=1; ready(); before=events; fail_at=issued+3;
    assert(!psPaulaSnapshot(0,16) && events==before+2 && !bus_owner); // No partial success.
    fail_at=0; slot_active[0]=slot_active[1]=0;
    ready(); blocked=clock_stalled=1; unsigned pins=pin_reads;
    assert(!psPaulaSeedDmacon() && pin_reads-pins<=PB_SPINS+3 && !bus_owner);
    blocked=clock_stalled=0; slot_active[0]=slot_active[1]=0;
    ready(); ready_check_reset=pin_reads+2; before=issued;
    assert(!psPaulaSeedCia() && issued==before && !bus_owner); // Reset raced lock acquisition.
    ready_check_reset=0;
    uint32_t status[4]; psPaulaBusState(status);
    assert(!status[0] && status[2]>=6 && status[3]==0xdff002);
    // PiStorm16: closed without the build flag; with it word reads through the 16-bit register writes, no slots.
    paula_poison=0; fail_at=0; slot_active[0]=slot_active[1]=write_pending=0; use_2slot=1;
    pistorm_model=PISTORM_MODEL_16; ready_check_reset=0; reset_line=1;
    paulaBusResetEnd(); rc_bus_count+=64;
    if (!PPC_PAULA_PS16) { assert(!psPaulaBusReady()); early(); puts("PASS PiStorm16 stays closed without PPC_PAULA_PS16"); }
    else {
        unsigned p32=port_writes; before=issued; unsigned ev=events; unsigned slot=next_slot;
        assert(psPaulaSeedDmacon() && last_address==0xdff096 && last_value==(0x8000|(0xccdd&0x020f)));
        assert(psPaulaSeedCia() && last_address==0xbfe001 && last_value==0xdd && last_bytes==1);
        assert(psPaulaSnapshot(0x100,16)==16 && last_address==0x13c && last_value==0xccddccdd && last_bytes==4);
        assert(issued==before+2+32 && events==ev+2+16 && port_writes==p32 && port16==2*(2+32));
        assert(!bus_owner && !write_pending && !strobe && !slot_active[0] && !slot_active[1] && next_slot==slot);
        write_pending=1; blocked=1; before=issued;
        assert(!psPaulaSnapshot(0,16) && issued==before && !bus_owner && paula_bus_result==PB_TXN_TIMEOUT);
        assert(!psPaulaBusReady()); early(); // Poisoned after the stall, as on PiStorm32.
        blocked=0; write_pending=0; ready(); fail_at=issued+3; ev=events;
        assert(!psPaulaSnapshot(0,16) && events==ev+1 && !bus_owner && !strobe); // Half a long is not published.
        fail_at=0;
        puts("PASS PiStorm16 with PPC_PAULA_PS16: seeds, 16 longs as 32 word reads, stall poison, no half long");
    }
    puts("PASS actual bounded bus adapter: early gates issue zero reads; one/two-slot byte/word/long reads and DMACON mask; invalid range rejection");
    puts("PASS lock contention, pending-slot/transaction stalls, reset race and stopped timer all return; RD/input/lock cleanup; timeout poison; no partial snapshot success");
    return 0;
}
