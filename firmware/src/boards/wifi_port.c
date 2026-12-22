/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Network interface for the PPC guest (AmigaOS 4) of the Blizzard PPC model: the WiFi of the Pi (src/wifi) behind
    a few registers at 0x00f70200, 32-bit big-endian accesses. The guest sees Ethernet frames; the radio, the
    network name and the passphrase (/emu68/wifi-ssid and wifi-psk, set from config.txt) stay on this side.

        0x200  read: 'APWF'
        0x204  read: state, bit 0 = interface there, 1 = link up, 2 = start failed, 3 = starting, 4 = RX pending
        0x208  read: station address, bytes 0-3        0x20c  read: bytes 4-5 in the upper half
        0x210  buffer, an effective address of the guest
        0x214  length of the frame in the buffer
        0x218  write: 1 = start (done by the service loop, watch 0x204), 2 = send the frame in the buffer,
               3 = put the oldest received frame into the buffer and its length, or 0, into 0x214.
               read: result of the last command, 0 = done, 1 = touch the buffer and repeat, 2 = failed

        0x21c  capabilities: bit 0 = RX pending level supported, bit 1 = status commands supported, bit 2 = interrupt
        0x220  interrupt: write 1 = ask for the PORTS interrupt (level 2) while a frame waits, 0 = do not.
               read: bit 0 = asked for, bit 1 = requested right now. The handler of the guest writes 0 and wakes
               its task, the task writes 1 when it has taken all frames. A request nobody answers within 20 ms is
               dropped; after three of those the port stops offering the interrupt (the guest still has bit 4 of 0x204).
        Commands 4 = cached status (wifi/status.h), 5 = request scan, 6 = request RSSI refresh,
        7 = join the network in the buffer (WIFI_JOIN_SIZE bytes, wifi/status.h), 8 = leave it and forget it,
        9 = keep the network in the buffer for later (the start of the system: joined once it is needed).
        They run on the service core and only start the work: the status says how it went. Command 4 never
        waits for the radio. Capabilities bit 3 = commands 7 to 9.

    Raspberry Pi 5 (pi5_net_port): the cable (bcm2712/ppc_ethernet.c) and the radio behind this one port, with
    one station address, the one of the cable. The cable carries the frames while it has a link. Without it the
    radio joins the known network (config.txt or command 7) and carries them; it leaves when the cable is back.
    A join asked for while the cable has a link is carried out to check the passphrase, then the radio steps back.

    /emu68/ethernet (overlay parameter ethernet): the Ethernet of the Pi (src/raspi/genet.c) instead of the radio.

    /emu68/wifi-fake (test bench, the emulated Pi has no WiFi chip): no radio; ARP requests and ICMP echo requests
    are answered by a station made up here, so the stack of the guest can be tried with ping.
*/

#include "config.h"

#if PPC_BOARD && (!defined(BCM2712) || PI5_WIFI)

#include <stdint.h>
#include "support.h"
#include "devicetree.h"
#include "../wifi/status.h"

struct SDIO;
struct SDIO *WiFiStart(void);
int WiFiControlInit(struct SDIO *sdio);
int WiFiJoinConfig(struct SDIO *sdio);
int WiFiScanStart(struct SDIO *sdio);
int WiFiJoinStart(struct SDIO *sdio, const char *ssid, const char *psk);
int WiFiLeave(struct SDIO *sdio);
int WiFiAddress(struct SDIO *sdio, int own);
void WiFiForget(void);
int WiFiRefresh(struct SDIO *sdio);
int WiFiStatus(uint8_t *buffer);
int WiFiPoll(struct SDIO *sdio);
int WiFiSend(struct SDIO *sdio, const uint8_t *data, uint32_t length);
uint32_t WiFiReceive(uint8_t *data);
int WiFiPending(void);
void WiFiInject(const uint8_t *data, uint32_t length);
extern uint8_t wifi_mac[6], wifi_station[6];
extern volatile uint8_t wifi_link;
#ifdef BCM2712
/* The cable of the Pi 5 is a port of its own, without the interrupt; pi5_net_port() puts the two together */
#define PI5 1
#define GenetStart() 1
#define GenetSend(data, length) 1
#define BPPCNetIRQ(on) ((void)(on))
static const uint8_t genet_mac[6];
static uint8_t net_wired_link, net_wired_guest;
extern uint32_t pi5_eth_port(uint32_t offset, int size, int write, uint32_t value);
extern uint32_t pi5_eth_link(void);     /* bit 0: the cable has a link. A sample, safe from any core */
uint8_t pi5_net_cable;                  /* set by the board: the cable was asked for and its controller is there */
#else
#define PI5 0
#define pi5_net_cable 0
int GenetStart(void);
int GenetLink(void);
int GenetSend(const uint8_t *data, uint32_t length);
uint32_t GenetReceive(uint8_t *data);
extern uint8_t genet_mac[6];
void NetWiredService(void);
extern volatile uint8_t net_wired_link, net_wired_guest;
void BPPCNetIRQ(int on);
#endif
extern void *PPCMMUHostAddress(uint32_t ea, int write);

