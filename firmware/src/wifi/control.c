/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Talking to the firmware of the WiFi chip once it runs: commands and variables (BCDC over the control channel of
    SDPCM), events, scanning. The frame layouts and the order of the settings follow packet.c of WiFiPi.device,
    where this is done by tasks passing messages; here one caller sends a command and reads frames until the answer
    is there.
*/

#include <stdint.h>
#include "support.h"
#define WIFI_HAVE_LE
#include "wifipi.h"
#include "packet.h"
#include "status.h"

#define FETCH       16          /* bytes read to learn the length of a frame */
#define HEADER      12          /* hardware and software header of SDPCM */
#define BCDC        16
enum { CH_CONTROL, CH_EVENT, CH_DATA, CH_GLOM };
#define BCDC_DCMD_ERROR 0x01    /* flags of a command: failed */
#define BCDC_DCMD_SET   0x02    /* it sets something */

struct event {
    uint8_t dst[6], src[6]; uint16_t ethertype;
    uint16_t subtype, length; uint8_t version, oui[3]; uint16_t usr_subtype;
    uint16_t ev_version, flags; uint32_t type, status, reason, auth_type, datalen;
    uint8_t addr[6]; char ifname[16]; uint8_t ifidx, bsscfgidx;
} __attribute__((packed));

static uint16_t command_id;
static uint8_t *answer;                 /* where the data of the awaited answer goes */
static uint32_t answer_size;
static int answer_status;               /* 1: waiting, 0: done, < 0: error code of the firmware */
static volatile int scan_running;
static uint8_t scan_failed, scan_truncated, scan_count;
static uint8_t scan_cache[WIFI_STATUS_NETWORKS][WIFI_STATUS_ENTRY];
static uint8_t current_ssid[32], current_ssid_len;
static int32_t current_rssi = WIFI_RSSI_UNKNOWN;
static uint8_t join_active, join_wpa, associated, keys_ready, tx_flow;
static uint8_t join_pending, join_failed, join_verified, scan_log;
static uint32_t join_start, scan_start;
uint8_t wifi_mac[6];
uint8_t wifi_station[6];                /* not all zero: the address the chip takes when it carries the traffic */
static uint8_t wifi_factory[6];         /* the address the chip was made with */
volatile uint8_t wifi_link;             /* joined, keys in place: frames go through */

/* Frames for the guest, oldest first. fixed ring, a frame arriving at a full ring is dropped */
#define RX_FRAMES 64
static struct { uint16_t length; uint8_t data[1514]; } rx_ring[RX_FRAMES];
static uint32_t rx_head, rx_tail;
static volatile uint8_t wifi_busy;      /* one core at a time on the bus of the chip */

static void lock(void) { while (__atomic_test_and_set(&wifi_busy, __ATOMIC_ACQUIRE)) asm volatile("yield"); }
static void unlock(void) { __atomic_clear(&wifi_busy, __ATOMIC_RELEASE); }
/* The list of networks has a lock of its own, held for one entry or one snapshot: the status of the guest must
   not wait for the bus, which the service core holds for most of the time while it polls the chip */
static volatile uint8_t cache_busy;
static void cache_lock(void) { while (__atomic_test_and_set(&cache_busy, __ATOMIC_ACQUIRE)) {} }
static void cache_unlock(void) { __atomic_clear(&cache_busy, __ATOMIC_RELEASE); }

static uint32_t now_ms(void)
{
    uint64_t count, freq;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(count));
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    return count / (freq / 1000);
}

static uint16_t get16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

