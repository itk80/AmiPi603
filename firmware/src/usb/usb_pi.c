/* SPDX-License-Identifier: MPL-2.0 */
#include "config.h"
#if PPC_BOARD && PPC_USB
#include "usb_dt.h"
#include "usb_diag.h"
#include "usb_mailbox.h"
#include "usb_worker.h"
#include "usb_port.h"
#include "usb_input.h"
extern void* PPCMMUHostAddress(uint32_t,int);
static struct UsbPort guest_port;
#ifndef USB_WAIT_US
#define USB_WAIT_US 3000 /* longest stay in a read of WAIT: one 64 KiB batch at USB 2.0 speed */
#endif
uint32_t USBPort(uint32_t off,int size,int write,uint32_t value) {
    if(!write && size==4 && (off&255)==UP_WAIT*4) {
        /* WAIT: spin here (no lock) until the batch leaves QUEUED/RUNNING, so the guest
           need not sleep until the next VBlank for every small FAT read (A1200: ~250 KB/s). */
        uint64_t c,f;asm volatile("mrs %0, CNTPCT_EL0":"=r"(c));asm volatile("mrs %0, CNTFRQ_EL0":"=r"(f));
        uint64_t end=c+f/1000000*USB_WAIT_US;unsigned s;
        do {s=__atomic_load_n(&guest_port.state,__ATOMIC_ACQUIRE);asm volatile("mrs %0, CNTPCT_EL0":"=r"(c));}
        while((s==UP_QUEUED || s==UP_RUNNING) && c<end);
    }
    return usbPortAccess(&guest_port,off,size,write,value);
}
#include "../raspi/mailbox_lock.h"
#include "mmu.h"
#include "A64.h"
/* No support.h: its fixed emulator registers are not this worker's ABI. */
void arm_flush_cache(uintptr_t,uint32_t);
void arm_dcache_invalidate(uintptr_t,uint32_t);
int SDWorkerStep(void);
void SDWorkerReady(int);
void SDWorkerNudge(void);
void RCLogPut(char);
extern uint32_t* FBReq;
/* Peripheral window as mapped by the fork (support_rpi.c uses the same address for the mailbox). */
void kprintf(const char *format, ...);
#define USB_PERIPHERAL_BASE 0xf2000000UL
#define USB_ROOT_VA UINT64_C(0xffffff8200000000)
#define USB_XHCI_VA (USB_ROOT_VA+0x10000)
#define USB_LINEAR UINT64_C(0xffffff9000000000)
/* Dedicated low-RAM gap, outside the board's RAM, relocated 2 MiB hole,
 * and FBReq page. Neither TLSF (relocated kernel) nor guest RAM owns this gap.
 * Validate against live DT RAM, reservations, and every CPU mapping before use. */
#define USB_ARENA_PA ((uint64_t)BPPC_RAM_SIZE+0x01200000u)
#define USB_ARENA_BYTES 0x200000u
_Static_assert(sizeof(struct UsbHost)<=USB_ARENA_BYTES,"USB DMA arena overflow");
static struct UsbDiag diag;
static struct UsbDt dt;
static struct UsbPcie pcie;
static unsigned ready,available;
static uint64_t next_poll;
static struct UsbWork work;
static uint64_t micros(void* unused) {
    (void)unused;uint64_t t,f;
    __asm__ volatile("mrs %0,CNTPCT_EL0; mrs %1,CNTFRQ_EL0":"=r"(t),"=r"(f));
    return f>=1000000?t/(f/1000000):0;
}
static void sdService(void* unused) { (void)unused;if(SDWorkerStep())SDWorkerNudge(); }
static void service(void* unused) {
    (void)unused;usbWorkYield(&work,0,micros,sdService);
    __asm__ volatile("yield" ::: "memory");
}
static uint32_t little(uint32_t v) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap32(v);
#else
    return v;
