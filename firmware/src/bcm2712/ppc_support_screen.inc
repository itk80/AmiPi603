/*
    AmiPi603 on the Pi 5: log rings, the diagnostics screen and the picture of the guest on HDMI.
    Part of support_bcm2712.c, which includes it; apart from it so that Emu68's own file stays close to Emu68's.

    This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0. If a copy of the MPL was not
    distributed with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#if PPC_BOARD
/* Record faults in RAM even when a fault occurs inside the UART lock.
 * Core 2 drains this buffer outside the exception path. */
#define LOG_SIZE 4096
static uint8_t log_ring[LOG_SIZE];
static volatile uint32_t log_total;
static void mon_put(char c);   /* monitor port log, defined after the mailbox call */
#include "bcm2712_fan.h"       /* temperature for the monitor port */
#include "../raspi/ppc_diagnostics_impl.h"
#if PI5_CONSOLE_MAC
#include "ppc_console.h"
#include "fault_text.h"
static struct ConsoleRing console_ring;
uint8_t pi5_console_tail[CON_BYTES];
#endif
#if PI5_DIAG_HDMI
#include "ppc_screen.h"
static struct Pi5Screen screen;
static uint8_t screen_busy;
#if PI5_RTG
/* Core 0 owns the surface while a guest mode is active. The logger and
 * the sampler never wait for it, UART and SWD continue independently. */
#include "ppc_rtg.h"
static struct Pi5Scanout scanout;
static int rtg_owned;
int pi5_rtg_ready(void) { return screen.base != 0; }

/* Read-only physical framebuffer information from the validated mailbox reply. */
uint32_t pi5_rtg_info(unsigned offset)
{
    if (!screen.base) return 0;
    switch (offset) {
        case 0x54: return (screen.width << 16) | screen.height;
        case 0x58: return screen.bytes * 8;
        case 0x5c: return screen.pitch;
        default: return 0;
    }
}

void pi5_rtg_stop(void)
{
    if (!rtg_owned) return;
    rtg_owned = 0;
    scanout.width = 0;
    screen.col = 0;
    screen.row = 2;
    __atomic_clear(&screen_busy, __ATOMIC_RELEASE);
}

/* A rectangle of the guest's picture for another painter on this core (the finished pictures of the user host's
 * GPU): the scanout leaves it alone from now on. Gives where its first pixel is in the HDMI surface and the
 * surface's pitch, 0 if the guest's picture is not shown one to one in 32 bits. */
void pi5_rtg_hole_off(void);
volatile uint8_t *pi5_rtg_hole(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t *pitch)
{
    if (!rtg_owned || screen.bytes != 4 || !scanout.width || scanout.cols != scanout.width ||
        scanout.rows != scanout.height || !w || !h || x > scanout.width || w > scanout.width - x ||
        y > scanout.height || h > scanout.height - y) return 0;
    if (scanout.whole) pi5_rtg_hole_off();
    if (!scanout.width) return 0;
#if PI5_SCAN_DELTA
    if (scanout.hole_w && (scanout.hole_x != x || scanout.hole_y != y || scanout.hole_w != w || scanout.hole_h != h))
        scanout.cached_rows = 0;    /* the place moved: where it was is painted again from the guest's memory */
#endif
    scanout.hole_x = x;
    scanout.hole_y = y;
    scanout.hole_w = w;
    scanout.hole_h = h;
    scanout.hole_offset = scanout.offset;
    *pitch = screen.pitch;
    return screen.base + (scanout.top + y) * screen.pitch + (scanout.left + x) * 4;
}

/* The whole surface for a picture of w by h in its middle, black around it: the guest's picture is not painted
   until the place is given back or the guest shows another screen. The surface's size: width << 16 | height. */
unsigned pi5_rtg_size(void)
{
    return rtg_owned && screen.bytes == 4 && scanout.width ? screen.width << 16 | screen.height : 0;
}