static void put_be(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

/* One network found by a scan (the data of the event is little-endian, the layout is struct BSSInfo of packet.c) */
static uint32_t get_be(const void *field, unsigned n);

static void show_network(const uint8_t *b)
{
    char name[33];
    unsigned slot;
    const int len = b[18] > 32 ? 32 : b[18];
    const int32_t rssi = (int16_t)get16(b + 78);

    if (!len || !b[19]) { return; }             /* a network which hides its name */
    cache_lock();
    for (slot = 0; slot < scan_count; slot++) {
        int i;
        if (scan_cache[slot][15] != len) { continue; }
        for (i = 0; i < len && scan_cache[slot][16 + i] == b[19 + i]; i++) {}
        if (i == len) { break; }
    }
    if (slot == WIFI_STATUS_NETWORKS) { scan_truncated = 1; }
    else if (slot == scan_count || (int32_t)get_be(scan_cache[slot] + 8, 4) < rssi) {
        uint8_t *entry = scan_cache[slot];
        if (slot == scan_count) { scan_count++; }
        for (unsigned i = 0; i < WIFI_STATUS_ENTRY; i++) { entry[i] = 0; }
        for (unsigned i = 0; i < 6; i++) { entry[i] = b[8 + i]; }
        entry[6] = get16(b + 16) & 0x10 ? 0x80 : 0;     /* capability: privacy */
        entry[7] = b[88] ? b[88] : b[72]; /* control channel, or chanspec channel */
        put_be(entry + 8, rssi);
        put_be(entry + 12, len);
        for (int i = 0; i < len; i++) { entry[16 + i] = b[19 + i]; }
    }
    cache_unlock();
    if (!scan_log) { return; }                  /* scans asked for by the guest stay off the console */
    for (int i = 0; i < len; i++) name[i] = b[19 + i] >= 32 && b[19 + i] < 127 ? b[19 + i] : '?';
    name[len] = 0;
    kprintf("[WiFi] network %02x:%02x:%02x:%02x:%02x:%02x channel %d signal %d dBm \"%s\"\n", b[8], b[9], b[10], b[11],
            b[12], b[13], b[72] /* low byte of the chanspec */, (int16_t)get16(b + 78), name);
}

/* Event fields are network byte order; BCDC and scan records are little-endian. */
static uint32_t get_be(const void *field, unsigned n)
{
    const uint8_t *p = field;
    uint32_t v = 0;
    while (n--) { v = (v << 8) | *p++; }
    return v;
}

static void event(const struct event *e, uint32_t size)
{
    const uint8_t *data = (const uint8_t *)(e + 1);
    uint32_t type, status, bytes;

    if (size < sizeof(*e) || get_be(&e->ethertype, 2) != 0x886c || e->oui[0] != 0 ||
        e->oui[1] != 0x10 || e->oui[2] != 0x18 || get_be(&e->usr_subtype, 2) != 1 || e->ifidx != 0) {
        return;
    }
    type = get_be(&e->type, 4);
    status = get_be(&e->status, 4);
    bytes = get_be(&e->datalen, 4);
    if (bytes > size - sizeof(*e)) { return; }
    if (type == BRCMF_E_ESCAN_RESULT) {
        /* A terminal event need not contain a result header. */
        if (status != 8) { scan_failed = status != 0; scan_running = 0; return; }
        if (bytes < 12) { return; }
        const uint32_t count = get16(data + 10);
        uint32_t left = bytes - 12;
        data += 12;
        for (uint32_t i = 0; i < count && left >= 128; i++) {
            const uint32_t n = get32(data + 4);
            if (n < 128 || n > left || data[18] > 32) { break; }
            show_network(data);
            data += n;
            left -= n;
        }
    } else {
        if (type == BRCMF_E_LINK) {
            associated = status == 0 && (get_be(&e->flags, 2) & 1);
            if (!associated) { keys_ready = 0; }
        }
        if (type == BRCMF_E_PSK_SUP && join_wpa) { keys_ready = status == 6; }
        if (type == BRCMF_E_DEAUTH || type == BRCMF_E_DEAUTH_IND ||
            type == BRCMF_E_DISASSOC || type == BRCMF_E_DISASSOC_IND ||
            (type == BRCMF_E_SET_SSID && status != 0)) {
            associated = keys_ready = 0;
        }
        wifi_link = join_active && associated && (!join_wpa || keys_ready);
        if (wifi_link) { join_pending = 0; join_verified = 1; }
        kprintf("[WiFi] event %d status %d reason %d flags %x: link %s\n", type, status,
                get_be(&e->reason, 4), get_be(&e->flags, 2), wifi_link ? "up" : "down");
    }
}

void WiFiInject(const uint8_t *data, uint32_t length);

/* One frame as it came from the chip (or a part of a glom frame). Returns its length, 0 if there is none */
static uint32_t frame(struct SDIO *sdio, uint8_t *f, uint32_t available)
{
    if (available < HEADER) { return 0; }
    const uint32_t len = get16(f);
    const uint32_t offset = f[7];

    if (len < HEADER || len > available || (len ^ get16(f + 2)) != 0xffff || offset < HEADER || offset > len)
        return 0;
    sdio->s_MaxTXSeq = f[9];
    tx_flow = f[8];

    switch (f[5] & 15)
    {
        case CH_CONTROL:
            if (answer_status == 1 && len >= offset + BCDC && get16(f + offset + 10) == command_id)
            {
                const uint32_t have = len - offset - BCDC;

                if (get16(f + offset + 8) & BCDC_DCMD_ERROR)
                    answer_status = (int32_t)get32(f + offset + 12) < 0 ? (int32_t)get32(f + offset + 12) : -1;
                else {
                    for (uint32_t i = 0; answer && i < answer_size && i < have; i++)
                        answer[i] = f[offset + BCDC + i];
                    answer_status = 0;
                }
            }
            break;
        case CH_EVENT:
            /* after the SDPCM header: 4 bytes of BDC header, its last byte the length of what follows it, in words */
            if (len >= offset + 4 && (f[offset] >> 4) == 2 && !(f[offset + 2] & 15) &&
                len >= offset + 4 + 4u * f[offset + 3])
                event((const struct event *)(f + offset + 4 + 4 * f[offset + 3]), len - offset - 4 - 4 * f[offset + 3]);
            break;
        case CH_DATA:
            /* BDC header as above, then an Ethernet frame */
            if (len >= offset + 4 && (f[offset] >> 4) == 2 && !(f[offset + 2] & 15) &&
                len >= offset + 4 + 4u * f[offset + 3] + 14)
            {
                const uint8_t *data = f + offset + 4 + 4 * f[offset + 3];
                const uint32_t n = len - offset - 4 - 4 * f[offset + 3];
                WiFiInject(data, n);
            }
            break;
    }
    return len;
}

/* Read what the chip has to say. Returns the number of frames taken */
static int poll(struct SDIO *sdio)
{
    uint8_t *buf = sdio->s_RXBuffer;
    int frames = 0;

    for (;;)
    {
        uint32_t len;

        for (int i = 0; i < FETCH; i++) buf[i] = 0;
        sdio->RecvPKT(buf, FETCH, sdio);
        len = get16(buf);
        if (sdio->IsError(sdio) || len == 0 || (len ^ get16(buf + 2)) != 0xffff)
            return frames;
        if (len > FETCH)
            sdio->RecvPKT(buf + FETCH, len - FETCH, sdio);
        if (sdio->IsError(sdio)) { return frames; }
        frames++;

        if ((buf[5] & 15) == CH_GLOM) {
            /* several frames in one; a frame with bit 7 set only announces the next one */
            if (!(buf[5] & 0x80))
                for (uint32_t pos = buf[7], n; pos >= HEADER && pos + HEADER <= len &&
                     (n = frame(sdio, buf + pos, len - pos)); pos += (n + 3) & ~3u) {}
        }
        else
            frame(sdio, buf, len);
    }
}

/* The firmware advertises an exclusive TX sequence limit (modulo 256). */
static int wait_credit(struct SDIO *sdio, int data)
{
    const uint32_t start = now_ms();
    for (;;) {
        const uint8_t credits = sdio->s_MaxTXSeq - sdio->s_TXSeq;
        if (credits && credits < 128 && (!data || !(tx_flow & 1))) { return 0; }
        if (now_ms() - start >= 2000) { return -1; }
        if (!poll(sdio)) { delay_us(500, sdio->s_WiFiBase); }
    }
}

/* A command of the firmware. data goes out (length bytes), the answer comes back into it (up to size bytes) */
static int command(struct SDIO *sdio, uint32_t cmd, int set, void *data, uint32_t length, uint32_t size)
{
    uint8_t *f = sdio->s_TXBuffer;
    const uint32_t payload = length > size ? length : size;
    const uint32_t total = HEADER + BCDC + payload;
    uint32_t start;

    if (wait_credit(sdio, 0)) { return -1; }
    start = now_ms();
    for (uint32_t i = 0; i < total + 4; i++) f[i] = 0;
    put16(f, total);
    put16(f + 2, ~total);
    f[4] = sdio->s_TXSeq++;
    f[7] = HEADER;
    put32(f + HEADER, cmd);
    put32(f + HEADER + 4, payload);
    put16(f + HEADER + 8, set ? BCDC_DCMD_SET : 0);
    put16(f + HEADER + 10, ++command_id);
    for (uint32_t i = 0; i < length; i++) f[HEADER + BCDC + i] = ((uint8_t *)data)[i];

    answer = set ? NULL : data;
    answer_size = size;
    answer_status = 1;
    sdio->SendPKT(f, total, sdio);
    if (sdio->IsError(sdio)) { answer_status = -1; }
    while (answer_status == 1 && now_ms() - start < 2000)
        if (!poll(sdio))
            delay_us(500, sdio->s_WiFiBase);
    if (answer_status)
        kprintf("[WiFi] command %d: %s %d\n", cmd, answer_status == 1 ? "no answer" : "error", answer_status);
    /* A late reply must not write through a caller's expired stack buffer. */
    if (answer_status == 1) { answer_status = -1; }
    answer = NULL;
    answer_size = 0;
    return answer_status;
}

static int set_int(struct SDIO *sdio, uint32_t cmd, uint32_t value)
{
    uint8_t v[4];
    put32(v, value);
    return command(sdio, cmd, 1, v, 4, 0);
}

/* Variable of the firmware: name, zero, value */
static int variable(struct SDIO *sdio, int set, const char *name, void *value, uint32_t size)
{
    static uint8_t buf[2048];
    uint32_t n = 0;
    int result;

    while (name[n]) { buf[n] = name[n]; n++; }
    buf[n++] = 0;
    if (set) {
        for (uint32_t i = 0; i < size; i++) buf[n + i] = ((uint8_t *)value)[i];
        return command(sdio, BRCMF_C_SET_VAR, 1, buf, n + size, 0);
    }
    result = command(sdio, BRCMF_C_GET_VAR, 0, buf, n, size > n ? size : n);
    for (uint32_t i = 0; i < size; i++) ((uint8_t *)value)[i] = buf[i];
    return result;
}

static int set_var_int(struct SDIO *sdio, const char *name, uint32_t value)
{
    uint8_t v[4];
    put32(v, value);
    return variable(sdio, 1, name, v, 4);
}

/* After the firmware has started: address, regulatory data, settings, events. 0 if the firmware answers */
int WiFiControlInit(struct SDIO *sdio)
{
    static uint8_t chunk[12 + 1400];
    uint8_t events[(BRCMF_E_LAST + 7) / 8] = { 0 };
    char version[128] = { 0 };
    const uint8_t *clm = sdio->s_Chip->c_CLMBase;
    uint32_t left = sdio->s_Chip->c_CLMSize, flag = 0x1002;       /* downloader version 1, first chunk */

    lock();
    if (!sdio->s_TXSeq && !sdio->s_MaxTXSeq) { sdio->s_MaxTXSeq = 1; }
    if (variable(sdio, 0, "cur_etheraddr", wifi_mac, 6)) {
        unlock();
        return -1;
    }
    for (int i = 0; i < 6; i++) { wifi_factory[i] = wifi_mac[i]; }
    kprintf("[WiFi] address %02x:%02x:%02x:%02x:%02x:%02x\n", wifi_mac[0], wifi_mac[1], wifi_mac[2], wifi_mac[3], wifi_mac[4], wifi_mac[5]);

    while (clm && left)
    {
        const uint32_t n = left > 1400 ? 1400 : left;

        if (n == left) flag |= 4;                                   /* last chunk */
        put16(chunk, flag); put16(chunk + 2, 2 /* CLM */); put32(chunk + 4, n); put32(chunk + 8, 0);
        for (uint32_t i = 0; i < n; i++) chunk[12 + i] = clm[i];
        if (variable(sdio, 1, "clmload", chunk, 12 + n)) {
            unlock();
            return -1;
        }
        clm += n; left -= n; flag &= ~2u;
    }

    set_var_int(sdio, "assoc_listen", 10);
    set_int(sdio, BRCMF_C_SET_PM, 0);                               /* no power saving */
    set_var_int(sdio, "bus:txglom", 0);
    set_var_int(sdio, "bcn_timeout", 10);
    set_var_int(sdio, "assoc_retry_max", 3);
    for (unsigned i = 0; i < sizeof(events); i++) events[i] = 0;
#define EVENT(n) events[(n) / 8] |= 1 << ((n) % 8)
    EVENT(BRCMF_E_IF); EVENT(BRCMF_E_LINK); EVENT(BRCMF_E_AUTH); EVENT(BRCMF_E_ASSOC); EVENT(BRCMF_E_DEAUTH);
    EVENT(BRCMF_E_SET_SSID); EVENT(BRCMF_E_DEAUTH_IND); EVENT(BRCMF_E_DISASSOC_IND);
    EVENT(BRCMF_E_DISASSOC); EVENT(BRCMF_E_ESCAN_RESULT); EVENT(BRCMF_E_PSK_SUP);
#undef EVENT
    if (variable(sdio, 1, "event_msgs", events, sizeof(events))) { unlock(); return -1; }
    set_int(sdio, BRCMF_C_SET_SCAN_CHANNEL_TIME, 40);
    set_int(sdio, BRCMF_C_SET_SCAN_UNASSOC_TIME, 40);
    set_int(sdio, BRCMF_C_SET_SCAN_PASSIVE_TIME, 120);
    if (set_int(sdio, BRCMF_C_UP, 0)) { unlock(); return -1; }
    variable(sdio, 0, "ver", version, sizeof(version) - 1);
    for (unsigned i = 0; i < sizeof(version); i++) if (version[i] == '\r' || version[i] == '\n') version[i] = 0;
    kprintf("[WiFi] firmware: %s\n", version);
    set_var_int(sdio, "roam_off", 1);
    set_int(sdio, BRCMF_C_SET_INFRA, 1);
    set_int(sdio, BRCMF_C_SET_PROMISC, 0);
    unlock();
    return 0;
}

/* Start looking for networks; the results come with the events (WiFiPoll), WIFI_SCAN_BUSY until the end */
int WiFiScanStart(struct SDIO *sdio)
{
    /* version 1, action "start", id, then: any SSID, any BSSID, any type, active scan, default times, all channels */
    uint8_t params[4 + 2 + 2 + 36 + 6 + 1 + 1 + 16 + 4] = { 1, 0, 0, 0, 1, 0, 0x34, 0x12 };
    const uint32_t start = now_ms();

    for (int i = 0; i < 6; i++) params[44 + i] = 0xff;
    params[50] = 2;
    for (int i = 0; i < 16; i++) params[52 + i] = 0xff;

    lock();
    set_int(sdio, BRCMF_C_SET_PASSIVE_SCAN, 0);
    cache_lock();
    scan_failed = scan_truncated = scan_count = 0;
    cache_unlock();
    scan_running = 1;
    scan_start = start;
    if (variable(sdio, 1, "escan", params, sizeof(params))) {
        scan_failed = 1; scan_running = 0;
        unlock();
        return -1;
    }
    unlock();
    return 0;
}

/* Look for networks, the ones found go to the console. Returns when the scan is over or after ten seconds */
int WiFiScan(struct SDIO *sdio)
{
    const uint32_t start = now_ms();

    scan_log = 1;
    if (WiFiScanStart(sdio)) { scan_log = 0; return -1; }
    lock();
    while (scan_running && now_ms() - start < 10000)
        if (!poll(sdio))
            delay_us(2000, sdio->s_WiFiBase);
    if (scan_running) { scan_failed = 1; scan_running = 0; }
    kprintf("[WiFi] scan %s after %d ms\n", scan_failed ? "failed" : "finished", now_ms() - start);
    scan_log = 0;
    unlock();
    return scan_failed ? -1 : 0;
}

/* For the service loop of an idle core: take what the chip has, without getting in the way of a command */
int WiFiPoll(struct SDIO *sdio)
{
    int frames;

    if (__atomic_test_and_set(&wifi_busy, __ATOMIC_ACQUIRE))
        return 0;
#if WIFI_POLL_STATS
    /* diagnostics: how long one look at the chip takes and how many frames it brings, every ten seconds */
    static uint64_t sum, longest, since; static uint32_t polls, got;
    uint64_t t0, t1, freq;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
    frames = poll(sdio);
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(t1));
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    sum += t1 - t0; polls++; got += frames;
    if (t1 - t0 > longest) { longest = t1 - t0; }
    if (t1 - since > 10 * freq) {
        kprintf("[WiFi] polls %d in 10 s, frames %d, avg %d us, longest %d us\n", polls, got,
                (uint32_t)(sum * 1000000 / freq / polls), (uint32_t)(longest * 1000000 / freq));
        since = t1; sum = longest = 0; polls = got = 0;
    }
#else
    frames = poll(sdio);
#endif
    /* the ends of what was only started: a scan without its last event, a join which got no link */
    if (scan_running && now_ms() - scan_start > 10000) { scan_failed = 1; scan_running = 0; }
    if (join_pending && !wifi_link && now_ms() - join_start > 12000) {
        join_pending = join_active = associated = keys_ready = 0;
        join_failed = 1;
        kprintf("[WiFi] join failed\n");
    }
    unlock();
    return frames;
}

