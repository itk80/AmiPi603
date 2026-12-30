/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Remote control of the machine the emulator runs in, for tests without a person at the Amiga: a small service on
    the Ethernet of the Pi, answering UDP datagrams sent to port 6868 of its address: the one the DHCP server of the
    network gives it (/emu68/rc, overlay parameter rc) or a fixed one (/emu68/rc-ip, rc_ip=a.b.c.d). It shares the cable with the guest: frames for this address and port stay here, everything else
    goes on to the network port of the guest (boards/wifi_port.c).

    A request is one datagram, its first byte the command. The answer: the same byte, the length of the data
    (2 bytes, big-endian), the data:

        'P'                     the service is there: "AmigaPPC RC 1", zero, 1 if the guest uses the cable
        'L' offset(4)           console of the emulator: bytes written so far (4), offset of what follows (4), up to
                                960 bytes of it (answers stay below 1024 bytes: the nc of macOS cuts longer datagrams)
        'S'                     state: PC and SR of the 68k, number of bus accesses, address of the last one, the 16 last
                                addresses in no particular order (20 x 4 bytes)
        'B'                     Blizzard PPC model: board registers, control words and context of the PPC (12 x 4 bytes)
        'G' step(1)             V3D experiment on housekeeper: 0=all, 1=ident, 2=mmu, 3=clear, 4=triangle, 5=depth/gouraud, 6=texture, 7=blend/formats, 8=benchmark; one status byte
        'O' action(1)           HDMI0 tone: 0=off, 1=on, 2=state, 3=takeover; 75 big-endian words, version 2
        'D'                     Blizzard PPC model: the PPC core prints its state on the console
        'Q'                     self-test only: stop serving

    No authentication: meant for the network at home.
    UDP and ARP by hand, no IP fragments, no stack. A real one (lwIP) when something needs TCP.
*/

#include "config.h"
#include "ppc_diagnostics.h"
#if PPC_BOARD
#include "hdmi_audio.h"
#include "paula_hdmi.h"
#if PPC_USB
#include "../usb/usb_diag.h"
#endif
#endif
#include <stdint.h>
#include "support.h"
#include "devicetree.h"
#include "M68k.h"
#if PPC_BOARD && PPC_V3D
#include "v3d.h"
#endif

#define PORT        6868
#define LOG_SIZE    65536

int GenetStart(void);
int GenetLink(void);
int GenetSend(const uint8_t *data, uint32_t length);
uint32_t GenetReceive(uint8_t *data);
void WiFiInject(const uint8_t *data, uint32_t length);
extern uint8_t genet_mac[6];

static uint8_t log_ring[LOG_SIZE];
static volatile uint32_t log_total;
static uint8_t ip[4], enabled, frame[1514];
static volatile uint8_t busy;
#if PPC_NET_CORE1
volatile uint8_t rc_net_core1;          /* set by the worker of core 1: it serves the cable from now on */
static uint8_t deferred[1514];          /* one request waiting for core 2 */
static volatile uint32_t deferred_n;
static volatile uint64_t core1_seen;    /* timer value of the latest turn of core 1 */
volatile uint32_t rc_core1_stage;       /* where the loop of core 1 is: 1 cable, 2 SD, 3 USB poll, 4 USB port; 11.. inside the cable service */
#define C1(n) do { if (this_core() == 1) rc_core1_stage = (n); } while (0)
static unsigned this_core(void) { uint64_t v; asm volatile("mrs %0, MPIDR_EL1" : "=r"(v)); return v & 255; }
#endif
uint32_t rc_frames, rc_arp, rc_requests, rc_send_errors, rc_quit;     /* what the service has seen, for its self-test */
volatile uint8_t net_wired_link;        /* the cable is in */
static uint8_t serving;                 /* PPC_NET_ALWAYS: the cable is looked at although nobody asked for it */
volatile uint8_t net_wired_guest;       /* the guest uses the cable: frames which are not ours go to it */

/* Every character of the console of the emulator passes here */
void ScreenLogPut(uint8_t c);

#if PPC_WATCHDOG
/* A watchdog restart does not write the data caches out: push the end of the log to memory after every line */
static inline __attribute__((always_inline, target("general-regs-only"))) void log_to_memory(uint32_t end)
{
    for (uint32_t i = 0; i < 512; i += 64)
        asm volatile("dc cvac, %0" :: "r"(&log_ring[(end - i) % LOG_SIZE]));
    asm volatile("dc cvac, %0" :: "r"(&log_total));
}
#endif

void RCLogPut(char c)
{
    const uint32_t at = __atomic_fetch_add(&log_total, 1, __ATOMIC_RELAXED);
    log_ring[at % LOG_SIZE] = c;
#if PPC_WATCHDOG == 1
    if (c == '\n') log_to_memory(at);
#endif
    ScreenLogPut(c);
}

#include "ppc_diagnostics_impl.h"

#if PPC_WATCHDOG
/*
    What the run before left behind. RCSalvage() is called before the kernel is moved to the top of memory:
    the copy of the previous run is still there (same image, same place), unless power was lost.
    stage: the step of the housekeeper loop in progress; turns: loops it has done.
*/
#define RC_WATCH_MAGIC 0x57444f47
struct RCWatch { uint32_t magic, stage, turns; } rc_watch;
uintptr_t mmu_virt2phys(uintptr_t addr);

/* Called by the PPC core a few times a second: the housekeeper that stopped cannot write its own state out */
__attribute__((target("general-regs-only"))) void RCWatchToMemory(void)
{
    asm volatile("dc cvac, %0" :: "r"(&rc_watch));
    asm volatile("dc cvac, %0" :: "r"(&ppc_heartbeat));
    asm volatile("dc cvac, %0" :: "r"(&ppc_host_fault_mask));
}

