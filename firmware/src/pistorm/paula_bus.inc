/* This Source Code Form is subject to the Mozilla Public License, v. 2.0.
 * If a copy of the MPL was not distributed with this file, You can obtain one
 * at http://mozilla.org/MPL/2.0/.
 * Paula-only bounded PiStorm32 reads. Included by ps_protocol.c and the host
 * fault-injection harness; ordinary CPU transactions retain their implementation.
 * PPC_PAULA_PS16=1 (experimental, not tested on hardware here): PiStorm16 too. It has one
 * pending transaction and no slots, and its memory is read a word at a time. */
#define paulaBus16() (PPC_PAULA_PS16 && pistorm_model==PISTORM_MODEL_16)
#define PB_REG(r,v) do { if (paulaBus16()) { write_ps_reg_ps16(r,v); } else { write_ps_reg_ps32(r,v); } } while (0)
static unsigned paula_protocol_ready, paula_reset_ready, paula_poison;
static unsigned paula_bus_result, paula_bus_timeouts, paula_bus_last;
static uint32_t paula_reset_count;

enum { PB_OK, PB_NOT_READY, PB_LOCK_TIMEOUT, PB_TXN_TIMEOUT, PB_BATCH_TIMEOUT };
#define PB_SPINS 100000u

static void paulaBusResetBegin(void)
{
    __atomic_store_n(&paula_reset_ready,0,__ATOMIC_RELEASE);
}
static void paulaBusResetEnd(void)
{
    paula_reset_count=rc_bus_count;
    __atomic_store_n(&paula_poison,0,__ATOMIC_RELEASE);
    __atomic_store_n(&paula_reset_ready,1,__ATOMIC_RELEASE);
}
unsigned psPaulaBusReady(void)
{
    // No GPIO access at all before setup/reset/guest dispatch have completed.
    if (!__atomic_load_n(&paula_protocol_ready,__ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&paula_reset_ready,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&paula_poison,__ATOMIC_ACQUIRE) ||
        !housekeeper_enabled || ignore_reset || (pistorm_model!=PISTORM_MODEL_32 && !paulaBus16()) ||
        (uint32_t)(rc_bus_count-paula_reset_count)<64) { return 0; }
    return !!(paulaBusPins() & (1u<<PIN_KBRESET));
}
void psPaulaBusState(uint32_t state[4])
{
    state[0]=psPaulaBusReady(); state[1]=paula_bus_result;
    state[2]=paula_bus_timeouts; state[3]=paula_bus_last;
}
static unsigned paulaBusTake(void)
{
    if (paulaBusCore()!=2 || !psPaulaBusReady()) { paula_bus_result=PB_NOT_READY; return 0; }
    uint64_t end=paulaBusUs()+1000;
    unsigned me=paulaBusCore()+1;
    for (unsigned budget=PB_SPINS; budget; budget--) {
        uint32_t empty=0;
        if (__atomic_compare_exchange_n(&bus_owner,&empty,me,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            bus_depth=1;
            // Reset may have begun while this caller waited for the owner.
            if (!psPaulaBusReady()) {
                int guard=0; bus_give(&guard); paula_bus_result=PB_NOT_READY; return 0;
            }
            paula_bus_result=PB_OK; return 1;
        }
        if (paulaBusUs()>=end) { break; }
    }
    paula_bus_result=PB_LOCK_TIMEOUT; paula_bus_timeouts++; return 0;
}
static unsigned paulaBusWait(uint64_t end)
{
    for (unsigned budget=PB_SPINS; budget; budget--) {
        unsigned pins=paulaBusPins();
        if (!(pins&(1u<<PIN_KBRESET)) || !__atomic_load_n(&paula_reset_ready,__ATOMIC_ACQUIRE)) { break; }
        if (!(pins&(1u<<PIN_TXN))) { return 1; }
        if (paulaBusUs()>=end) { break; }
    }
    paula_bus_result=PB_TXN_TIMEOUT; paula_bus_timeouts++;
    __atomic_store_n(&paula_poison,1,__ATOMIC_RELEASE);
    return 0;
}
static unsigned paulaBusRead(unsigned address,unsigned size,uint32_t* value,uint64_t end)
{
    if (!psPaulaBusReady()) { paula_bus_result=PB_NOT_READY; return 0; }
    if (paulaBusUs()>=end) { paula_bus_result=PB_BATCH_TIMEOUT; paula_bus_timeouts++; return 0; }
    paula_bus_last=address;
    unsigned two=use_2slot && !paulaBus16();
    set_output();
    if (two) { write_ps_reg_ps32(REG_SLOT,next_slot); }
    if ((two ? slot_active[next_slot] : write_pending) && !paulaBusWait(end)) {
        set_input(); return 0;
    }
    // BUS_LOCK already belongs to core 2. Count only actually issued reads.
    rc_bus_ring[rc_bus_count++ & 15]=rc_bus_last=address;
    PB_REG(REG_ADDR_LO,address&0xffff);
    PB_REG(REG_ADDR_HI,TXN_READ|(g_fc<<TXN_FC_SHIFT)|(size<<TXN_SIZE_SHIFT)|((address>>16)&255));
    // Preserve a pending transaction on timeout so the next CPU cannot overwrite it.
    if (two) { slot_active[next_slot]=1; } else { write_pending=1; }
    set_input();
    if (!two) { paulaBusReadStrobe(1,REG_DATA_LO); }
    unsigned complete=paulaBusWait(end);
    if (!two) {
        if (complete) { *value=(paulaBusPins()>>PIN_D(0))&65535; }
        paulaBusReadStrobe(0,REG_DATA_LO); // Always release RD, including timeout.
    } else if (complete) { *value=read_ps_reg_ps32(REG_DATA_LO); }
    if (!complete) { return 0; }
    if (size==SIZE_BYTE) { *value&=255; }
    else if (size==SIZE_LONG) { *value|=read_ps_reg_ps32(REG_DATA_HI)<<16; }
    if (two) { slot_active[next_slot]=0; next_slot=(next_slot+1)&1; }
    else { write_pending=0; }
    return 1;
}
unsigned psPaulaCapture(unsigned enabled)
{
    if (!enabled) {
        // Atomic publication stop is safe without waiting for a wedged owner.
        // A later enable acquires the bus before resetting the ring/generation.
        paulaHdmiCapture(0); return 1;
    }
    if (!paulaBusTake()) { return 0; }
    paulaHdmiCapture(1);
    int guard=0; bus_give(&guard); return 1;
}
static unsigned paulaBusSeed(unsigned address,unsigned size)
{
    if (!paulaBusTake()) { return 0; }
    uint32_t value=0;
    unsigned ok=paulaBusRead(address,size,&value,paulaBusUs()+1000);
    if (ok) {
        if (address==0xdff002) { paulaHdmiObserve(0xdff096,0x8000|(value&0x020f),2); }
        else { paulaHdmiObserve(0xbfe001,value,1); }
    }
    int guard=0; bus_give(&guard); return ok;
}
unsigned psPaulaSeedDmacon(void) { return paulaBusSeed(0xdff002,SIZE_WORD); }
unsigned psPaulaSeedCia(void) { return paulaBusSeed(0xbfe001,SIZE_BYTE); }
unsigned psPaulaSnapshot(uint32_t address,unsigned words)
{
    if (!words || words>16 || (address&3) || address>0x200000-words*4 || !paulaBusTake()) { return 0; }
    unsigned done=0;
    uint64_t end=paulaBusUs()+2000; // Whole 16-word batch, not 16 unbounded transactions.
    for (;done<words;done++,address+=4) {
        uint32_t value=0,low=0;
        if (paulaBus16()) {
            if (!paulaBusRead(address,SIZE_WORD,&value,end) || !paulaBusRead(address+2,SIZE_WORD,&low,end)) { break; }
            value=value<<16|low;
        } else if (!paulaBusRead(address,SIZE_LONG,&value,end)) { break; }
        paulaHdmiObserve(address,value,4);
    }
    int guard=0; bus_give(&guard);
    return done==words ? done : 0; // Partial snapshot is a fault, never silent success.
}