/*
    Join a network protected with WPA2 and a passphrase (or an open one, psk NULL). The handshake is done by the
    firmware of the chip; the events say when the link is up. WiFiJoinStart() returns 0 once the chip has its
    orders (WIFI_JOINING, then the link or WIFI_JOIN_FAILED); WiFiJoin() waits for the link, up to ten seconds.
*/
int WiFiJoinStart(struct SDIO *sdio, const char *ssid, const char *psk)
{
    uint8_t pair[8], pmk[68] = { 0 }, name[36] = { 0 };
    uint32_t n = 0;

    /* Reject invalid input instead of silently joining another/truncated SSID or key. */
    while (ssid && ssid[n] && n < 33) { n++; }
    if (!ssid || !n || n > 32) { return -1; }
    if (psk) {
        for (n = 0; psk[n] && n < 64; n++) {}
        if (n < 8 || n > 63) { return -1; }
    }
    lock();
    wifi_link = associated = keys_ready = join_active = 0;
    join_pending = join_failed = join_verified = 0;
    current_ssid_len = 0; current_rssi = WIFI_RSSI_UNKNOWN;
    join_wpa = psk != NULL;
#define REQUIRE(call) do { if (call) { goto failed; } } while (0)
    REQUIRE(set_int(sdio, BRCMF_C_SET_WSEC, psk ? 4 : 0));
    put32(pair, 0); put32(pair + 4, psk ? 1 : 0);
    REQUIRE(variable(sdio, 1, "bsscfg:sup_wpa", pair, 8));
    if (psk) {
        put32(pair + 4, 0xffffffff);
        REQUIRE(variable(sdio, 1, "bsscfg:sup_wpa2_eapver", pair, 8));
        put32(pair + 4, 2500);
        REQUIRE(variable(sdio, 1, "bsscfg:sup_wpa_tmo", pair, 8));
        for (n = 0; psk[n]; n++) { pmk[4 + n] = psk[n]; }
        put16(pmk, n); put16(pmk + 2, 1);
        REQUIRE(command(sdio, BRCMF_C_SET_WSEC_PMK, 1, pmk, sizeof(pmk), 0));
    }
    REQUIRE(set_int(sdio, BRCMF_C_SET_INFRA, 1));
    REQUIRE(set_int(sdio, BRCMF_C_SET_AUTH, 0));
    REQUIRE(set_int(sdio, 165 /* WPA_AUTH */, psk ? 0x80 /* WPA2-PSK */ : 0));
    for (n = 0; ssid[n]; n++) { name[4 + n] = ssid[n]; }
    put32(name, n);
    current_ssid_len = n;
    for (unsigned i = 0; i < n; i++) { current_ssid[i] = name[4 + i]; }
    join_active = 1;
    REQUIRE(command(sdio, BRCMF_C_SET_SSID, 1, name, sizeof(name), 0));
#undef REQUIRE
    join_start = now_ms();
    join_pending = !wifi_link;
    unlock();
    return 0;
failed:
    join_active = wifi_link = associated = keys_ready = 0;
    join_failed = 1;
    kprintf("[WiFi] join failed\n");
    unlock();
    return -1;
}