/* The end of the log of the run before, kept for the monitor port of the guest (the old copy is overwritten soon) */
static uint8_t last_log[16384];
static uint32_t last_n;

#if PPC_WATCHDOG == 6 || PPC_WATCHDOG == 7
/* Twice a second, from the housekeeper: what was logged since the last call goes from the caches to memory, where
   a watchdog restart leaves it for the next run */
void RCLogFlush(void)
{
    static uint32_t done;
    const uint32_t total = log_total;
    uint32_t from = total - done > 8192 ? total - 8192 : done;

    for (from &= ~63u; from < total; from += 64)
        asm volatile("dc cvac, %0" :: "r"(&log_ring[from % LOG_SIZE]));
    asm volatile("dc cvac, %0" :: "r"(&log_ring[(total - 1) % LOG_SIZE]));
    asm volatile("dc cvac, %0" :: "r"(&log_total));
    asm volatile("dc cvac, %0" :: "r"(&rc_watch));
    asm volatile("dc cvac, %0" :: "r"(&ppc_heartbeat));
    asm volatile("dc cvac, %0" :: "r"(&ppc_host_fault_mask));
    done = total;
}

#if PPC_NET_CORE1
/* Diagnostic, from the housekeeper twice a second: while core 1 (SD, USB, cable) is silent, its stage, the cable lock,
   the SD counters and the PPC go to the log every 2 s. After 20 s the watchdog is no longer fed (see ps_protocol.c),
   so the board restarts and the next run keeps the end of this log. */
void SDState(uint32_t *out);
int RCCore1Stuck(void)
{
    static uint64_t said;
    uint64_t t, freq;
    const uint64_t seen = __atomic_load_n(&core1_seen, __ATOMIC_ACQUIRE);

    if (!rc_net_core1 || !seen)
        return 0;
    asm volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(t), "=r"(freq));
    const int64_t quiet = (int64_t)(t - seen);
    if (quiet < 2 * (int64_t)freq)
        return 0;
    if (t - said >= 2 * freq) {
        uint32_t sd[2];
        SDState(sd);
        said = t;
        kprintf("[HANG] core 1 silent %d s at stage %d, cable lock %d, SD %d commands last sector %d, PPC PC=%08x MSR=%08x\n",
                (int)(quiet / (int64_t)freq), rc_core1_stage, busy, sd[0], sd[1], ppc_heartbeat.pc, ppc_heartbeat.msr);
    }
    return quiet > 20 * (int64_t)freq;
}
#endif
#endif

void RCSalvage(intptr_t delta)
{
#define OLD(object) ((const typeof(object) *)(delta + (intptr_t)mmu_virt2phys((uintptr_t)&(object))))
    const struct RCWatch *w = OLD(rc_watch);
    if (w->magic != RC_WATCH_MAGIC) {
        kprintf("[LAST] no record of a previous run\n");
        return;
    }
    const uint32_t total = *OLD(log_total), n = total < 6000 ? total : 6000;
    const uint8_t *ring = (const uint8_t *)OLD(log_ring);
    const struct PPCHeartbeat *h = OLD(ppc_heartbeat);
    kprintf("[LAST] previous run: housekeeper stage %d turns %d, host faults %x, PPC last C turn PC=%08x MSR=%08x\n",
            w->stage, w->turns, *OLD(ppc_host_fault_mask), h->pc, h->msr);
    last_n = total < sizeof(last_log) ? total : sizeof(last_log);
    for (uint32_t i = 0; i < last_n; i++) {
        const uint8_t c = ring[(total - last_n + i) % LOG_SIZE];
        last_log[i] = c == '\n' || (c >= 32 && c < 127) ? c : '.';
    }
#if PPC_WATCHDOG == 6
    (void)n;
    kprintf("[LAST] the end of its log (%d of %d characters) is kept for the monitor port\n", last_n, total);
#else
    kprintf("[LAST] end of its log (%d of %d characters):\n", n, total);
    for (uint32_t i = total - n; i != total; i++) {
        const uint8_t c = ring[i % LOG_SIZE];
        RCLogPut(c == '\n' || (c >= 32 && c < 127) ? c : '.');
    }
    kprintf("\n[LAST] end of the previous log\n");
#endif
#undef OLD
}
#endif

static uint32_t sum16(const uint8_t *p, uint32_t n)
{
    uint32_t s = 0;
    for (uint32_t i = 0; i + 1 < n; i += 2) s += (p[i] << 8) | p[i + 1];
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return s;
}

/* Turn the request in frame[] into its answer with n bytes of payload and send it */
static void answer(uint32_t n)
{
    uint8_t *f = frame;
    uint32_t s;

    for (int i = 0; i < 6; i++) { f[i] = f[6 + i]; f[6 + i] = genet_mac[i]; }
    for (int i = 0; i < 4; i++) { f[30 + i] = f[26 + i]; f[26 + i] = ip[i]; }
    f[16] = (28 + n) >> 8; f[17] = 28 + n;
    f[20] = f[21] = 0;                                  /* not a fragment */
    f[22] = 64;
    f[24] = f[25] = 0;
    s = ~sum16(f + 14, 20);
    f[24] = s >> 8; f[25] = s;
    f[36] = f[34]; f[37] = f[35];                       /* back to the port it came from */
    f[34] = PORT >> 8; f[35] = PORT & 255;
    f[38] = (8 + n) >> 8; f[39] = 8 + n;
    f[40] = f[41] = 0;                                  /* no UDP checksum */
    if (GenetSend(f, 42 + n)) rc_send_errors++;
}

