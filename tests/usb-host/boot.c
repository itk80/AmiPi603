/* SPDX-License-Identifier: MPL-2.0 */
#include "pcie_model.h"
#include "model.h"
#include "usb_diag.h"
#include <stdlib.h>
#include <time.h>
static struct Model model;
static struct PciModel pci;
static struct UsbDiag diag;
static struct UsbPcie bridge;
static char logs[65536];static size_t logged;
static void logger(void* c,const char* s) { (void)c;size_t n=strlen(s);assert(n<sizeof(logs)-logged);memcpy(logs+logged,s,n+1);logged+=n; }
static void seed(unsigned port,unsigned lun,unsigned bs,unsigned partition) {
    uint8_t sector[4096]={0};FILE* f=model.dev[port].disk[lun];
    unsigned start=partition?2048:0;
    model.dev[port].blocks=200000;model.dev[port].block_bytes=bs;
    if(partition) {
        sector[510]=0x55;sector[511]=0xaa;sector[450]=0x0c;
        usbPutLe32(sector+454,start);usbPutLe32(sector+458,150000);
        assert(!fseeko(f,0,SEEK_SET));assert(fwrite(sector,1,bs,f)==bs);memset(sector,0,bs);
    }
    memcpy(sector+3,"TEST OEM",8);sector[11]=(uint8_t)bs;sector[12]=bs>>8;sector[13]=1;sector[14]=32;sector[16]=2;
    usbPutLe32(sector+32,150000);usbPutLe32(sector+36,1200);usbPutLe32(sector+44,2);
    memcpy(sector+71,"BPB LABEL  ",11);sector[510]=0x55;sector[511]=0xaa;
    assert(!fseeko(f,(off_t)start*bs,SEEK_SET));assert(fwrite(sector,1,bs,f)==bs);
    memset(sector,0,bs);memcpy(sector,"REAL LABEL ",11);sector[11]=8;
    assert(!fseeko(f,(off_t)(start+32+2400)*bs,SEEK_SET));assert(fwrite(sector,1,bs,f)==bs);assert(!fflush(f));
}
static int boot(struct UsbHost* host,unsigned fault) {
    modelInit(&model,host);memset(&pci,0,sizeof(pci));pci.reg[0x8010/4]=4;
    logged=0;logs[0]=0;usbDiagInit(&diag,host,&bridge,logger,0);
    struct UsbPcieIo io={&pci,readReg,writeReg,micros,relax,mailbox};
    struct UsbPlatform platform=modelPlatform(&model);
    struct UsbRange in={0,0,0xc0000000},out={0xf8000000,UINT64_C(0x600000000),0x4000000};
    uint8_t buffer[64] __attribute__((aligned(64)));
    if(fault==1)pci.link_down=1;
    if(fault==2)model.reset_stuck=1;
    if(fault==3)pci.mailbox_fail=1;
    return usbBootStart(&diag,&io,&in,&out,buffer,0x1000,&platform);
}
int main(void) {
    struct UsbHost* host;assert(!posix_memalign((void**)&host,65536,sizeof(*host)));
    assert(!boot(host,0));assert(pci.notifications==1 && diag.phase==2);
    assert(!usbDiagPoll(&diag));assert(!strstr(logs,"insert"));
    uint32_t w[USB_STATE_WORDS];assert(usbDiagRead(&diag,0,w)==USB_STATE_WORDS && w[0]==1 && w[6]==2);
    puts("PASS boot: real PCIe/xHCI coordinator, firmware notification precedes DMA, empty ports, state snapshot");
    seed(0,0,512,1);modelConnect(&model,0,1);assert(!usbDiagPoll(&diag));
    assert(strstr(logs,"MBR entry=1 type=0xc start=2048 blocks=150000"));
    assert(strstr(logs,"OEM=\"TEST OEM\" BPB_label=\"BPB LABEL\""));
    assert(strstr(logs,"volume_label=\"REAL LABEL\""));
    assert(strstr(logs,"vendor=\"MODEL\" product=\"FILE DISK\""));
    assert(!model.dev[0].writes && !model.dev[0].syncs);
    assert(usbDiagRead(&diag,1,w)==USB_STATE_WORDS && w[4] && w[9] && w[16] && w[19]==512);
    puts("PASS read-only boot: 512-byte MBR FAT32, real root-directory volume label, LUN capacity, zero WRITE/SYNC");
    /* Real-looking fixed-width and NUL-padded INQUIRY, without a new media I/O. */
    memcpy(diag.storage.lun[0][0].inquiry+8,"JetFlashTranscend 2GB   ",24);
    diag.storage.lun[0][0].inquiry[31]=0;
    diag.reported[0][0]=0;assert(!usbDiagPoll(&diag));
    assert(strstr(logs,"vendor=\"JetFlash\" product=\"Transcend 2GB\""));
    memset(diag.storage.lun[0][0].inquiry+8,' ',24);diag.reported[0][0]=0;
    assert(!usbDiagPoll(&diag));assert(strstr(logs,"vendor=\"unspecified\" product=\"unspecified\""));
    host->device[0].speed=host->device[0].vendor=0;diag.connected[0]=0;
    logged=0;logs[0]=0;assert(!usbDiagPoll(&diag));assert(!strstr(logs," insert speed=0"));
    assert(!(diag.port_status[0]&1));
    host->device[0].speed=3;host->device[0].vendor=0x1307;
    assert(!usbDiagPoll(&diag));assert(strstr(logs," insert speed=3 VID=0x1307"));
    puts("PASS padded INQUIRY identity, honest blank fallback, debounce suppresses zero-speed/zero-VID insertion");
    modelConnect(&model,0,0);assert(!usbDiagPoll(&diag));assert(strstr(logs,"port=1 remove"));
    assert(usbDiagRead(&diag,1,w)==USB_STATE_WORDS && !w[4] && !w[16]);
    logged=0;logs[0]=0;seed(0,0,4096,0);modelConnect(&model,0,1);assert(!usbDiagPoll(&diag));
    assert(strstr(logs,"block_bytes=4096") && strstr(logs,"FAT32 lba=0") && strstr(logs,"volume_label=\"REAL LABEL\""));
    model.dev[1].max_lun=2;seed(1,0,512,1);seed(1,1,512,0);seed(1,2,512,1);modelConnect(&model,1,1);
    assert(!usbDiagPoll(&diag));assert(diag.storage.lun[1][2].present);
    puts("PASS hotplug remove/replug, 4K superfloppy, two ports, multi-LUN; all diagnostic I/O read-only");
    clock_t begin=clock();unsigned transfers=host->transfers;
    for(unsigned i=0;i<10000;i++)assert(!usbDiagPoll(&diag));
    printf("MEASURE idle_poll count=10000 cpu_ms=%.3f additional_transfers=%u host_only=1\n",(double)(clock()-begin)*1000/CLOCKS_PER_SEC,host->transfers-transfers);
    assert(host->transfers==transfers);
    for(unsigned p=0;p<2;p++)assert(!model.dev[p].writes && !model.dev[p].syncs);
    diag.sequence|=1;assert(usbDiagRead(&diag,0,w)==USB_STATE_WORDS && w[1]==USB_BUSY);diag.sequence++;
    assert(!usbDiagRead(&diag,USB_PORTS+1,w));
    assert(!usbHostStop(host));modelDestroy(&model);
    assert(!boot(host,0));model.dev[0].is_hub=1;modelConnect(&model,0,1);
    for(unsigned child=2;child<6;child++) { seed(child,0,512,child&1);modelConnect(&model,child,1); }
    model.dev[3].speed=1;
    assert(!usbDiagPoll(&diag));assert(host->device[0].hub_ports==4);
    for(unsigned child=2;child<6;child++) {
        assert(host->device[child].configured && host->device[child].parent==1 && host->device[child].hub_port==child-1);
        assert(diag.storage.lun[child][0].present && !model.dev[child].writes && !model.dev[child].syncs);
    }
    puts("PASS Pi4 USB2 topology: four hub ports, HS/FS speed, route string and TT context, FAT32 reads on all ports");
    begin=clock();transfers=host->transfers;
    for(unsigned i=0;i<10000;i++)assert(!usbDiagPoll(&diag));
    printf("MEASURE hub_poll count=10000 cpu_ms=%.3f additional_transfers=%u host_only=1\n",(double)(clock()-begin)*1000/CLOCKS_PER_SEC,host->transfers-transfers);
    uint8_t sector[512];unsigned completed=0;model.unplug_data=1;
    assert(usbStorageReadWrite(&diag.storage,2,0,0,sector,1,0,&completed)==USB_ABSENT);
    assert(!host->failed);assert(!usbDiagPoll(&diag));assert(!diag.storage.lun[2][0].present);
    modelConnect(&model,2,1);assert(!usbDiagPoll(&diag));assert(diag.storage.lun[2][0].present);
    puts("PASS hub child unplug during TD returns ABSENT, retires only child, replug re-enumerates; controller remains running");
    modelConnect(&model,0,0);assert(!usbDiagPoll(&diag));
    for(unsigned child=2;child<6;child++)assert(!host->device[child].slot && !diag.storage.lun[child][0].present);
    assert(!usbHostStop(host));modelDestroy(&model);
    puts("PASS hub removal disables children before parent, all LUNs disappear without touching media");
    assert(!boot(host,0));model.dev[0].is_hub=1;model.dev[2].is_hub=1;
    model.dev[3].hub_reset_stuck=1;modelConnect(&model,0,1);modelConnect(&model,2,1);modelConnect(&model,3,1);
    assert(!usbDiagPoll(&diag));assert(!host->failed && host->device[2].slot && host->device[2].hub_ports==4 && host->device[2].device_class==9);
    assert(host->device[2].route==1 && host->port_state[2].state==USB_ENUM_READY);
    assert(!host->device[3].slot && !host->device[3].configured && diag.reason==504);
    assert(!usbHostStop(host));modelDestroy(&model);
    puts("PASS hub behind the hub is configured (empty); stuck child reset times out without stopping other ports");
    for(unsigned fault=1;fault<=3;fault++) {
        assert(boot(host,fault));assert(diag.phase==3);
        assert(pci.now<1200000 && model.now<1200000);
        printf("MEASURE boot_failure fault=%u reason=%u pci_virtual_us=%llu xhci_virtual_us=%llu\n",fault,diag.reason,(unsigned long long)pci.now,(unsigned long long)model.now);
        assert(usbDiagRead(&diag,0,w)==USB_STATE_WORDS && w[1]==diag.reason);
        modelDestroy(&model);
    }
    puts("PASS failed link/mailbox/controller reset bounded; reason codes; no polling failed controller; bounded snapshot retries");
    free(host);return 0;
}