volatile uint8_t *pi5_rtg_whole(unsigned w, unsigned h, uint32_t *pitch)
{
    if (!pi5_rtg_size() || !w || !h || w > screen.width || h > screen.height) return 0;
    if (!scanout.whole || scanout.hole_w != w || scanout.hole_h != h) {
        for (unsigned y = 0; y < screen.height; ++y) {
            volatile uint32_t *p = (volatile uint32_t *)(screen.base + y * screen.pitch);
            for (unsigned x = 0; x < screen.width; ++x) p[x] = 0;
        }
    }
    scanout.whole = 1;
    scanout.hole_x = scanout.hole_y = 0;
    scanout.hole_w = w;
    scanout.hole_h = h;
    scanout.hole_offset = scanout.offset;
    *pitch = screen.pitch;
    return screen.base + (screen.height - h) / 2 * screen.pitch + (screen.width - w) / 2 * 4;
}

void pi5_rtg_hole_off(void)
{
    if (!scanout.hole_w) return;
    scanout.hole_w = 0;
    if (scanout.whole) scanout.width = 0;   /* fitted and cleared again at the next refresh */
    scanout.whole = 0;
#if PI5_SCAN_DELTA
    scanout.cached_rows = 0;    /* every row is painted again from the guest's memory */
#endif
}

#if PI5_RTG_PROFILE || PI5_SCAN_AB
/* A single writer on core 0. Published samples remain immutable until reboot. */
static unsigned scan_times[256], scan_count, scan_warm;
#if PI5_SCAN_AB
static unsigned scan_pixels[256];
#endif
unsigned pi5_scan_query(unsigned index)
{
    unsigned n = __atomic_load_n(&scan_count, __ATOMIC_ACQUIRE);
    if (index == 256) return n;
    if (index == 257) return bcm2712_cntfrq();
#if PI5_SCAN_AB
    if (index >= 512 && index - 512 < n) return scan_pixels[index - 512];
#endif
    return index < n ? scan_times[index] : 0;
}
#endif

#if PI5_WATCH_HOST
static unsigned watch_frames;
#endif
void pi5_rtg_frame(const struct Pi5View *v, uint8_t *const *pages)
{
    if (!screen.base || !pi5_view_valid(v)) return;
    if (!rtg_owned) {
        if (__atomic_test_and_set(&screen_busy, __ATOMIC_ACQUIRE)) return;
        rtg_owned = 1;
    }
#if PI5_RTG_PROFILE || PI5_SCAN_AB
    unsigned n = __atomic_load_n(&scan_count, __ATOMIC_RELAXED);
    int sample = n < 256 && v->depth == 16 && v->width == 1920 && v->height == 1080 &&
                 v->pitch == 3840 && !(v->offset & 1) && screen.bytes == 4 &&
                 screen.width == 1920 && screen.height == 1080 && scan_warm++ >= 120;
    /* Four ABBA cycles of sixteen frames per block. */
#if PI5_SCAN_AB
    scanout.baseline = sample && ((n & 63) < 16 || (n & 63) >= 48);
#else
    scanout.reference = sample && ((n & 63) < 16 || (n & 63) >= 48);
#endif
    uint64_t start = sample ? bcm2712_cntpct() : 0;
#endif
    pi5_present(&scanout, &screen, v, pages);
#if PI5_WATCH_HOST
    __atomic_fetch_add(&watch_frames,1,__ATOMIC_RELAXED);
#if PI5_BLACKBOX
    bb_beat();
#endif
#endif
#if PI5_RTG_PROFILE || PI5_SCAN_AB
    if (sample) {
        scan_times[n] = bcm2712_cntpct() - start;
#if PI5_SCAN_AB
        scan_pixels[n] = scanout.written;
#endif
        __atomic_store_n(&scan_count, n + 1, __ATOMIC_RELEASE);
    }
#endif
#if PI5_USB_CYCLE
    extern uint32_t pi5_usb_trace(unsigned);
    extern uint32_t pi5_usb_read_report(void);
    extern uint32_t pi5_usb_status(unsigned, unsigned);
    char usb[100];
    char *tail = diagHex(usb, "USB cycle=", pi5_usb_trace(0), 8);
    tail = diagHex(tail, " step=", pi5_usb_trace(1), 2);
    tail = diagHex(tail, " poll=", pi5_usb_trace(2), 8);
    tail = diagHex(tail, " read=", pi5_usb_read_report(), 8);
    tail = diagHex(tail, " media=", pi5_usb_status(0,4), 2);
    *tail = 0;
    pi5_status_line(&screen, 0, usb);
    tail = diagHex(usb, "USB cmd=", pi5_usb_status(0,1), 8);
    tail = diagHex(tail, " error=", pi5_usb_status(0,3), 8);
    tail = diagHex(tail, " PPC=", __atomic_load_n(&ppc_heartbeat.pc, __ATOMIC_RELAXED), 8);
    tail = diagHex(tail, " fault=", ppcHostFaults(), 2);
    *tail = 0;
    pi5_status_line(&screen, 1, usb);
#if PI5_SCAN_DELTA
    scanout.overlay_rows = 20 * screen.scale;
#endif
#endif
#if PI5_ETH
    /* Transient status on the physical monitor only, inside the repainted area. */
    extern void pi5_eth_status(char line[96], char detail[96]);
    static uint64_t first;
    uint64_t now = bcm2712_cntpct();
    if (!first) first = now;
    uint64_t elapsed = (now - first) / bcm2712_cntfrq();
    if (elapsed < 20
#if PI5_ETH_DIAG
        || elapsed < 180 || elapsed % 60 < 8
#endif
    ) {
        char line[96], detail[96];
        pi5_eth_status(line, detail);
        struct Pi5Screen strip = screen;
        strip.base += scanout.top * screen.pitch + scanout.left * screen.bytes;
        if (scanout.cols < 80 * 8 * strip.scale) strip.scale = 1;
        strip.cols = scanout.cols / (8 * strip.scale);
        if (scanout.rows >= 20 * strip.scale) {
            pi5_status_line(&strip, 0, line);
            pi5_status_line(&strip, 1, detail);
#if PI5_SCAN_DELTA
            scanout.overlay_rows = 20 * strip.scale;
#endif
        }
    }
#endif
}
#endif