/* 1 if the frame was for the service */
static int request(uint8_t *f, uint32_t n)
{
    uint8_t *p = f + 42;

    if (n >= 42 && f[12] == 0x08 && f[13] == 0x06 && f[21] == 1 &&
        f[38] == ip[0] && f[39] == ip[1] && f[40] == ip[2] && f[41] == ip[3])
    {
        /* ARP: who has our address */
        for (int i = 0; i < 6; i++) { f[i] = f[6 + i]; f[32 + i] = f[22 + i]; f[6 + i] = f[22 + i] = genet_mac[i]; }
        for (int i = 0; i < 4; i++) { f[38 + i] = f[28 + i]; f[28 + i] = ip[i]; }
        f[21] = 2;
        rc_arp++;
        if (GenetSend(f, 42)) rc_send_errors++;
        return 1;
    }
    if (n < 43 || f[12] != 0x08 || f[13] != 0x00 || f[14] != 0x45 || f[23] != 17 || f[30] != ip[0] || f[31] != ip[1] ||
        f[32] != ip[2] || f[33] != ip[3] || ((f[36] << 8) | f[37]) != PORT)
        return 0;

#if PPC_NET_CORE1
    /* These touch what only the housekeeper core may: keep one for it, drop the rest (the client asks again) */
    if (rc_net_core1 && this_core() != 2 && !ppcHostFaults() &&
        (p[0] == 'J' || p[0] == 'O' || p[0] == 'G' || p[0] == 'T' || p[0] == 'Y' || p[0] == 'z')) {
        if (!__atomic_load_n(&deferred_n, __ATOMIC_ACQUIRE)) {
            for (uint32_t i = 0; i < n; i++) deferred[i] = f[i];
            __atomic_store_n(&deferred_n, n, __ATOMIC_RELEASE);
        }
        return 1;
    }
#endif
    rc_requests++;
    {
        /* the answer: command, length of what follows (2 bytes), data */
        uint8_t *d = p + 3;
        uint32_t k = 0;

#if PPC_BOARD
        // Avoid guest/bus/board locks after a host failure. G also refuses unprepared heap/MMU work.
        if (ppcHostFaults() && p[0] != 'P' && p[0] != 'L' && p[0] != 'F' && p[0] != 'G' && p[0] != 'U') {
            p[1] = p[2] = 0;
            answer(3);
            return 1;
        }
#endif
        switch (p[0])
        {
            case 'U': { /* Read-only worker snapshot, page 0=controller, 1..16=ports/devices. */
                unsigned udp_length = (f[38] << 8) | f[39];
                if (udp_length != 10 || n < 44 || p[1] > 16) break;
                uint32_t words[128] = {1, 255};
                unsigned count = 128;
#if PPC_BOARD && PPC_USB
                count = USBState(p[1], words);
#endif
                for (unsigned i = 0; i < count; i++) {
                    d[k++] = words[i] >> 24; d[k++] = words[i] >> 16;
                    d[k++] = words[i] >> 8; d[k++] = words[i];
                }
                break;
            }
            case 'P':
                for (const char *c = "AmigaPPC RC 1"; *c; c++) d[k++] = *c;
                d[k++] = 0;
                d[k++] = net_wired_guest;
                break;
            case 'L': {
                const uint32_t total = __atomic_load_n(&log_total, __ATOMIC_ACQUIRE);
                uint32_t offset = n >= 47 ? (p[1] << 24) | (p[2] << 16) | (p[3] << 8) | p[4] : 0;

                if (total > LOG_SIZE && offset < total - LOG_SIZE) offset = total - LOG_SIZE;
                d[0] = total >> 24; d[1] = total >> 16; d[2] = total >> 8; d[3] = total;
                d[4] = offset >> 24; d[5] = offset >> 16; d[6] = offset >> 8; d[7] = offset;
                for (k = 8; offset < total && k < 968; k++, offset++) d[k] = log_ring[offset % LOG_SIZE];
                break;
            }
            case 'S': {
                /* State of the 68k as its context has it (PC and SR are written back at the end of a block of
                   translated code) and of the bus: count of accesses, address of the last one */
                extern struct M68KState *__m68k_state;
                /* of the PiStorm protocol; weak here so that the variant without it links (and reports zeros) */
                extern volatile uint32_t rc_bus_count __attribute__((weak)), rc_bus_last __attribute__((weak)), rc_bus_ring[16] __attribute__((weak));
                if (!&rc_bus_count) break;
                uint32_t v[20] = { __m68k_state ? __m68k_state->PC : 0, __m68k_state ? __m68k_state->SR : 0,
                                   rc_bus_count, rc_bus_last };
                for (int i = 0; i < 16; i++) v[4 + i] = rc_bus_ring[i];
                for (int i = 0; i < 20; i++) { d[k++] = v[i] >> 24; d[k++] = v[i] >> 16; d[k++] = v[i] >> 8; d[k++] = v[i]; }
                break;
            }
#if PPC_BOARD
            case 'J': {
                uint32_t state[PAULA_STATE_WORDS] = {PAULA_STATE_VERSION, 255};
                if (n < 44 || f[38] != 0 || f[39] != 10 || p[1] > 6) {
                    state[1] = 2;
                } else {
#if PPC_PAULA_HDMI
                    paulaHdmiCommand(p[1], state);
#endif
                }
                for (unsigned i = 0; i < PAULA_STATE_WORDS; i++) {
                    d[k++] = state[i] >> 24; d[k++] = state[i] >> 16;
                    d[k++] = state[i] >> 8; d[k++] = state[i];
                }
                break;
            }
            case 'O': {
                uint32_t state[HDMI_AUDIO_STATE_WORDS] = {HDMI_AUDIO_STATE_VERSION, 255};
                // Reject missing/extra UDP arguments, including Ethernet padding.
                if (n < 44 || f[38] != 0 || f[39] != 10 || p[1] > 3) {
                    state[1] = 2;
                } else {
#if PPC_HDMI_AUDIO
                    hdmiAudioCommand(p[1], state);
#endif
                }
                for (unsigned i = 0; i < HDMI_AUDIO_STATE_WORDS; i++) {
                    d[k++] = state[i] >> 24; d[k++] = state[i] >> 16;
                    d[k++] = state[i] >> 8; d[k++] = state[i];
                }
                break;
            }
            case 'G': {
#if PPC_V3D
                // UDP length includes its 8-byte header; Ethernet padding is not a step argument.
                d[k++] = n >= 44 && f[38] == 0 && f[39] == 10 && p[1] <= 11 ? v3dExperiment(p[1]) : 2;
#else
                kprintf("[V3D] ERROR disabled; build with -DPPC_V3D=1\n");
                d[k++] = 255;
#endif
                break;
            }
            case 'B': {                     /* Blizzard PPC model: board registers, PPC control words, PPC context */
                void BPPCState(uint32_t *out);
                void PPCDebugState(uint32_t *out);
                void SDState(uint32_t *out);
                void mmu_pool_state(uint32_t *out);
                uint32_t v[16];
                BPPCState(v);
                PPCDebugState(v + 8);
                SDState(v + 12);
                mmu_pool_state(v + 14);
                for (int i = 0; i < 16; i++) { d[k++] = v[i] >> 24; d[k++] = v[i] >> 16; d[k++] = v[i] >> 8; d[k++] = v[i]; }
                break;
            }
#if PPC_PERF
            case 'H': {                     /* addresses of the latest sampled turns of the PPC main loop */
                extern uint32_t ppc_pc_ring[128];
                for (int i = 0; i < 128; i++) { const uint32_t v = ppc_pc_ring[i]; d[k++] = v >> 24; d[k++] = v >> 16; d[k++] = v >> 8; d[k++] = v; }
                break;
            }
#endif
#if PPC_BOARD
            case 'h': {                     /* samples of the guest's address: from which one (4 bytes); the answer is
                                               the number taken so far and up to 256 samples from there */
                extern uint32_t pc_sample_count(uint32_t from, uint8_t *out);
                k = pc_sample_count(((uint32_t)p[1] << 24) | (p[2] << 16) | (p[3] << 8) | p[4], d);
                break;
            }
#endif
#if PPC_BOARD && PPC_RTG_STAT
            case 'g': { void RTGBench(void); RTGBench(); break; }   /* diagnostic: memory speeds, to the log */
#endif
            case 'T': {                     /* temperature of the Pi (1/1000 C) and its throttling flags, from the firmware.
                                               Not serialised against other firmware requests: ask by hand, not in a loop
                                               while a card starts or the screen mode changes. */
                uint32_t mbox_property(uint32_t tag, uint32_t a, uint32_t b);
                uint32_t mbox_property_first(uint32_t tag);
                const uint32_t v[2] = { mbox_property(0x00030006, 0, 0), mbox_property_first(0x00030046) };
                for (int i = 0; i < 2; i++) { d[k++] = v[i] >> 24; d[k++] = v[i] >> 16; d[k++] = v[i] >> 8; d[k++] = v[i]; }
                break;
            }
#if PPC_BOARD
            case 'X': {                     /* screenshot from the video memory of the guest: row, column, count (2 bytes
                                               each), step (1 byte); see RTGShot() */
                uint32_t RTGShot(uint32_t y, uint32_t x, uint32_t count, uint32_t step, uint8_t *out, uint32_t max);
                if (n >= 50)
                    k = RTGShot((p[1] << 8) | p[2], (p[3] << 8) | p[4], (p[5] << 8) | p[6], p[7], d, 1021);   /* replies: 1024 bytes at most */
                break;
            }
#endif
            case 'M': {                     /* memory of the Amiga: address (4 bytes), length (2 bytes, up to 512) */
                uint8_t BPPCPeek(uint32_t a);
                const uint32_t at = (p[1] << 24) | (p[2] << 16) | (p[3] << 8) | p[4];
                uint32_t len = n >= 49 ? (p[5] << 8) | p[6] : 0;
                if (len > 512) len = 512;
                for (; k < len; k++) d[k] = BPPCPeek(at + k);
                break;
            }
            case 'I': {                     /* the 16 last interrupts of the 68k: PC and stack pointer they found */
                extern volatile uint32_t rc_pc_ring[32];
                for (int i = 0; i < 32; i++) { const uint32_t v = rc_pc_ring[i]; d[k++] = v >> 24; d[k++] = v >> 16; d[k++] = v >> 8; d[k++] = v; }
                break;
            }
            case 'A': {                     /* the first 64 accesses of the 68k outside its memory after a board reset */
                extern volatile uint32_t rc_acc[128];
                for (int i = 0; i < 128; i++) { const uint32_t v = rc_acc[i]; d[k++] = v >> 24; d[k++] = v >> 16; d[k++] = v >> 8; d[k++] = v; }
                break;
            }
            case 'K': {                     /* mouse for the PPC guest: dx, dy (2 bytes each, signed), left button (1 byte) */
                extern volatile int rc_mouse_x, rc_mouse_y, rc_mouse_button;
                if (n >= 48) {
                    rc_mouse_x += (int16_t)((p[1] << 8) | p[2]);
                    rc_mouse_y += (int16_t)((p[3] << 8) | p[4]);
                    rc_mouse_button = p[5];
                }
                d[k++] = rc_mouse_x >> 8; d[k++] = rc_mouse_x; d[k++] = rc_mouse_y >> 8; d[k++] = rc_mouse_y;   /* what is left */
                break;
            }
            case 'V': {                     /* memory of the PPC guest by effective address: address (4 bytes), length (2 bytes, up to 512) */
                uint32_t PPCBridgePeek(uint32_t ea);
                const uint32_t at = ((p[1] << 24) | (p[2] << 16) | (p[3] << 8) | p[4]) & ~3u;
                uint32_t len = n >= 49 ? (p[5] << 8) | p[6] : 0;
                if (len > 512) len = 512;
                for (; k < len; k += 4) { const uint32_t v = PPCBridgePeek(at + k); d[k] = v >> 24; d[k + 1] = v >> 16; d[k + 2] = v >> 8; d[k + 3] = v; }
                break;
            }
            case 'W': {                     /* write watch on memory of the PPC guest: effective address (4 bytes), 0 = off */
                extern volatile uint32_t ppc_watch_ea;
                void BPPCDump(void);
                if (n >= 47) {
                    ppc_watch_ea = (p[1] << 24) | (p[2] << 16) | (p[3] << 8) | p[4];
                    BPPCDump();             /* wakes the PPC core, which applies it */
                }
                break;
            }
#if PPC_PERF
            case 'Y': {                     /* memory speed of this ARM core, on the console */
                void BPPCMemBench(void);
                BPPCMemBench();
                break;
            }
#endif
            case 'D': {                     /* have the PPC core print its state on the console */
                void BPPCDump(void);
                BPPCDump();
                break;
            }
#endif
#if PPC_WATCHDOG
            case 'z':                       /* test of the watchdog: this core stops here for good */
                kprintf("[RC] watchdog test: housekeeper stops\n");
#if PPC_NET_CORE1
                deferred_n = 0;
                __atomic_clear(&busy, __ATOMIC_RELEASE);    /* core 1 keeps serving the console */
#endif
                for (;;) asm volatile("wfe");
#if PPC_NET_CORE1
            case 'Z':                       /* test of the core 1 check: core 1 stops here for good, holding the cable */
                kprintf("[RC] watchdog test: core %d stops with the cable lock held\n", this_core());
                for (;;) asm volatile("wfe");
#endif
#endif
            case 'Q':                       /* self-test: stop serving and go on with the boot */
                rc_quit = 1;
                break;
            default:
                return 1;
        }
        p[1] = k >> 8; p[2] = k;
        answer(3 + k);
    }
    return 1;
}