int WiFiJoin(struct SDIO *sdio, const char *ssid, const char *psk)
{
    uint32_t start;

    if (WiFiJoinStart(sdio, ssid, psk)) { return -1; }
    lock();
    start = now_ms();
    while (!wifi_link && now_ms() - start < 10000) {
        if (!poll(sdio)) { delay_us(2000, sdio->s_WiFiBase); }
    }
    kprintf("[WiFi] join: link %s after %d ms\n", wifi_link ? "up" : "down", now_ms() - start);
    join_pending = 0;
    if (!wifi_link) {
        join_active = associated = keys_ready = 0;
        join_failed = 1;
        kprintf("[WiFi] join failed\n");
    }
    unlock();
    return wifi_link ? 0 : -1;
}

/* Leave the network. What the last join found out about the passphrase (WIFI_VERIFIED) stays */
/* Which address the chip has: its own, or the one of the station (wifi_station, if there is one). Two links
   with one address confuse the network between them, so a join beside a live cable uses the chip's own.
   Only between joins. 0 if the chip has the address asked for. */
int WiFiAddress(struct SDIO *sdio, int own)
{
    const int station = wifi_station[0] | wifi_station[1] | wifi_station[2] | wifi_station[3] | wifi_station[4] | wifi_station[5];
    uint8_t want[6];
    int result = 0, differs = 0;

    lock();
    for (int i = 0; i < 6; i++) {
        want[i] = own || !station ? wifi_factory[i] : wifi_station[i];
        differs |= want[i] ^ wifi_mac[i];
    }
    if (differs) {
        if ((result = variable(sdio, 1, "cur_etheraddr", want, 6))) {
            /* some firmware takes it only while the interface is down */
            set_int(sdio, BRCMF_C_DOWN, 0);
            result = variable(sdio, 1, "cur_etheraddr", want, 6);
            set_int(sdio, BRCMF_C_UP, 0);
        }
        if (!result) { for (int i = 0; i < 6; i++) { wifi_mac[i] = want[i]; } }
        kprintf("[WiFi] address %s: %s\n", own || !station ? "of the chip" : "of the station", result ? "refused" : "set");
    }
    unlock();
    return result;
}
/* The guest asked to forget the network: what the last join came to is not said any more */
void WiFiForget(void) { join_failed = join_verified = 0; }
int WiFiLeave(struct SDIO *sdio)
{
    int result;

    lock();
    join_active = join_pending = wifi_link = associated = keys_ready = 0;
    current_ssid_len = 0; current_rssi = WIFI_RSSI_UNKNOWN;
    result = command(sdio, BRCMF_C_DISASSOC, 1, NULL, 0, 0);
    unlock();
    kprintf("[WiFi] left the network\n");
    return result;
}

