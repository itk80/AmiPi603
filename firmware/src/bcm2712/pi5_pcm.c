/* SPDX-License-Identifier: MPL-2.0 */
/* BCM2712 HDMI0. Inactive until the guest requests a read-only timing
 * measurement. No DMA, PHY, video mode, reset controller or bus changes. */
#include "config.h"
#if PI5_PCM
#include "pi5_pcm.h"
#include "pi5_paula.h"
#include "../raspi/hdmi_audio_signal.h"

enum {
    MAP=0x14a4, CONFIG=0x14a8, PACKET=0x14c0, CFG=0x14c4, STATUS=0x14cc,
    CRP=0x14d0, CTS0=0x14d4, CTS1=0x14d8, HA=0x14ec, HB=0x14f0, VA=0x14f4,
    VB=0x14f8, PLUG=0x15c8, AVI=0x3848, RAM=0x3890, CTL=0x20010, THR=0x20014,
    FMT=0x20018, DATA=0x2001c, SMP=0x20020, FRAME=0x20060,
    SLOT=16, ENABLE=8, BUSY=16384, FULL=2048, ERR=0x8006, CLEAR=513,
    SETTINGS=0x31f0, STEREO=0x3020
};
#ifndef PI5_PCM_TEST
extern uintptr_t mmu_virt2phys(uintptr_t);
#define PCM_VA 0xf4700000ULL    /* PA 0x107c700000 in the VC7 window */
static int mapped(void)
{
    return mmu_virt2phys(PCM_VA+CTL)==0x107c720010ULL &&
           mmu_virt2phys(PCM_VA+CFG)==0x107c7014c4ULL &&
           mmu_virt2phys(PCM_VA+RAM)==0x107c703890ULL;
}
static uint32_t rd(unsigned reg)
{
    unsigned v=*(volatile uint32_t *)(PCM_VA+reg);
    __asm__ volatile("dmb oshld" ::: "memory");
    return __builtin_bswap32(v);
}
static void wr(unsigned reg, uint32_t v)
{
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t *)(PCM_VA+reg)=__builtin_bswap32(v);
    __asm__ volatile("dsb oshst" ::: "memory");
}
static uint64_t now(void)
{
    uint64_t t;
    __asm__ volatile("mrs %0, cntpct_el0":"=r"(t));
    return t/54;
}
#endif
extern void *PPCMMUHostAddress(uint32_t, int);
#define LOAD(x) __atomic_load_n(&(x),__ATOMIC_ACQUIRE)
#define STORE(x,v) __atomic_store_n(&(x),(v),__ATOMIC_RELEASE)
static unsigned data[PCM_SIZE], head, tail, command, report[PC_WORDS], selector, accepted;
static unsigned channel, sample, previous, edges, owned, quiet, iec_frame, progress;
static uint64_t deadline, first, poll;
static const unsigned settings[]={MAP,CONFIG,PACKET,CRP,CTS0,CTS1,THR,FMT,SMP};
static unsigned saved[9], info[9], ctl, slot;
static unsigned pending(void) { return LOAD(head)-LOAD(tail); }
static void state(unsigned s) { STORE(report[PC_PHASE],s); }
static void reason(unsigned r) { STORE(report[PC_REASON],r); }
static int linked(void) { return (rd(CFG)&65536) && (rd(PLUG)&1); }
static int occupied(void)
{
    /* An AVI/Audio InfoFrame can be active without an MAI producer.
     * Only accept the idle firmware signature, never an enabled stream. */
    if (rd(CTL)&(ENABLE|BUSY)) return 1;
    if (!((rd(CFG)|rd(STATUS))&SLOT)) return 0;
    return !(rd(CFG)&rd(STATUS)&SLOT) || rd(SMP) || rd(CTL)!=0x420 ||
           rd(PACKET)!=0x21000403;
}