/*
    Address from the DHCP server of the network, when none was given: discover, then request what was offered.
    The lease is not renewed. fine for a test session; a timer when the service has to stay up for days.
*/
static uint8_t dhcp_state;              /* 0: not wanted, 1: discover sent, 2: request sent, 3: have an address */
static uint8_t dhcp_server[4];
static uint64_t dhcp_time;

static void dhcp_send(int type, const uint8_t *want)
{
    uint8_t *f = frame, *o;
    uint32_t n, s;

    for (uint32_t i = 0; i < 400; i++) f[i] = 0;
    for (int i = 0; i < 6; i++) { f[i] = 0xff; f[6 + i] = genet_mac[i]; f[14 + 28 + 28 + i] = genet_mac[i]; }
    f[12] = 0x08; f[14] = 0x45; f[22] = 64; f[23] = 17;
    for (int i = 0; i < 4; i++) f[30 + i] = 0xff;
    f[35] = 68; f[37] = 67;
    f[42] = 1; f[43] = 1; f[44] = 6;
    f[46] = 0x41; f[47] = 0x50; f[48] = 0x52; f[49] = 0x43;         /* transaction id */
    f[52] = 0x80;                                                   /* answer by broadcast */
    f[278] = 99; f[279] = 130; f[280] = 83; f[281] = 99;
    o = f + 282;
    *o++ = 53; *o++ = 1; *o++ = type;
    *o++ = 12; *o++ = 11; for (const char *c = "amigappc-rc"; *c; c++) *o++ = *c;
    if (want) {
        *o++ = 50; *o++ = 4; for (int i = 0; i < 4; i++) *o++ = want[i];
        *o++ = 54; *o++ = 4; for (int i = 0; i < 4; i++) *o++ = dhcp_server[i];
    }
    *o++ = 255;
    n = o - f; if (n < 342) n = 342;
    f[16] = (n - 14) >> 8; f[17] = n - 14;
    s = ~sum16(f + 14, 20);
    f[24] = s >> 8; f[25] = s;
    f[38] = (n - 34) >> 8; f[39] = n - 34;
    {
        static int shown;
        const int failed = GenetSend(f, n);
        if (shown < 4) {
            shown++;
            kprintf("[RC] DHCP %s sent%s\n", type == 1 ? "discover" : "request", failed ? ": the controller did not take it" : "");
        }
    }
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(dhcp_time));
}

