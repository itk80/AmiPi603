/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    WiFi of the Raspberry Pi (BCM43455 on the first SDHCI controller) on the ARM side of the emulator.
    The bus and the chip are handled by the code of WiFiPi.device in upstream/; this file is what that code had
    AmigaOS for: memory, console, pins, clock and power of the chip, the firmware files.

    The firmware of the chip (cyfmac43455-sdio.bin, its .clm_blob and brcmfmac43455-sdio.txt) is built into the image
    only for development builds with WIFI_FIRMWARE_DIR. Release builds use the validated
    AP603WF1 container supplied by the user after the 1 MiB ROM in the initramfs.
*/

#include <stdint.h>
#include <stdarg.h>
#include "support.h"
#include "tlsf.h"
#include "devicetree.h"
#define WIFI_HAVE_LE
#include "wifipi.h"
#include "firmware_container.h"

uint32_t mbox_property(uint32_t tag, uint32_t a, uint32_t b);
extern void *tlsf;

void *wifi_alloc(ULONG size, int clear)
{
    uint8_t *p = tlsf_malloc(tlsf, size);
    if (p && clear)
        for (ULONG i = 0; i < size; i++) p[i] = 0;
    return p;
}

void wifi_free(void *p) { tlsf_free(tlsf, p); }

void _NewList(APTR list) { NewMinList(list); }