#endif
}
static uint32_t readAt(uintptr_t a) {
    uint32_t v=little(*(volatile uint32_t*)a);__asm__ volatile("dmb oshld" ::: "memory");return v;
}
static void writeAt(uintptr_t a,uint32_t v) {
    __asm__ volatile("dmb oshst" ::: "memory");*(volatile uint32_t*)a=little(v);__asm__ volatile("dsb sy" ::: "memory");
}
static uint32_t pciRead(void* c,unsigned r) { service(c);return readAt(USB_ROOT_VA+r); }
static void pciWrite(void* c,unsigned r,uint32_t v) { service(c);writeAt(USB_ROOT_VA+r,v); }
static uint32_t hostRead(void* c,uint32_t r) { service(c);return readAt(USB_XHCI_VA+r); }
static void hostWrite(void* c,uint32_t r,uint32_t v) { service(c);writeAt(USB_XHCI_VA+r,v); }
static void cache(void* c,void* ptr,size_t n,int invalidate) {
    __asm__ volatile("" ::: "memory");
    while(n) { unsigned chunk=n>4096?4096:(unsigned)n;
        if(invalidate)arm_dcache_invalidate((uintptr_t)ptr,chunk);else arm_flush_cache((uintptr_t)ptr,chunk);
        ptr=(uint8_t*)ptr+chunk;n-=chunk;service(c);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static void publish(void* c,void* p,size_t n) { cache(c,p,n,0); }
static void acquire(void* c,void* p,size_t n) { cache(c,p,n,1); }
static uint64_t dma(void* c,const void* ptr,size_t n) {
    (void)c;uintptr_t v=(uintptr_t)ptr;uint64_t first=USB_LINEAR+USB_ARENA_PA,bus=0;
    if(v<first || v-first>=USB_ARENA_BYTES || !n || n>USB_ARENA_BYTES-(v-first))return 0;
    if(usbDmaTranslate(&dt.inbound,USB_ARENA_PA+v-first,n,&bus))return 0;
    return bus;
}
static uint32_t mbRead(void* c,unsigned r) { service(c);return readAt(USB_PERIPHERAL_BASE+0xb880+r); }
static void mbWrite(void* c,unsigned r,uint32_t v) { service(c);writeAt(USB_PERIPHERAL_BASE+0xb880+r,v); }
static int mbLock(void* c) { (void)c;return rpiMailboxTryAcquire(); }
static void mbUnlock(void* c) { (void)c;rpiMailboxRelease(); }
static int mailbox(void* c,void* b,unsigned bytes,uint64_t physical) {
    (void)c;if(bytes!=28)return USB_RANGE;
    struct UsbMailboxIo io={0,mbLock,mbUnlock,mbRead,mbWrite,publish,acquire,micros,service};
    /* SDInit fetched its clock before USBArm; SDWorkerStep does no mailbox I/O. */
    return usbMailboxExchange(&io,b,physical);
}
static void logLine(void* c,const char* s) {
    (void)c;while(*s) { RCLogPut(*s++);service(0); }
}
static int map(uint64_t physical,uint64_t va,unsigned bytes) {
    if((physical&4095) || (va&4095))return USB_RANGE;
    for(unsigned i=0;i<bytes;i+=4096) {
        uintptr_t old=mmu_virt2phys(va+i);
        if(old!=UINTPTR_MAX && old!=physical+i)return USB_RANGE;
        if(old==UINTPTR_MAX) mmu_map(physical+i,va+i,4096,MMU_ACCESS|MMU_ATTR_DEVICE,0);
        if(mmu_virt2phys(va+i)!=physical+i)return USB_RANGE;
    } return USB_OK;
}
void USBArm(void) {
    usbDiagInit(&diag,0,&pcie,logLine,0);diag.phase=1;diag.reason=700;
#if !defined(PISTORM_ANY_MODEL) || PISTORM_BRIDGE
    diag.reason=701;
#else
    int r=usbDtParse(dt_find_node("/"),&dt);
    if(r){
        diag.reason=100+(unsigned)r;
        /* Live DT as Emu68 left it (start_rpi64 clamps the PCIe window): what the parser read before giving up. */
        kprintf("[USB] DT: regs=%08x%08x+%x out bus=%08x%08x cpu=%08x%08x size=%08x%08x in bus=%08x%08x cpu=%08x%08x size=%08x%08x\n",
            (unsigned)(dt.registers>>32),(unsigned)dt.registers,(unsigned)dt.register_bytes,
            (unsigned)(dt.outbound.bus>>32),(unsigned)dt.outbound.bus,(unsigned)(dt.outbound.cpu>>32),(unsigned)dt.outbound.cpu,
            (unsigned)(dt.outbound.size>>32),(unsigned)dt.outbound.size,
            (unsigned)(dt.inbound.bus>>32),(unsigned)dt.inbound.bus,(unsigned)(dt.inbound.cpu>>32),(unsigned)dt.inbound.cpu,
            (unsigned)(dt.inbound.size>>32),(unsigned)dt.inbound.size);
    }
    else {
        uint64_t bus=0,mb=mmu_virt2phys((uintptr_t)FBReq+512);
        r=usbDtRamAvailable(dt_find_node("/"),USB_ARENA_PA,USB_ARENA_BYTES);
        if(!r)r=usbDtReserved(dt_fdt_base(),(size_t)dt_total_size(),USB_ARENA_PA,USB_ARENA_BYTES);
        uintptr_t fdt_pa=mmu_virt2phys((uintptr_t)dt_fdt_base());
        uint64_t fdt_bytes=(uint64_t)dt_total_size();
        if(fdt_pa==UINTPTR_MAX || (fdt_pa<=USB_ARENA_PA?USB_ARENA_PA-fdt_pa<fdt_bytes:fdt_pa-USB_ARENA_PA<USB_ARENA_BYTES))r=USB_RANGE;
        if(!r)r=usbDmaTranslate(&dt.inbound,USB_ARENA_PA,USB_ARENA_BYTES,&bus);
        if(!bus || (bus&65535) || mb>0x40000000-64 || (mb&63) ||
           mmu_virt2phys((uintptr_t)FBReq+575)!=mb+63)r=USB_RANGE;
        for(unsigned i=0;!r && i<USB_ARENA_BYTES;i+=4096)
            if(mmu_virt2phys(USB_LINEAR+USB_ARENA_PA+i)!=USB_ARENA_PA+i)r=USB_RANGE;
        /* The DT may carry Emu68's virtual address for the controller (map_peripheral_ranges); use the physical. */
        uint64_t regs_pa=dt.registers;
        if(regs_pa!=0xfd500000){ uintptr_t v=mmu_virt2phys((uintptr_t)dt.registers); regs_pa=v==UINTPTR_MAX?0:v; }
        if(!r && regs_pa!=0xfd500000)r=USB_UNSUPPORTED;
        if(!r)r=map(regs_pa,USB_ROOT_VA,65536);
        if(!r)r=map(dt.outbound.cpu,USB_XHCI_VA,65536);
        if(r)diag.reason=200+(unsigned)r;
        else {
            diag.host=(struct UsbHost*)(USB_LINEAR+USB_ARENA_PA);diag.reason=0;
            diag.mapping[0]=(uint32_t)(USB_ARENA_PA>>32);diag.mapping[1]=(uint32_t)USB_ARENA_PA;
            diag.mapping[2]=(uint32_t)(bus>>32);diag.mapping[3]=(uint32_t)bus;diag.mapping[4]=USB_ARENA_BYTES;
            diag.mapping[5]=(uint32_t)(dt.inbound.bus>>32);diag.mapping[6]=(uint32_t)dt.inbound.bus;
            diag.mapping[7]=(uint32_t)(dt.inbound.size>>32);diag.mapping[8]=(uint32_t)dt.inbound.size;
        }
    }
#endif
    usbDiagSnapshot(&diag);__atomic_store_n(&ready,1,__ATOMIC_RELEASE);
}
#if PPC_USB_DWC2
#include "usb_dwc2.h"
#define USB_OTG_VA (USB_ROOT_VA+0x20000)
static uint32_t otgRead(void* c,uint32_t r) { service(c);return readAt(USB_OTG_VA+r); }
static void otgWrite(void* c,uint32_t r,uint32_t v) { service(c);writeAt(USB_OTG_VA+r,v); }
static uint64_t otgDma(void* c,const void* ptr,size_t n) {
    (void)c;uintptr_t v=(uintptr_t)ptr;uint64_t first=USB_LINEAR+USB_ARENA_PA;
    if(v<first || v-first>=USB_ARENA_BYTES || !n || n>USB_ARENA_BYTES-(v-first))return 0;
    return UINT64_C(0xc0000000)+USB_ARENA_PA+(v-first); /* dma-ranges of /soc on BCM2711 */
}
/* Compute Module 4: no VL805 behind PCIe. The USB socket of the carrier is the DWC2 of the SoC (0xfe980000),
 * in a power domain the firmware leaves off (SET_POWER_STATE, device 3, on and wait).
 * Limit: only when the device tree has the PCIe node (the arena checks hang on it) and its link stays down. */
static int otgStart(void) {
    uint32_t mbox_property(uint32_t,uint32_t,uint32_t);
    if(!diag.host || map(0xfe980000,USB_OTG_VA,4096))return USB_RANGE;
    unsigned power=mbox_property(0x00028001,3,3)&1;
    struct UsbPlatform io={0,otgRead,otgWrite,otgDma,publish,acquire,micros,service,0x1000};
    int r=usbDwc2Init(diag.host,&io);
    kprintf("[USB] no xHCI behind PCIe: DWC2 power=%u start=%d id=%08x\n",power,r,readAt(USB_OTG_VA+0x40));
    if(r)return r;
    usbStorageInit(&diag.storage,diag.host);diag.host_initialized=1;diag.phase=2;diag.reason=0;
    return USB_OK;
}
#endif
void USBUnavailable(void) { __atomic_store_n(&available,2,__ATOMIC_RELEASE); }
unsigned USBState(unsigned page,uint32_t* words) {
    unsigned a=__atomic_load_n(&available,__ATOMIC_ACQUIRE);
    if(!__atomic_load_n(&ready,__ATOMIC_ACQUIRE) || a==2) {
        usbZero(words,USB_STATE_WORDS*4);words[0]=1;words[1]=a==2?701:700;return USB_STATE_WORDS;
    }
    return usbDiagRead(&diag,page,words);
}
void USBWorker(void) {
    SDWorkerReady(1);__atomic_store_n(&available,1,__ATOMIC_RELEASE);work.last=micros(0);
    while(!__atomic_load_n(&ready,__ATOMIC_ACQUIRE))service(0);
    if(!diag.reason) {
        logLine(0,"[USB] boot worker=1 SD-priority diagnostic-probe-read-only\n");
        struct UsbPcieIo io={0,pciRead,pciWrite,micros,service,mailbox};
        uint8_t* b=(uint8_t*)FBReq+512;usbZero(b,64);
        struct UsbPlatform platform={0,hostRead,hostWrite,dma,publish,acquire,micros,service,65536};
        (void)usbBootStart(&diag,&io,&dt.inbound,&dt.outbound,b,mmu_virt2phys((uintptr_t)b),&platform);
#if PPC_USB_DWC2
        if(diag.phase==3 && diag.reason/100==3)(void)otgStart();
#endif
        if(diag.phase==3 && diag.reason/100==4) {
            /* xHCI start refused the controller: show what its capability registers say. */
            uint32_t cap=readAt(USB_XHCI_VA),op=cap&255;
            kprintf("[USB] xHCI cap=%08x hcs1=%08x hcs2=%08x hcs3=%08x hcc=%08x dboff=%08x rtsoff=%08x pagesize=%08x usbsts=%08x\n",
                cap,readAt(USB_XHCI_VA+4),readAt(USB_XHCI_VA+8),readAt(USB_XHCI_VA+12),readAt(USB_XHCI_VA+16),
                readAt(USB_XHCI_VA+0x14),readAt(USB_XHCI_VA+0x18),readAt(USB_XHCI_VA+op+8),readAt(USB_XHCI_VA+op+4));
        }
    } else diag.phase=3;
    if(diag.phase==3)logLine(0,"[USB] disabled after boot error; use usb state for reason\n");
    usbPortInit(&guest_port,&diag.storage,PPCMMUHostAddress,
        dt_find_property(dt_find_node("/emu68"),"usb-read-only")!=0);
    diag.guest_enabled=1;diag.guest_read_only=guest_port.read_only;
    usbDiagSnapshot(&diag);
#if PPC_NET_CORE1
    { extern volatile uint8_t rc_net_core1; rc_net_core1=PPC_NET_CORE1==1; } /* 2: diagnostic, both cores serve */
    logLine(0,"[NET] cable and remote control served by core 1\n");
#endif
    for(;;) {
#if PPC_NET_CORE1
        extern volatile uint32_t rc_core1_stage;
        rc_core1_stage=1;
        { extern void NetWiredService(void); NetWiredService(); }
        rc_core1_stage=2;
#endif
        service(0);uint64_t now=micros(0);
        { static uint64_t input; if(diag.phase==2 && now>=input) { input=now+1000;usbInputPoll(diag.host,0);usbInputFlow(now); } }
#if PPC_NET_CORE1
        rc_core1_stage=3;
#endif
        if(diag.phase==2 && now>=next_poll) { (void)usbDiagPoll(&diag);usbPortPublish(&guest_port);diag.guest_units=guest_port.next_unit;diag.yields=work.checks;diag.max_gap=work.max_gap;usbDiagSnapshot(&diag);next_poll=micros(0)+10000; }
#if PPC_NET_CORE1
        rc_core1_stage=4;
#endif
        usbPortStep(&guest_port);
    }
}
#endif