enum { ST_THERE = 1, ST_LINK = 2, ST_FAILED = 4, ST_STARTING = 8, ST_RX = 16 };

static struct SDIO *sdio;
static volatile uint32_t state;
static uint32_t reg_buffer, reg_length, result;
static uint8_t fake, wired, frame[1514], held_frame[1514];
static uint32_t held, requested;
static volatile uint8_t irq_armed, irq_on, irq_lock;
static uint8_t irq_failures;
static uint64_t irq_since;
/* The network to join: from config.txt at the start, or from the guest (command 7) */
static char want_ssid[33], want_psk[64];
static uint8_t want_set;

/*
    Where the time of a frame goes (diagnostics, on the console six times every 10 s): from a frame sent by the guest
    to the next frame for it (the network and its answer), from that frame to the interrupt taken back by the guest,
    and to the frame fetched by its driver. Microseconds, average and longest.
*/
static struct { uint64_t sum, max; uint32_t n; } lat[3];
static uint64_t lat_tx, lat_rx;
static uint8_t lat_wait;        /* bit 0: a frame waits for the handler, bit 1: for the driver */

static uint64_t ticks(void)
{
    uint64_t now;
#ifdef PORT_TEST_TICKS
    now = PORT_TEST_TICKS();
#else
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
#endif
    return now;
}

static void lat_add(int which, uint64_t d)
{
    lat[which].sum += d; lat[which].n++;
    if (d > lat[which].max) lat[which].max = d;
}

static void lat_report(uint64_t now)
{
#if PPC_PERF && !defined(PORT_TEST_TICKS)
    static uint64_t since;
    static uint8_t said;
    uint64_t freq;

    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    if (said >= 6 || now - since < 10 * freq)
        return;
    if (since) {
        said++;
        kprintf("[NET] us avg/max: answer %d/%d (%d), interrupt taken %d/%d (%d), frame fetched %d/%d (%d)\n",
            lat[0].n ? (uint32_t)(lat[0].sum / lat[0].n * 1000000 / freq) : 0, (uint32_t)(lat[0].max * 1000000 / freq), lat[0].n,
            lat[1].n ? (uint32_t)(lat[1].sum / lat[1].n * 1000000 / freq) : 0, (uint32_t)(lat[1].max * 1000000 / freq), lat[1].n,
            lat[2].n ? (uint32_t)(lat[2].sum / lat[2].n * 1000000 / freq) : 0, (uint32_t)(lat[2].max * 1000000 / freq), lat[2].n);
    }
    since = now;
    for (int i = 0; i < 3; i++) lat[i].sum = lat[i].max = lat[i].n = 0;
#else
    (void)now;
#endif
}

/* Often, from any core: bring the interrupt request in line with "asked for and a frame waits" */
void WiFiIRQPoll(void)
{
    uint64_t now, freq;
    int want;

    if (!irq_armed && !irq_on)
        return;
    if (__atomic_test_and_set(&irq_lock, __ATOMIC_ACQUIRE))
        return;
#ifdef PORT_TEST_TICKS
    now = PORT_TEST_TICKS(); freq = 1000;       /* tests/wifi: its own clock, in ms */
#else
    asm volatile("mrs %0, CNTPCT_EL0; mrs %1, CNTFRQ_EL0" : "=r"(now), "=r"(freq));
#endif
    want = irq_armed && (held || WiFiPending());
    if ((held || WiFiPending()) && !lat_wait) {
        /* a frame for the guest where there was none */
        lat_wait = 3; lat_rx = now;
        if (lat_tx) { lat_add(0, now - lat_tx); lat_tx = 0; }
    }
    lat_report(now);
    if (want && irq_on && now - irq_since > freq / 50) {
        /* the guest did not come for it: do not hold the level against a guest which cannot serve it */
        want = irq_armed = 0;
        if (++irq_failures == 3)
            kprintf("[NET] the guest does not answer the interrupt of the network port, interrupt off\n");
    }
    if (want != irq_on) {
        irq_on = want;
        irq_since = now;
        BPPCNetIRQ(want);
    }
    __atomic_clear(&irq_lock, __ATOMIC_RELEASE);
}