#if PI5_PAULA
#include "pi5_paula.inc"
#endif
uint32_t pi5PcmPort(unsigned reg, int write, uint32_t v)
{
    switch (reg) {
        case PCM_CAP: return write ? 0 : PCM_ID;
        case PCM_OP:
#if PI5_PAULA
            if (write && v==PA5_ON) STORE(command,v);
#endif
            if (write && v>=PCM_STOP && v<=PCM_START) STORE(command,v);
            return LOAD(report[PC_PHASE]);
        case PCM_PUSH:
            if (write) {
                unsigned s=LOAD(report[PC_PHASE]);
                accepted=0;
#if PI5_PAULA
                if (LOAD(pa_active)) break;
#endif
                if ((s!=PCM_READY && s!=PCM_PLAYING) || !v || (v & 1023) ||
                    pending()>PCM_SIZE-PCM_BLOCK) break;
                const uint8_t *p=PPCMMUHostAddress(v,0);
                if (!p) break;
                unsigned h=LOAD(head);
                for (unsigned i=0;i<PCM_BLOCK;i++,p+=4)
                    data[(h+i)&(PCM_SIZE-1)]=(unsigned)p[0]<<24 | (unsigned)p[1]<<16 |
                                            (unsigned)p[2]<<8 | p[3];
                STORE(head,h+PCM_BLOCK);
                accepted=1;
            }
            return accepted;
        case PCM_READ:
            if (write) selector=v;
#if PI5_PAULA
            if (selector>=PA5_OWNER && selector<PA5_END) return pa_read(selector);
#endif
            if (selector==PC_PENDING) return pending();
            return selector<PC_WORDS ? LOAD(report[selector]) : 0;
    }
    return 0;
}

static void snapshot(void)
{
    const unsigned regs[]={CTL,CFG,STATUS,PLUG,HA,HB,VA,VB,FRAME,SMP,PACKET};
    for (unsigned i=0;i<sizeof regs/sizeof *regs;i++) STORE(report[PC_CTL+i],rd(regs[i]));
    STORE(report[PC_AVI],rd(AVI));
    STORE(report[PC_VIC],rd(AVI+8)&127);
    STORE(report[PC_SAVED_CTS],rd(CTS0));
}

static void stop(unsigned error)
{
    if (error) reason(error);
    if (!owned) { state(error ? PCM_FAULT : PCM_IDLE); return; }
    wr(CFG,rd(CFG)&~SLOT);
    wr(CTL,STEREO|ERR);
    deadline=now()+100000;
    state(PCM_STOPPING);
}

static void feed(void)
{
    for (unsigned i=0;i<16 && !(rd(CTL)&FULL);i++) {
        unsigned t=LOAD(tail);
        if (!channel) {
            if (LOAD(head)==t) {
                if (++quiet>=480) { stop(PCM_OK); return; }
                sample=0;
            } else {
                quiet=0;
                sample=data[t&(PCM_SIZE-1)];
                STORE(tail,t+1);
            }
        }
        unsigned n=LOAD(report[PC_FRAMES]);
        int16_t pcm=(int16_t)(channel ? sample : sample>>16);
        wr(DATA,hdmiAudioSubframe(pcm,iec_frame,channel));
        channel^=1;
        if (!channel) {
            /* The diagnostic counter wraps after about 25 hours. Keep the
             * 192-frame channel status block independent of that counter. */
            if (++iec_frame==192) iec_frame=0;
            STORE(report[PC_FRAMES],n+1);
        }
    }
}

static void configure(void);
static void start(void)
{
    if (!linked()) { stop(PCM_LINK); return; }
    if (occupied()) { stop(PCM_IN_USE); return; }
    if (pending()<2048 || rd(HA)!=LOAD(report[PC_HA]) || rd(HB)!=LOAD(report[PC_HB]) ||
        rd(VA)!=LOAD(report[PC_VA]) || rd(VB)!=LOAD(report[PC_VB])) { stop(PCM_TIMING); return; }
    for (unsigned i=0;i<9;i++) { saved[i]=rd(settings[i]); info[i]=rd(RAM+4*i); }
    ctl=rd(CTL)&SETTINGS;
    slot=rd(CFG)&SLOT;
    owned=1;
    if (slot) {
        wr(CFG,rd(CFG)&~SLOT);
        deadline=now()+100000;
        state(PCM_WAIT_SLOT);
    } else configure();
}

static void configure(void)
{
    unsigned packet[9];
    hdmiAudioInfoframe(packet);
    wr(CTL,CLEAR|ERR);
    wr(SMP,2250u<<8);
    wr(FMT,0x20900);
    wr(THR,0x10101c1c);
    wr(MAP,0x10);
    wr(CONFIG,(3u<<26)|3);
    wr(PACKET,(1u<<29)|(1u<<24)|(8<<10)|3);
    wr(CRP,(1u<<24)|6144);
    wr(CTS0,LOAD(report[PC_CTS]));
    wr(CTS1,LOAD(report[PC_CTS]));
    for (unsigned i=0;i<9;i++) wr(RAM+4*i,packet[i]);
    wr(CTL,STEREO);
    channel=quiet=iec_frame=0;
    feed();
    wr(CFG,rd(CFG)|SLOT);
    deadline=now()+100000;
    state(PCM_STARTING);
}