/* 1 if the frame was an answer of a DHCP server to us */
static int dhcp_answer(const uint8_t *f, uint32_t n)
{
    int type = 0;

    if (!dhcp_state || dhcp_state == 3 || n < 286 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 17 || f[35] != 67 ||
        f[37] != 68 || f[46] != 0x41 || f[47] != 0x50 || f[48] != 0x52 || f[49] != 0x43)
        return 0;
    for (uint32_t i = 282; i + 1 < n && f[i] != 255; i += 2 + f[i + 1]) {
        if (f[i] == 53) type = f[i + 2];
        if (f[i] == 54 && dhcp_state == 1) for (int k = 0; k < 4; k++) dhcp_server[k] = f[i + 2 + k];
        if (f[i] == 0) i -= 1;
    }
    {
        static int shown;
        if (shown < 4) { shown++; kprintf("[RC] DHCP answer type %d\n", type); }
    }
    if (dhcp_state == 1 && type == 2) {
        uint8_t want[4];
        for (int k = 0; k < 4; k++) want[k] = f[58 + k];
        dhcp_state = 2;
        dhcp_send(3, want);
    }
    else if (dhcp_state == 2 && type == 5) {
        for (int k = 0; k < 4; k++) ip[k] = f[58 + k];
        dhcp_state = 3;
        enabled = 1;
        kprintf("[RC] remote control at %d.%d.%d.%d (from DHCP), UDP port %d\n", ip[0], ip[1], ip[2], ip[3], PORT);
    }
    else if (type == 6)
        dhcp_state = 1;                     /* refused: start over at the next tick */
    return 1;
}