static const uint8_t fake_mac[6] = { 0x02, 0x41, 0x50, 0x50, 0x43, 0x01 };

static uint32_t sum(const uint8_t *p, uint32_t n, uint32_t s)
{
    for (uint32_t i = 0; i + 1 < n; i += 2) s += (p[i] << 8) | p[i + 1];
    if (n & 1) s += p[n - 1] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return s;
}

/* The made up station: it owns every address asked for and echoes pings */
static void fake_answer(uint8_t *f, uint32_t n)
{
    if (n >= 42 && f[12] == 0x08 && f[13] == 0x06 && f[21] == 1)                /* ARP request */
    {
        uint8_t target[4];

        for (int i = 0; i < 4; i++) target[i] = f[38 + i];
        for (int i = 0; i < 6; i++) { f[i] = f[6 + i]; f[32 + i] = f[22 + i]; f[6 + i] = f[22 + i] = fake_mac[i]; }
        for (int i = 0; i < 4; i++) { f[38 + i] = f[28 + i]; f[28 + i] = target[i]; }
        f[21] = 2;
        WiFiInject(f, n);
    }
    else if (n >= 42 && f[12] == 0x08 && f[13] == 0x00 && f[23] == 1)   /* ICMP echo request */
    {
        const uint32_t ihl = (f[14] & 15) * 4, icmp = 14 + ihl;
        const uint32_t ip_length = ((uint32_t)f[16] << 8) | f[17];
        uint32_t s;

        if ((f[14] >> 4) != 4 || ihl < 20 || ip_length < ihl + 8 || ip_length > n - 14 ||
            (f[20] & 0x3f) || f[21] || f[icmp] != 8) { return; }
        for (int i = 0; i < 6; i++) { uint8_t t = f[i]; f[i] = f[6 + i]; f[6 + i] = t; }
        for (int i = 0; i < 4; i++) { uint8_t t = f[26 + i]; f[26 + i] = f[30 + i]; f[30 + i] = t; }
        f[icmp] = 0;
        f[icmp + 2] = f[icmp + 3] = 0;
        s = ~sum(f + icmp, ip_length - ihl, 0);
        f[icmp + 2] = s >> 8; f[icmp + 3] = s;
        WiFiInject(f, n);
    }
}

/* A string of the boot configuration: min..max bytes and its end. 1 if it was taken */
static int config_text(char *to, const of_property_t *p, unsigned min, unsigned max)
{
    const char *s = p->op_value;

    if (!s || p->op_length < min + 1 || p->op_length > max + 1 || s[p->op_length - 1]) { return 0; }
    for (unsigned i = 0; i < p->op_length; i++) {
        if (!s[i] && i + 1 < p->op_length) { return 0; }
        to[i] = s[i];
    }
    return 1;
}

static uint64_t ms(void)
{
#ifdef PORT_TEST_TICKS
    return ticks();
#else
    uint64_t freq;
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    return ticks() / (freq / 1000);
#endif
}

static uint64_t tried_at;                               /* times in ms, 0 = not in that state */
#ifdef BCM2712
static uint64_t cable_up, cable_down;
#endif

/* The radio has no link and a network to join: try, and again every 15 s (a join takes up to 12 s) */
#ifdef BCM2712
static uint8_t own_address;             /* the last join used the address of the chip: it only checked the passphrase */
#endif
static void join(void)
{
#ifdef BCM2712
    if (pi5_net_cable) {
        /* Beside a live cable the join only checks the passphrase, and with the chip's own address: with the
           address of the cable the network would send the frames of the guest to the access point */
        own_address = pi5_eth_link() & 1;
        if (WiFiAddress(sdio, own_address) && own_address) { return; }
    }
#endif
    WiFiJoinStart(sdio, want_ssid, want_psk[0] ? want_psk : NULL);
}
static void rejoin(void)
{
    const uint64_t now = ms() | 1;

    if (tried_at && now - tried_at < 15000) { return; }
    tried_at = now;
    join();
}