/* An Ethernet frame to the network. 0 if it went to the chip */
int WiFiSend(struct SDIO *sdio, const uint8_t *data, uint32_t length)
{
    uint8_t *f = sdio->s_TXBuffer;
    const uint32_t total = HEADER + 4 + length;

    if (!wifi_link || length < 14 || length > 1514)
        return -1;
    lock();
    if (wait_credit(sdio, 1) || !wifi_link) { unlock(); return -1; }
    put16(f, total);
    put16(f + 2, ~total);
    f[4] = sdio->s_TXSeq++;
    f[5] = CH_DATA;
    f[6] = 0;
    f[7] = HEADER;
    for (int i = 8; i < HEADER; i++) f[i] = 0;
    f[HEADER] = 0x20;                                               /* BDC version 2 */
    f[HEADER + 1] = f[HEADER + 2] = f[HEADER + 3] = 0;
    for (uint32_t i = 0; i < length; i++) f[HEADER + 4 + i] = data[i];
    for (uint32_t i = total; i < ((total + 3) & ~3u); i++) f[i] = 0;
    sdio->SendPKT(f, total, sdio);
    const int failed = sdio->IsError(sdio);
    unlock();
    return failed ? -1 : 0;
}

/* The oldest frame received, into data (1514 bytes). Its length, 0 if there is none */
uint32_t WiFiReceive(uint8_t *data)
{
    uint32_t n;

    if (rx_tail == __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE))
        return 0;
    n = rx_ring[rx_tail].length;
    for (uint32_t i = 0; i < n; i++) data[i] = rx_ring[rx_tail].data[i];
    __atomic_store_n(&rx_tail, (rx_tail + 1) % RX_FRAMES, __ATOMIC_RELEASE);
    return n;
}