/* CPU 2 updates only the two reserved rows. Never wait for a log lock. */
static void pi5_screen_sample(void)
{
    if (!screen.base) return;
    extern void SDState(uint32_t *out);
    extern void BPPCState(uint32_t *out);
    static unsigned sample;
    uint32_t sd[2], board[8];
    SDState(sd);
    BPPCState(board);
    char line[116];
    char *end = diagHex(line, "AmiPi603  Pi5  sample=", ++sample, 4);
    end = diagHex(end, "  PPC-PC=", __atomic_load_n(&ppc_heartbeat.pc, __ATOMIC_RELAXED), 8);
    end = diagHex(end, "  run=", board[2], 1);
    end = diagHex(end, "  pause=", board[3], 1);
    end = diagHex(end, "  fault=", ppcHostFaults(), 2);
    *end = 0;
    pi5_status_line(&screen, 0, line);
    end = diagHex(line, "SD requests=", sd[0], 8);
    end = diagHex(end, "  LBA=", sd[1], 8);
    end = diagHex(end, "  MapROM=", board[6] >> 24, 1);
    end = diagHex(end, "  halt68k=", board[6] >> 16, 1);
    end = diagHex(end, "  reset=", board[4], 4);
    {
        /* FPGA link: load result (0 flashed, 1 skipped, 8/9 not done), first handshake (5032 = Pi 5 gateware), timeouts */
        extern void PI5BusDiag(uint32_t *out);
        uint32_t bus[3];
        PI5BusDiag(bus);
        end = diagHex(end, "  FPGA=", bus[0], 1);
        end = diagHex(end, " sig=", bus[1] >> 16, 4);
        end = diagHex(end, " st=", bus[1] & 0xffff, 4);
        end = diagHex(end, " err=", bus[2], 4);
    }
    *end = 0;
    pi5_status_line(&screen, 1, line);
}
#endif
#endif

#if PPC_BOARD && PI5_PCM
#include "pi5_pcm.h"
/* Set while the housekeeper core waits for the monitor's mailbox answers: HDMI audio is fed meanwhile */
static volatile uint8_t mbox_feed_pcm;
#define MBOX_WAIT() do { if (mbox_feed_pcm) pi5PcmService(); bcm2712_udelay(1); } while (0)   /* keeps the timeouts */
#else
#define MBOX_WAIT() bcm2712_udelay(1)
#endif