#if PPC_BOARD
/*
    Where the guest is, a thousand times a second: the address the PPC loop last left for its heartbeat (and bit 0 set
    when the guest was in user mode), into a ring the remote console reads (command h). The cores that serve the
    cable take the samples, so the PPC core pays nothing.
*/
static uint32_t pc_samples[4096];
static volatile uint32_t pc_sample_n;

static void pc_sample(void)
{
    static uint64_t next;
    uint64_t now, freq;

    asm volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(now), "=r"(freq));
    if (now < next)
        return;
    next = now + freq / 1000;
    pc_samples[pc_sample_n & 4095] = (__atomic_load_n(&ppc_heartbeat.pc, __ATOMIC_RELAXED) & ~3u) |
                                     ((__atomic_load_n(&ppc_heartbeat.msr, __ATOMIC_RELAXED) >> 14) & 1);
    pc_sample_n++;
}
#endif

#if PPC_BOARD
uint32_t pc_sample_count(uint32_t from, uint8_t *out)
{
    const uint32_t total = pc_sample_n;
    uint32_t k = 0;

    if (total - from > 4096) from = total - 4096;      /* what the ring still holds */
    out[k++] = total >> 24; out[k++] = total >> 16; out[k++] = total >> 8; out[k++] = total;
    out[k++] = from >> 24; out[k++] = from >> 16; out[k++] = from >> 8; out[k++] = from;
    for (uint32_t i = 0; i < 256 && from != total; i++, from++) {
        const uint32_t v = pc_samples[from & 4095];
        out[k++] = v >> 24; out[k++] = v >> 16; out[k++] = v >> 8; out[k++] = v;
    }
    return k;
}
#endif

/* Often, from a core with time to spare: take the frames from the cable, keep ours, pass the rest to the guest */
void NetWiredService(void)
{
    static uint64_t next;
    uint64_t now;
    uint32_t n;

#if PPC_BOARD
    pc_sample();
#endif

    if (!enabled && !net_wired_guest && !dhcp_state && !serving)
        return;
#if PPC_NET_CORE1
    {
        uint64_t t, freq;
        asm volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(t), "=r"(freq));
        if (this_core() == 1) __atomic_store_n(&core1_seen, t, __ATOMIC_RELEASE);
        /* signed: core 1 may store a later time between the two reads here */
        else if (rc_net_core1 && this_core() == 2 && (int64_t)(t - __atomic_load_n(&core1_seen, __ATOMIC_ACQUIRE)) > (int64_t)freq) {
            /* core 1 has not come by for a second (long SD or USB operation, or it stopped): serve as before */
            static uint64_t said;
            if (t - said > freq) {
                said = t;                   /* once a second while it lasts */
                kprintf("[NET] core 1 silent for 1 s at stage %d, core 2 serves the cable meanwhile\n", rc_core1_stage);
#if USER_HOST
                {
                    extern volatile uint32_t ppc_io_mark, user_host_mark, user_host_stage;
                    kprintf("[NET] PPC access %08x, user host %08x stage %d\n", ppc_io_mark, user_host_mark, user_host_stage);
                }
#endif
            }
            goto serve;
        }
    }
    if (rc_net_core1 && this_core() == 2 && !ppcHostFaults()) {
        /* core 1 has the cable: only the requests it kept for this core */
        if ((n = __atomic_load_n(&deferred_n, __ATOMIC_ACQUIRE)) && !__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) {
            for (uint32_t i = 0; i < n; i++) frame[i] = deferred[i];
            request(frame, n);
            __atomic_store_n(&deferred_n, 0, __ATOMIC_RELEASE);
            __atomic_clear(&busy, __ATOMIC_RELEASE);
        }
        return;
    }
serve:
#endif
    if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE))
        return;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
#if PPC_NET_CORE1 == 2
    {
        /* diagnostic: which core gets to serve, said six times every 10 s */
        static uint32_t turns[4], said; static uint64_t since;
        uint64_t freq; asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
        turns[this_core() & 3]++;
        if (said < 6 && now - since > 10 * freq) {
            if (since) { said++; kprintf("[NET] turns by core: %d %d %d %d\n", turns[0], turns[1], turns[2], turns[3]); }
            since = now; turns[0] = turns[1] = turns[2] = turns[3] = 0;
        }
    }
#endif
#if PPC_PERF
    {
        /* How often the cable is looked at: said on the console six times, every 10 s, once the guest uses it */
        static uint64_t last, since, longest;
        static uint32_t calls;
        static uint8_t said;
        if (net_wired_guest && said < 6
#if PPC_BOARD
            && !ppcHostFaults()
#endif
        ) {
            uint64_t freq;
            asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
            if (last && now - last > longest) longest = now - last;
            last = now; calls++;
            if (now - since > 10 * freq) {
                kprintf("[NET] cable looked at %d times in 10 s, longest gap %d us, %d frames\n", calls, (uint32_t)(longest * 1000000 / freq), rc_frames);
                if (since) said++;
                since = now; calls = 0; longest = 0;
            }
        }
    }