/* A frame for the guest which did not come from the chip (test bench: the network made up in boards/wifi_port.c) */
void WiFiInject(const uint8_t *data, uint32_t length)
{
    const uint32_t next = (rx_head + 1) % RX_FRAMES;

    if (length >= 14 && length <= 1514 && next != __atomic_load_n(&rx_tail, __ATOMIC_ACQUIRE)) {
        rx_ring[rx_head].length = length;
        for (uint32_t i = 0; i < length; i++) rx_ring[rx_head].data[i] = data[i];
        __atomic_store_n(&rx_head, next, __ATOMIC_RELEASE);
    }
}

/* Level, not an edge: a guest can sleep between checks without acknowledging a packet. */
int WiFiPending(void)
{
    return __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&rx_tail, __ATOMIC_ACQUIRE);
}

/* Called by the service core, never from a guest register read. */
int WiFiRefresh(struct SDIO *sdio)
{
    uint8_t rssi[4] = { 0 };
    int result = -1;
    lock();
    current_rssi = WIFI_RSSI_UNKNOWN;
    if (wifi_link) {
        result = command(sdio, BRCMF_C_GET_RSSI, 0, rssi, 0, sizeof(rssi));
        if (!result) { current_rssi = (int32_t)get32(rssi); }
    }
    unlock();
    return result;
}