/* The subset of RawDoFmt the upstream code uses: %[0][width][l]d/u/x/s/c, 32-bit arguments */
void wifi_bug(const char *format, const ULONG *args)
{
    for (const char *f = format; *f; f++)
    {
        int zero = 0, width = 0;

        if (*f != '%') { kprintf("%c", *f); continue; }
        f++;
        if (*f == '0') { zero = 1; f++; }
        while (*f >= '0' && *f <= '9') width = width * 10 + *f++ - '0';
        if (*f == 'l') f++;
        if (*f == 's')
            /* strings of the image only; their addresses share the upper half with this function */
            kprintf("%s", (const char *)(((uintptr_t)&wifi_bug & 0xffffffff00000000ULL) | *args++));
        else if (*f == 'c')
            kprintf("%c", *args++);
        else if (*f == 'x' || *f == 'X') {
            char buf[9]; int n = 0; ULONG v = *args++;
            do { buf[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
            for (int i = n; i < width; i++) kprintf("%c", zero ? '0' : ' ');
            while (n) kprintf("%c", buf[--n]);
        }
        else if (*f == 'd' || *f == 'u') {
            char buf[11]; int n = 0; ULONG v = *args++;
            if (*f == 'd' && (LONG)v < 0) { kprintf("-"); v = -v; }
            do { buf[n++] = '0' + v % 10; v /= 10; } while (v);
            for (int i = n; i < width; i++) kprintf("%c", zero ? '0' : ' ');
            while (n) kprintf("%c", buf[--n]);
        }
        else
            kprintf("%c", *f);
    }
}

#ifdef WIFI_FIRMWARE_DIR
#define BLOB(name, file) asm(".section .rodata\n.balign 8\n.global " #name "\n" #name ":\n.incbin \"" WIFI_FIRMWARE_DIR "/" file \
                             "\"\n.global " #name "_end\n" #name "_end:\n.previous\n"); extern const uint8_t name[], name##_end[]
BLOB(wifi_fw_bin, "cyfmac43455-sdio.bin");
BLOB(wifi_fw_clm, "cyfmac43455-sdio.clm_blob");
BLOB(wifi_fw_txt, "brcmfmac43455-sdio.txt");
#endif

/* Firmware, regulatory data and the settings of the board (NVRAM text turned into the form the chip wants) */
BOOL LoadFirmware(struct Chip *chip)
{
#ifdef WIFI_FIRMWARE_DIR
    const uint8_t *fw_bin = wifi_fw_bin, *fw_clm = wifi_fw_clm, *fw_txt = wifi_fw_txt;
    const ULONG bin_size = wifi_fw_bin_end - wifi_fw_bin;
    const ULONG clm_size = wifi_fw_clm_end - wifi_fw_clm;
    const ULONG size = wifi_fw_txt_end - wifi_fw_txt;
#else
    const struct WiFiFirmwareFiles *files = WiFiFirmwareGet();
    if (!files) {
        kprintf("[WiFi] firmware missing\n");
        return FALSE;
    }
    const uint8_t *fw_bin = files->file[0].data, *fw_clm = files->file[1].data, *fw_txt = files->file[2].data;
    const ULONG bin_size = files->file[0].size, clm_size = files->file[1].size, size = files->file[2].size;
#endif
    uint8_t *nv = wifi_alloc(size + 16, 1);
    ULONG src = 0, dst = 0, words;

    if (chip->c_ChipID != 0x4345 || !nv) {
        kprintf("[WiFi] no firmware for chip %04x in this image\n", chip->c_ChipID);
        return FALSE;
    }
    chip->c_FirmwareBase = (APTR)fw_bin;
    chip->c_FirmwareSize = bin_size;
    chip->c_CLMBase = (APTR)fw_clm;
    chip->c_CLMSize = clm_size;

    /* Lines "name=value" separated by zeros, no comments and blank lines; then the number of words and its complement */
    while (src < size)
    {
        while (src < size && (fw_txt[src] == ' ' || fw_txt[src] == '\t' || fw_txt[src] == '\n' || fw_txt[src] == '\r')) src++;
        if (src >= size) break;
        if (fw_txt[src] == '#') { while (src < size && fw_txt[src] != '\n') src++; continue; }
        while (src < size && fw_txt[src] != '\n' && fw_txt[src] != '\r') nv[dst++] = fw_txt[src++];
        while (dst && nv[dst - 1] == ' ') dst--;
        nv[dst++] = 0;
    }
    nv[dst++] = 0;
    while (dst & 3) nv[dst++] = 0;
    words = dst / 4;
    words = (words & 0xffff) | (~words << 16);
    nv[dst++] = words; nv[dst++] = words >> 8; nv[dst++] = words >> 16; nv[dst++] = words >> 24;
    chip->c_ConfigBase = nv;
    chip->c_ConfigSize = dst;
    return TRUE;
}

static struct WiFiBase base;

/* Pins, clock and power of the chip, then the bus and the chip itself. The SDIO state, or NULL */
struct SDIO *WiFiStart(void)
{
    const uintptr_t gpio = 0xf2200000;
    uint32_t tmp;

    if (base.w_SDIO)
        return base.w_SDIO;

#ifndef WIFI_FIRMWARE_DIR
    if (!WiFiFirmwareGet()) {
        static int reported;
        if (!reported) { kprintf("[WiFi] firmware missing\n"); reported = 1; }
        return NULL;
    }
#endif
#ifdef BCM2712
    base.w_SDIOBase = (APTR)0xf7100000UL;       /* SDIO2 in the Main-AXI window, see start_bcm2712.c */
#else
    base.w_SDIOBase = (APTR)0xf2300000UL;
#endif
    base.w_GPIOBase = (APTR)gpio;

#ifdef BCM2712
    /* The pins and WL_ON were set at boot (start_bcm2712.c). The controller is the one of the SD card: a fixed 200 MHz
       source, the card detect input forced for a soldered chip, the SD pin timing (sdhci-brcmstb.c of Linux). */
    const uintptr_t cfg = 0xf7100400;
    (void)tmp;
    wr32le(cfg + 0x00, (rd32le(cfg + 0x00) & ~(1u << 30)) | (1u << 31));
    wr32le(cfg + 0x44, (rd32le(cfg + 0x44) & ~3u) | 2);
    base.w_SDIOClock = 200000000;
#else
    tmp = rd32le(gpio + 0x0c);
    wr32le(gpio + 0x0c, (tmp & 0xfff) | 0x3ffff000);            /* GPIO 34..39: ALT3, the SDIO lines of the chip */
    tmp = rd32le(gpio + 0xec);
    wr32le(gpio + 0xec, (tmp & 0xffff000f) | 0x00005540);       /* pull-ups on the command and data lines */

    mbox_property(0x00038001, 1, 1);                            /* clock of the controller on */
    base.w_SDIOClock = mbox_property(0x00030002, 1, 0);
    mbox_property(0x00038041, 128 + 1, 0);                      /* WL_ON of the chip: off and on */
    mbox_property(0x00038041, 128 + 1, 1);
#endif
    kprintf("[WiFi] controller clock %d Hz\n", base.w_SDIOClock);

    struct SDIO *sdio = sdio_init(&base);
    if (!sdio) {
        kprintf("[WiFi] no SDIO device\n");
        return NULL;
    }
    if (!chip_init(sdio)) {
        kprintf("[WiFi] the chip did not start\n");
        return NULL;
    }
    base.w_SDIO = sdio;
    return sdio;
}

/* A DHCP discover from the station with this address, into f (1514 bytes). The length of the frame */
uint32_t NetDHCPDiscover(uint8_t *f, const uint8_t *mac)
{
    const uint32_t n = 14 + 20 + 8 + 240 + 4;
    uint32_t sum = 0;

    for (uint32_t i = 0; i < 1514; i++) f[i] = 0;
    for (int i = 0; i < 6; i++) { f[i] = 0xff; f[6 + i] = mac[i]; f[14 + 28 + 28 + i] = mac[i]; }
    f[12] = 0x08;                                                   /* IPv4, UDP 68 -> 67, broadcast */
    f[14] = 0x45; f[14 + 2] = (n - 14) >> 8; f[14 + 3] = n - 14; f[14 + 8] = 64; f[14 + 9] = 17;
    for (int i = 0; i < 4; i++) f[14 + 16 + i] = 0xff;
    for (int i = 0; i < 20; i += 2) sum += (f[14 + i] << 8) | f[15 + i];
    sum = ~((sum & 0xffff) + (sum >> 16));
    f[14 + 10] = sum >> 8; f[14 + 11] = sum;
    f[34 + 1] = 68; f[34 + 3] = 67; f[34 + 4] = (n - 34) >> 8; f[34 + 5] = n - 34;
    f[42] = 1; f[43] = 1; f[44] = 6;                                /* BOOTREQUEST, Ethernet */
    f[46] = 0x41; f[47] = 0x50; f[48] = 0x50; f[49] = 0x43;         /* transaction id */
    f[42 + 10] = 0x80;                                              /* answer by broadcast */
    f[42 + 236] = 99; f[42 + 237] = 130; f[42 + 238] = 83; f[42 + 239] = 99;
    f[42 + 240] = 53; f[42 + 241] = 1; f[42 + 242] = 1; f[42 + 243] = 255;    /* DHCPDISCOVER */
    return n;
}

/* 1 if the frame is the answer of a DHCP server to that discover; what it offers goes to the console */
int NetDHCPOffer(const uint8_t *f, uint32_t n)
{
    if (n < 42 + 240 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 17 || f[34 + 1] != 67 || f[34 + 3] != 68 ||
        f[46] != 0x41 || f[49] != 0x43)
        return 0;
    kprintf("[NET] DHCP offer: address %d.%d.%d.%d from server %d.%d.%d.%d\n", f[58], f[59], f[60], f[61],
            f[26], f[27], f[28], f[29]);
    return 1;
}

int WiFiControlInit(struct SDIO *sdio);
int WiFiScan(struct SDIO *sdio);
int WiFiJoin(struct SDIO *sdio, const char *ssid, const char *psk);
int WiFiPoll(struct SDIO *sdio);
int WiFiSend(struct SDIO *sdio, const uint8_t *data, uint32_t length);
uint32_t WiFiReceive(uint8_t *data);
extern uint8_t wifi_mac[6];

/* Device-tree strings include their terminator. Do not silently downgrade an invalid PSK to open. */
static int config_string(const of_property_t *p, unsigned min, unsigned max)
{
    if (!p || p->op_length < min + 1 || p->op_length > max + 1) { return 0; }
    const char *s = p->op_value;
    for (unsigned i = 0; i + 1 < p->op_length; i++) { if (!s[i]) { return 0; } }
    return s[p->op_length - 1] == 0;
}

int WiFiJoinConfig(struct SDIO *sdio)
{
    of_node_t *e = dt_find_node("/emu68");
    of_property_t *ssid = dt_find_property(e, "wifi-ssid"), *psk = dt_find_property(e, "wifi-psk");
    if (!config_string(ssid, 1, 32) || (psk && !config_string(psk, 8, 63))) {
        kprintf("[WiFi] invalid/missing wifi_ssid or wifi_psk in boot config\n");
        return -1;
    }
    return WiFiJoin(sdio, ssid->op_value, psk ? psk->op_value : NULL);
}

/* /emu68/wifi-selftest: bring the chip up at boot, say what it is and which networks it sees */
void WiFiSelfTest(void)
{
    struct SDIO *sdio = WiFiStart();

    if (!sdio || !sdio->s_Chip) {
        kprintf("[WiFi] selftest FAIL\n");
        return;
    }
    kprintf("[WiFi] chip %04x rev %d, RAM %08x + %d bytes, firmware %s\n", sdio->s_Chip->c_ChipID,
            sdio->s_Chip->c_ChipREV, sdio->s_Chip->c_RAMBase, sdio->s_Chip->c_RAMSize,
            sdio->s_Chip->c_FirmwareBase ? "loaded" : "not loaded");
    if (WiFiControlInit(sdio)) {
        kprintf("[WiFi] selftest FAIL: the firmware does not answer\n");
        return;
    }
    if (WiFiScan(sdio)) {
        kprintf("[WiFi] selftest FAIL: scan\n");
        return;
    }

    /* With a network name in the device tree: join it and ask its DHCP server for an address, as a proof of frames
       going both ways. The name and the passphrase are not printed. */
    of_node_t *e = dt_find_node("/emu68");
    of_property_t *ssid = dt_find_property(e, "wifi-ssid");

    if (!ssid) {
        kprintf("[WiFi] selftest PASS (no network name given, not joining)\n");
        return;
    }
    if (WiFiJoinConfig(sdio)) {
        kprintf("[WiFi] selftest FAIL: join\n");
        return;
    }

    static uint8_t f[1514];
    uint32_t n;
    uint64_t t0, t, freq;

    WiFiSend(sdio, f, NetDHCPDiscover(f, wifi_mac));
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
    do {
        WiFiPoll(sdio);
        while ((n = WiFiReceive(f)))
            if (NetDHCPOffer(f, n)) {
                kprintf("[WiFi] selftest PASS\n");
                return;
            }
        asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t));
    } while (t - t0 < 8 * freq);
    kprintf("[WiFi] selftest FAIL: joined, but no answer from a DHCP server in 8 s\n");
}