#ifdef BCM2712
/* Pi 5, service core: which of the two carries the frames. The cable first; the radio only while it is away */
static void carrier(void)
{
    const uint64_t now = ms() | 1;

    if (pi5_eth_link() & 1) {
        cable_down = 0;
        if (!cable_up) { cable_up = now; }
        /* a cable which has stayed for two seconds takes over: the radio leaves, also after a passphrase check */
        if (wifi_link && now - cable_up >= 2000) { WiFiLeave(sdio); tried_at = 0; }
    }
    else {
        cable_up = 0;
        if (!cable_down) { cable_down = now; }
        /* a join which only checked the passphrase cannot carry the frames of the guest: once more */
        if (wifi_link && own_address) { WiFiLeave(sdio); tried_at = 0; }
        /* a cable just pulled may come back */
        if (want_set && !wifi_link && now - cable_down >= 1500) { rejoin(); }
    }
}
#endif

/* From the loop of the idle 68k core: start when asked to, then keep taking what the chip has. 1 if there is work */
int WiFiService(void)
{
    WiFiIRQPoll();
    if (state & ST_STARTING)
    {
        of_node_t *e = dt_find_node("/emu68");

        fake = dt_find_property(e, "wifi-fake") != NULL;
        if (fake) {
            for (int i = 0; i < 6; i++) wifi_mac[i] = fake_mac[i];
            wifi_mac[5] = 2;
            wifi_link = 1;
            kprintf("[WiFi] no radio: made up network for the test bench\n");
            state = ST_THERE;
        }
        else if (!PI5 && dt_find_property(e, "ethernet")) {
            /* the cable instead of the radio; the link comes and goes with it */
            wired = 1;
#if PPC_RC_LATE
            { void RCLate(void); RCLate(); kprintf("[NET] diagnostic: controller start asked by the guest, remote control follows\n"); }
#endif
            if (GenetStart())
                state = ST_FAILED;
            else {
                for (int i = 0; i < 6; i++) wifi_mac[i] = genet_mac[i];
                net_wired_guest = 1;        /* from now on NetWiredService() hands the frames over */
                state = ST_THERE;
                kprintf("[NET] cable of the Pi handed to the guest\n");
            }
        }
        else {
            const of_property_t *ssid = dt_find_property(e, "wifi-ssid"), *psk = dt_find_property(e, "wifi-psk");

#ifdef BCM2712
            if (pi5_net_cable) {
                /* one station on the network, whichever way its frames go */
                const uint32_t hi = pi5_eth_port(0x08, 4, 0, 0), lo = pi5_eth_port(0x0c, 4, 0, 0);
                wifi_station[0] = hi >> 24; wifi_station[1] = hi >> 16; wifi_station[2] = hi >> 8; wifi_station[3] = hi;
                wifi_station[4] = lo >> 24; wifi_station[5] = lo >> 16;
            }
#endif
            if (!(sdio = WiFiStart()) || WiFiControlInit(sdio)) {
                sdio = NULL;
                state = ST_FAILED;
            }
            else if (!ssid) {
                /* no network in config.txt: the radio waits for one from the guest */
                state = ST_THERE;
            }
            else if (PI5) {
                if (config_text(want_ssid, ssid, 1, 32) && (!psk || config_text(want_psk, psk, 8, 63))) {
                    if (!psk) { want_psk[0] = 0; }
                    want_set = 1;
                } else { kprintf("[WiFi] invalid wifi_ssid or wifi_psk in boot config\n"); }
                state = ST_THERE;
            }
            else {
                const int joined = WiFiJoinConfig(sdio);
                state = ST_THERE | (joined ? ST_FAILED : 0);
                if (!joined) {
                    WiFiRefresh(sdio);
                    want_set = config_text(want_ssid, ssid, 1, 32) && (!psk || config_text(want_psk, psk, 8, 63));
                    if (!psk) { want_psk[0] = 0; }
                }
            }
        }
        return 1;
    }
    if (sdio && (state & ST_THERE)) {
        uint32_t work = __atomic_load_n(&requested, __ATOMIC_ACQUIRE);
        if (work == 0xff) { return 1; }        /* the guest is still writing its request */
        if (work) {
            if (work == 5) { WiFiScanStart(sdio); }
            else if (work == 7) { join(); tried_at = ms() | 1; }
            else if (work == 8) { WiFiLeave(sdio); WiFiForget(); }
            else if (work == 9) { tried_at = 0; }
            WiFiRefresh(sdio);
            __atomic_store_n(&requested, 0, __ATOMIC_RELEASE);
            return 1;
        }
#ifdef BCM2712
        if (pi5_net_cable) { carrier(); } else
#endif
        if (!wired && !fake && want_set && !wifi_link) { rejoin(); }    /* a network which went away may come back */
    }
    /* The cable is served by the housekeeper core (NetWiredService()), which hands the frames of the guest over */
    if (wired)
        return 0;
    return (state & ST_THERE) && !fake && WiFiPoll(sdio);
}