/* A snapshot of the cache: the flags as they are, the list of networks whole. Never waits for the bus. */
int WiFiStatus(uint8_t *buffer)
{
    for (unsigned i = 0; i < WIFI_STATUS_SIZE; i++) { buffer[i] = 0; }
    put_be(buffer, 1);
    put_be(buffer + 4, (wifi_link ? WIFI_LINK : 0) | (scan_running ? WIFI_SCAN_BUSY : 0) |
           (scan_failed ? WIFI_SCAN_FAILED : 0) | (scan_truncated ? WIFI_SCAN_TRUNCATED : 0) |
           (join_pending ? WIFI_JOINING : 0) | (join_failed ? WIFI_JOIN_FAILED : 0) |
           (join_verified ? WIFI_VERIFIED : 0));
    put_be(buffer + 8, wifi_link ? current_rssi : WIFI_RSSI_UNKNOWN);
    put_be(buffer + 12, wifi_link ? current_ssid_len : 0);
    if (wifi_link) {
        for (unsigned i = 0; i < current_ssid_len; i++) { buffer[16 + i] = current_ssid[i]; }
    }
    cache_lock();
    put_be(buffer + 48, scan_count);
    for (unsigned i = 0; i < scan_count; i++) {
        for (unsigned j = 0; j < WIFI_STATUS_ENTRY; j++) {
            buffer[WIFI_STATUS_HEADER + i * WIFI_STATUS_ENTRY + j] = scan_cache[i][j];
        }
    }
    cache_unlock();
    return 0;
}