#ifndef BCM2712
/* /emu68/eth-selftest: bring the Ethernet of the Pi up at boot and ask the DHCP server of the network for an address */
void EthSelfTest(void)
{
    int GenetStart(void);
    int GenetLink(void);
    int GenetSend(const uint8_t *data, uint32_t length);
    uint32_t GenetReceive(uint8_t *data);
    extern uint8_t genet_mac[6];
    static uint8_t f[1514];
    uint64_t t0, t, freq;
    uint32_t n, frames = 0;

    if (GenetStart()) {
        kprintf("[ETH] selftest FAIL: no controller\n");
        return;
    }
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
    do asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t)); while (!GenetLink() && t - t0 < 8 * freq);
    if (!GenetLink()) {
        kprintf("[ETH] selftest FAIL: no link in 8 s\n");
        return;
    }
    for (int attempt = 0; attempt < 3; attempt++)
    {
        if (GenetSend(f, NetDHCPDiscover(f, genet_mac))) {
            kprintf("[ETH] selftest FAIL: the controller did not send the frame\n");
            return;
        }
        asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
        do {
            while ((n = GenetReceive(f))) {
                frames++;
                if (NetDHCPOffer(f, n)) {
                    kprintf("[ETH] selftest PASS (%d frames received)\n", frames);
                    return;
                }
            }
            asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t));
        } while (t - t0 < 3 * freq);
    }
    kprintf("[ETH] selftest FAIL: no answer from a DHCP server (%d frames received)\n", frames);
}
#endif