#endif
    if (now >= next) {
        uint64_t freq;
        asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
        next = now + freq / 2;
#if PPC_NET_CORE1
        C1(11);
#endif
#if PPC_BOARD
        ppcDiagnosticPoll(now, freq);
#endif
#if PPC_IRQ_LAT
        {
            static uint8_t tick;
            struct PPCIrqLat *l = &ppc_irq_lat;
            if (!(++tick % 20)) {
                kprintf("[IRQ] <0.1ms %d(%d) <1 %d(%d) <5 %d(%d) <20 %d(%d) <50 %d(%d) more %d(%d), (n)=waited with EE clear; worst %d us PC=%08x ee=%d\n",
                        l->bucket[0], l->ee[0], l->bucket[1], l->ee[1], l->bucket[2], l->ee[2], l->bucket[3], l->ee[3],
                        l->bucket[4], l->ee[4], l->bucket[5], l->ee[5], l->worst, l->worst_pc, l->worst_ee);
                for (int i = 0; i < 6; i++) l->bucket[i] = l->ee[i] = 0;
                l->worst = 0;
                kprintf("[RTG] %d frames in 10 s, copy mean %d us, longest %d us\n", rtg_lat[0],
                        rtg_lat[0] ? rtg_lat[1] / rtg_lat[0] : 0, rtg_lat[2]);
                rtg_lat[0] = rtg_lat[1] = rtg_lat[2] = 0;
                kprintf("[MMU] in 10 s: %d operations %d ms, of them tlbie %d in %d ms (%d ns each)\n", mmu_lat[0], mmu_lat[1] / 54000,
                        mmu_lat[2], mmu_lat[3] / 54000, mmu_lat[2] ? (uint32_t)((uint64_t)mmu_lat[3] * 1000 / 54 / mmu_lat[2]) : 0);
                mmu_lat[0] = mmu_lat[1] = mmu_lat[2] = mmu_lat[3] = 0;
            }
        }
#endif
#if PPC_WATCHDOG == 6
        RCLogFlush();                       /* from this core too: the housekeeper may be the one that stopped */
#endif
        net_wired_link = GenetLink();
        if (net_wired_link && (dhcp_state == 1 || dhcp_state == 2)) {
            /* no answer yet: ask again every two seconds */
            uint64_t freq2;
            asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq2));
            if (!dhcp_time || now - dhcp_time > 2 * freq2) {
                dhcp_state = 1;
                dhcp_send(1, NULL);
            }
        }
        if (enabled && net_wired_link)
        {
            /* Say who has our address, twice a second: access points answer or drop ARP requests for stations
               they have not heard of, so waiting to be asked is not enough */
            uint8_t *f = frame;

            for (int i = 0; i < 6; i++) { f[i] = 0xff; f[6 + i] = f[22 + i] = genet_mac[i]; f[32 + i] = 0; }
            f[12] = 0x08; f[13] = 0x06; f[14] = 0; f[15] = 1; f[16] = 0x08; f[17] = 0; f[18] = 6; f[19] = 4; f[20] = 0; f[21] = 1;
            for (int i = 0; i < 4; i++) f[28 + i] = f[38 + i] = ip[i];
            GenetSend(f, 42);
        }
    }
#if PPC_NET_CORE1
    C1(12);
#endif
    while ((n = GenetReceive(frame)) && ++rc_frames) {
#if PPC_NET_CORE1
        C1(13);
#endif
        if (!dhcp_answer(frame, n) && !(enabled && request(frame, n)) && net_wired_guest
#if PPC_BOARD
            && !ppcHostFaults()
#endif
        ) {
#if PPC_NET_CORE1
            C1(15);
#endif
            WiFiInject(frame, n);
        }
#if PPC_NET_CORE1
        C1(12);
#endif
    }
#if PPC_NET_CORE1
    C1(16);
#endif
    __atomic_clear(&busy, __ATOMIC_RELEASE);
#if PPC_BOARD
    if (ppcHostFaults()) {
        return;
    }
#endif
#if PPC_NET_CORE1
    C1(14);
#endif
    { void WiFiIRQPoll(void) __attribute__((weak)); if (WiFiIRQPoll) WiFiIRQPoll(); }
}

#if PPC_RC_LATE
/* Diagnostic: the remote control without "rc", asked for when the guest starts the cable (nothing touches the controller before) */
void RCLate(void) { if (!enabled && !dhcp_state) dhcp_state = 1; }
#endif

/* At boot: the service is on if it was given an address */
void RCInit(void)
{
    of_property_t *p = dt_find_property(dt_find_node("/emu68"), "rc-ip");
    const char *s = p ? p->op_value : "";
    int part = 0, value = 0, digits = 0;

    for (; part < 4; s++) {
        if (*s >= '0' && *s <= '9') { value = value * 10 + *s - '0'; digits++; }
        else if (digits && value < 256 && (*s == '.' || !*s)) { ip[part++] = value; value = digits = 0; if (!*s) break; }
        else break;
    }
#if PPC_RC_LATE != 1
    { void GenetMap(void); GenetMap(); }
#endif
#if PPC_NET_ALWAYS
    /* The controller is brought up and its frames are taken (and dropped) from power-on, whatever the options say */
    if (!GenetStart()) serving = 1;
#endif
    if (part != 4 && !dt_find_property(dt_find_node("/emu68"), "rc"))
        return;
    if (GenetStart()) {
        kprintf("[RC] no Ethernet controller, remote control off\n");
        return;
    }
    if (part != 4) {
        dhcp_state = 1;
        kprintf("[RC] remote control: asking the DHCP server for an address\n");
        return;
    }
    enabled = 1;
    kprintf("[RC] remote control at %d.%d.%d.%d, UDP port %d\n", ip[0], ip[1], ip[2], ip[3], PORT);
}