/* The frame between the registers and the buffer of the guest. 0 if the buffer cannot be reached right now */
static int copy(int to_guest, uint8_t *buffer, uint32_t n)
{
    const uint32_t first = 4096 - (reg_buffer & 4095) < n ? 4096 - (reg_buffer & 4095) : n;
    uint8_t *a = PPCMMUHostAddress(reg_buffer, to_guest);
    uint8_t *b = first < n ? PPCMMUHostAddress(reg_buffer + first, to_guest) : a;

    if (!a || !b)
        return 0;
    for (uint32_t i = 0; i < n; i++)
    {
        uint8_t *p = i < first ? &a[i] : &b[i - first];
        if (to_guest) *p = buffer[i]; else buffer[i] = *p;
    }
    return 1;
}

uint32_t WiFiPort(uint32_t offset, int size, int write, uint32_t value)
{
    if (size != 4)
        return 0;
    switch (offset & 0xfc)
    {
        case 0x00: return 0x41505746;
        case 0x04:
            return (state & ~ST_LINK) |
                   ((state & ST_THERE) && (wired ? net_wired_link : wifi_link) ? ST_LINK : 0) |
                   (held || WiFiPending() ? ST_RX : 0);
        case 0x1c: return 3 | 8 | (!PI5 && irq_failures < 3 ? 4 : 0);
        case 0x20:
            if (write) {
                irq_armed = !PI5 && (value & 1) && irq_failures < 3;
                if (!(value & 1) && (lat_wait & 1)) { lat_wait &= ~1; lat_add(1, ticks() - lat_rx); }
                if (!irq_armed) irq_failures = irq_failures < 3 ? 0 : 3;   /* answered: the count is of failures in a row */
                WiFiIRQPoll();
            }
            return irq_armed | (irq_on << 1);
        case 0x08: return (wifi_mac[0] << 24) | (wifi_mac[1] << 16) | (wifi_mac[2] << 8) | wifi_mac[3];
        case 0x0c: return (wifi_mac[4] << 24) | (wifi_mac[5] << 16);
        case 0x10: if (write) reg_buffer = value; return reg_buffer;
        case 0x14: if (write) reg_length = value; return reg_length;
        case 0x18:
            if (!write)
                return result;
            result = 2;
            if (value == 1) {
                if (!(state & (ST_THERE | ST_STARTING))) {
                    kprintf("[NET] the guest starts the network port\n");
                    state = ST_STARTING;
                    asm volatile("sev");
                }
                result = 0;
            }
            else if (value == 2 && (state & ST_THERE) && reg_length >= 14 && reg_length <= 1514) {
                if (!copy(0, frame, reg_length))
                    result = 1;
                else if (fake) {
                    fake_answer(frame, reg_length);
                    result = 0;
                }
                else if (wired)
                    { result = GenetSend(frame, reg_length) ? 2 : 0; lat_tx = ticks(); }
                else
                    result = WiFiSend(sdio, frame, reg_length) ? 2 : 0;
            }
            else if (value == 3 && (state & ST_THERE)) {
                /* the frame is taken off the queue only when the buffer was there for it */
                if (!held) held = WiFiReceive(held_frame);
                if (held && !copy(1, held_frame, held))
                    result = 1;
                else {
                    if (held && (lat_wait & 2)) { lat_add(2, ticks() - lat_rx); }
                    if (!held || !WiFiPending()) lat_wait = 0;
                    reg_length = held;
                    held = 0;
                    result = 0;
                }
            }
            else if (value == 4 && ((state & ST_THERE) || (PI5 && pi5_net_cable))) {
                if (!WiFiStatus(frame)) {
                    /* Preserve the radio's coherent snapshot; only the other backends override link. */
                    if (wired || fake) {
                        frame[7] = (frame[7] & ~WIFI_LINK) |
                                   ((wired ? net_wired_link : wifi_link) ? WIFI_LINK : 0);
                    } else if (sdio) { frame[7] |= WIFI_RADIO; }
                    if (__atomic_load_n(&requested, __ATOMIC_ACQUIRE)) { frame[7] |= WIFI_WORK_BUSY; }
                    if (want_set) { frame[6] |= WIFI_KNOWN >> 8; }
#ifdef BCM2712
                    if (pi5_net_cable && (pi5_eth_link() & 1)) { frame[6] |= (WIFI_CABLE | WIFI_ON_CABLE) >> 8; }
#endif
                    if (copy(1, frame, WIFI_STATUS_SIZE)) {
                        reg_length = WIFI_STATUS_SIZE;
                        result = 0;
                    } else { result = 1; }
                }
            }
            else if (value >= 5 && value <= 9 && sdio && (state & ST_THERE)) {
                uint32_t empty = 0, claim = 0xff;
                /* the slot is taken first: the service core must not start a join with half of a new name */
                if (!__atomic_compare_exchange_n(&requested, &empty, claim, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {}
                else if ((value == 7 || value == 9) && (reg_length != WIFI_JOIN_SIZE || !copy(0, frame, WIFI_JOIN_SIZE))) {
                    result = reg_length == WIFI_JOIN_SIZE ? 1 : 2;
                    __atomic_store_n(&requested, 0, __ATOMIC_RELEASE);
                }
                else if ((value == 7 || value == 9) && (!frame[0] || frame[0] > 32 || frame[1] > 63 || (frame[1] && frame[1] < 8))) {
                    __atomic_store_n(&requested, 0, __ATOMIC_RELEASE);
                }
                else {
                    if (value == 7 || value == 9) {
                        for (unsigned i = 0; i < 32; i++) { want_ssid[i] = i < frame[0] ? frame[2 + i] : 0; }
                        for (unsigned i = 0; i < 63; i++) { want_psk[i] = i < frame[1] ? frame[34 + i] : 0; }
                        want_set = 1;
                        for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) { frame[i] = 0; }
                    }
                    if (value == 8) { want_set = 0; }
                    __atomic_store_n(&requested, value, __ATOMIC_RELEASE);
                    asm volatile("sev");
                    result = 0;
                }
            }
            return result;
    }
    return 0;
}

#ifdef BCM2712
/*
    Pi 5: the port of the guest. Both carriers keep their own registers; the buffer and the length go to both, a
    frame goes to the one with the link, the cable first. The station address is the one of the cable.
*/
uint32_t pi5_net_port(uint32_t offset, int size, int write, uint32_t value)
{
    static uint8_t last_radio, started;
    uint32_t cable, radio;

    if (size != 4) { return 0; }
    if (!pi5_net_cable) { return (offset & 0xfc) == 0x20 ? 0 : WiFiPort(offset, size, write, value); }
    radio = WiFiPort(0x04, 4, 0, 0);
    const int on_radio = !(pi5_eth_link() & 1) && (radio & ST_LINK);
    switch (offset & 0xfc)
    {
        case 0x00: return 0x41505746;
        case 0x04:
            cable = pi5_eth_port(0x04, 4, 0, 0);
            return (cable & ~ST_RX) | (radio & ST_LINK) | ((on_radio ? radio : cable) & ST_RX);
        case 0x08: case 0x0c: return pi5_eth_port(offset, size, 0, 0);
        case 0x10: case 0x14:
            if (write) { WiFiPort(offset, size, 1, value); return pi5_eth_port(offset, size, 1, value); }
            return last_radio ? WiFiPort(offset, size, 0, 0) : pi5_eth_port(offset, size, 0, 0);
        case 0x18:
            if (!write) { return last_radio ? WiFiPort(offset, size, 0, 0) : pi5_eth_port(offset, size, 0, 0); }
            if (value == 1) {
                /* the radio starts on the service core and may fail without taking the cable with it */
                if (!started) { started = 1; WiFiPort(offset, size, 1, 1); }
                last_radio = 0;
            }
            else { last_radio = value >= 4 || on_radio; }
            return last_radio ? WiFiPort(offset, size, 1, value) : pi5_eth_port(offset, size, 1, value);
        case 0x1c: return 1 | 2 | 8;
    }
    return 0;
}
#endif

#endif /* PPC_BOARD */