/* Core 2 services a bounded number of subframes per housekeeper pass. */
void pi5PcmService(void)
{
    unsigned op=LOAD(command), s=LOAD(report[PC_PHASE]);
    if (op) op=__atomic_exchange_n(&command,0,__ATOMIC_ACQ_REL);
#if PI5_PAULA
    op=pa_control(op,s);
#endif
    if (!op && (s==PCM_IDLE || s==PCM_FAULT || s==PCM_READY)) return;
    if (op==PCM_STOP) { stop(PCM_OK); return; }
    if (op==PCM_PROBE && !owned) {
        if (!mapped()) { stop(PCM_MAP); return; }
        for (unsigned i=1;i<PC_WORDS;i++) STORE(report[i],0);
        STORE(tail,LOAD(head));
        snapshot();
        if (!linked()) { stop(PCM_LINK); return; }
        previous=rd(FRAME);
        edges=0;
        poll=0;
        deadline=now()+1800000;
        state(PCM_CLOCK);
        return;
    }
    if (s==PCM_READY && op==PCM_START) { start(); return; }
    uint64_t t=now();
    if (s==PCM_CLOCK) {
        if (t>deadline) { stop(PCM_TIMING); return; }
        if (t<poll) return;
        poll=t+8;
        unsigned frame=rd(FRAME);
        if (frame==previous) return;
        previous=frame;
        if (edges++==0) first=t;
        if (edges!=61) return;
        snapshot();
        unsigned us=t-first;
        STORE(report[PC_CLOCK_US],us);
        unsigned a=rd(HA), b=rd(HB), c=rd(VA), d=rd(VB);
        unsigned w=(a&16383)+((a>>16)&8191)+(b&2047)+((b>>16)&2047);
        unsigned h=(c&8191)+((c>>16)&127)+((c>>24)&31)+(d&511);
        /* Firmware can leave VFP at zero in the HDMI block. Require the
         * exact observed porch signature and a matching AVI VIC in that case. */
        if (a==0x0058c780 && b==0x0094002c && c==0x05000438 && d==36 &&
            (rd(CFG)&rd(STATUS)&4) && (rd(AVI)&255)==0x82 && (rd(AVI+8)&127)==16)
            h+=4;
        if (!linked() || (a&16383)!=1920 || (c&8191)!=1080 || w!=2200 || h!=1125 ||
            !((us>=999800 && us<=1000200) || (us>=1000800 && us<=1001200))) {
            stop(PCM_TIMING); return;
        }
        STORE(report[PC_CTS],us>1000500 ? 148352 : 148500);
        if (occupied()) { stop(PCM_IN_USE); return; }
        state(PCM_READY);
    } else if (s==PCM_WAIT_SLOT) {
        if (t>deadline || !linked() || (rd(CTL)&(ENABLE|BUSY))) {
            /* Only the slot enable was changed. Do not touch the live RAM. */
            wr(CFG,rd(CFG)|slot);
            owned=0;
            stop(PCM_TIMEOUT);
        } else if (!(rd(STATUS)&SLOT)) configure();
    } else if (s==PCM_STARTING) {
        if (!linked()) { stop(PCM_LINK); return; }
        if (rd(STATUS)&SLOT) {
            wr(CTL,STEREO|ENABLE);
            snapshot();
            poll=t+1000;
            progress=LOAD(tail);
            deadline=t+250000;
            state(PCM_PLAYING);
        } else if (t>deadline) stop(PCM_TIMEOUT);
    } else if (s==PCM_PLAYING) {
        if (t>=poll) {
            poll=t+1000;
            /* A live stream may run indefinitely. A stuck MAI FIFO must
             * release the engine even if a producer still has queued data. */
            if (t>deadline) { stop(PCM_TIMEOUT); return; }
            if (!linked()) { stop(PCM_LINK); return; }
            unsigned consumed=LOAD(tail);
            if (consumed!=progress) {
                progress=consumed;
                deadline=t+250000;
            }
        }
        unsigned v=rd(CTL);
        if (v&ERR) {
            STORE(report[PC_XRUN],v);
            stop(PCM_FIFO);
        } else if (!(v&FULL)) feed();
    } else if (s==PCM_STOPPING) {
        if (!(rd(STATUS)&SLOT) && !(rd(CTL)&BUSY)) {
            wr(CTL,CLEAR|ERR);
            for (unsigned i=0;i<9;i++) { wr(settings[i],saved[i]); wr(RAM+4*i,info[i]); }
            wr(CTL,ctl);
            if (slot) wr(CFG,rd(CFG)|slot);
            owned=0;
            snapshot();
            STORE(report[PC_RESTORED],1);
            state(LOAD(report[PC_REASON]) ? PCM_FAULT : PCM_IDLE);
        } else if (t>deadline) { reason(PCM_TIMEOUT); state(PCM_FAULT); }
    }
}
#endif