#if PPC_BOARD
/*
    Monitor port of the guest (0x0400, 32-bit registers): what a program on the Amiga can show about the Pi and this
    firmware. The firmware of the Pi is asked on the housekeeper core, at most twice a second and only when the guest
    wrote to register 0x04; a read never waits.
      00 "APMN"   04 number of the sample (write: ask for a new one)   08 temperature, 1/1000 C
      0c throttling flags of the firmware (bit 0 under-voltage, 1 frequency capped, 2 throttled, 3 soft temperature
         limit, 16-19 the same since power-on)   10 ARM clock set, Hz   14 ARM clock measured, Hz
      18 core voltage, uV   1c board revision   20 seconds since power-on   24 bit 0 cable link, bit 1 the guest uses it
      28 cores stopped by a fault (bit per core)   2c accesses on the bus of the Amiga   40..7c version text
      30 characters logged so far by this run (the last 65536 can be read)   34 write: position in that count,
         read: four characters from there, most significant first, and the position moves on
      38 characters kept from the end of the log of the run before (0: none; needs the watchdog)
      3c as 34, for the log of the run before, positions from 0
*/
static uint32_t mon[8];
static volatile uint8_t mon_asked;

void MonitorService(void)
{
    static uint64_t last;
    uint64_t now, freq;
    uint32_t mbox_property(uint32_t tag, uint32_t a, uint32_t b);
    uint32_t mbox_property_first(uint32_t tag);

    if (!mon_asked)
        return;
    asm volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(now), "=r"(freq));
    if (last && now - last < freq / 2)
        return;
    last = now;
    mon[2] = mbox_property(0x00030006, 0, 0);
    mon[3] = mbox_property_first(0x00030046);
    mon[4] = mbox_property(0x00030002, 3, 0);
    mon[5] = mbox_property(0x00030047, 3, 0);
    mon[6] = mbox_property(0x00030003, 1, 0);
    if (!mon[7]) mon[7] = mbox_property_first(0x00010002);
    mon_asked = 0;
    __atomic_fetch_add(&mon[1], 1, __ATOMIC_RELEASE);
}

uint32_t MonitorPort(uint32_t offset, int size, int write, uint32_t value)
{
    extern const char _verstring_object[];
    extern volatile uint32_t rc_bus_count __attribute__((weak));
    const uint32_t r = (offset & 0xfc) >> 2;

    if (size != 4)
        return 0;
#if USER_HOST
    if (r == 59 || r == 60) {       /* as on the Pi 5: the picture on HDMI, width << 16 | height; a pixel of it: write x << 16 | y, read 0x00RRGGBB */
        extern unsigned rtg_size(void);
        extern uint32_t rtg_pixel(unsigned x, unsigned y);
        static uint32_t where;

        if (r == 59) return write ? 0 : rtg_size();
        if (write) { where = value; return 0; }
        return rtg_pixel(where >> 16, where & 0xffff);
    }
    if (r == 61 || r == 62) {       /* the user-level host: the memory shared with it; asks for a run, tells how it went */
        extern uint32_t user_host_port(unsigned r, int write, uint32_t value);
        return user_host_port(r, write, value);
    }
#endif
    static uint32_t at[2];                          /* one reader at a time */
    if (write) {
        if (r == 1) mon_asked = 1;
        if (r == 13) at[0] = value;
        if (r == 15) at[1] = value;
        return 0;
    }
    if (r == 12) return log_total;
    if (r == 13) {
        uint32_t word = 0;
        for (int k = 0; k < 4; k++, at[0]++) word = (word << 8) | (at[0] < log_total ? log_ring[at[0] % LOG_SIZE] : 0);
        return word;
    }
#if PPC_WATCHDOG
    if (r == 14) return last_n;
    if (r == 15) {
        uint32_t word = 0;
        for (int k = 0; k < 4; k++, at[1]++) word = (word << 8) | (at[1] < last_n ? last_log[at[1]] : 0);
        return word;
    }
#endif
    if (r == 0) return 0x41504d4e;
    if (r < 8) return __atomic_load_n(&mon[r], __ATOMIC_ACQUIRE);
    if (r == 8) {
        uint64_t now, freq;
        asm volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(now), "=r"(freq));
        return freq ? now / freq : 0;
    }
    if (r == 9) return (net_wired_link ? 1 : 0) | (net_wired_guest ? 2 : 0);
    if (r == 10) return ppcHostFaults();
    if (r == 11) return &rc_bus_count ? rc_bus_count : 0;
    if (r == 32) return PPC_PAULA_CLOCK_HZ;         /* 3546895 PAL, 3579545 NTSC: which release zip fits */
    if (r == 33) return AMIPI603_RELEASE;           /* 0x00MMmmpp of a release build, 0 otherwise */
    if (r >= 16 && r < 32) {
        uint32_t i = 0, word = 0, at = (r - 16) * 4;
        const char *text = _verstring_object;
        while (text[i] && i < at) i++;
        for (int k = 0; k < 4; k++) { word = (word << 8) | (uint8_t)text[i]; if (text[i]) i++; }
        return word;
    }
    return 0;
}
#endif
