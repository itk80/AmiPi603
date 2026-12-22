/* SPDX-License-Identifier: MPL-2.0 */
/* Network names and keys below are synthetic protocol fixtures, not real credentials. */
/* Actual control/port code with a fake SDIO FIFO and guest page map; no radio or network. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "devicetree.h"
static uint32_t clock_ms;
static uint32_t test_clock(void) { return clock_ms++; }
#define frame sdpcm_frame
#include "control.inc"
#undef frame
static int irq_line, irq_changes;
void BPPCNetIRQ(int on) { irq_line = on; irq_changes++; }
static uint64_t port_ms;
static uint64_t port_ticks(void) { return port_ms; }
#define PORT_TEST_TICKS port_ticks
#include "port.inc"
#include "credentials.inc"

static struct SDIO radio;
static uint8_t tx[65536], rx[65536], fifo[64][2048], sent[2048], pages[8192];
static unsigned sizes[64], in, out, position, sends, data_sends, sent_size;
static int missing_page, bus_error, join_mode, fail_cmd, suppress_reply;
static struct Chip chip;
static const char *fail_var;
static of_node_t node;
static of_property_t ssid_prop, psk_prop, fake_prop;
static int have_ssid, have_psk, have_fake;
#ifndef BCM2712                 /* the Pi 5 port has no Genet: it defines these away itself */
uint8_t genet_mac[6];
volatile uint8_t net_wired_link, net_wired_guest;
#endif

void kprintf(const char *fmt, ...) { (void)fmt; }
void delay_us(ULONG us, struct WiFiBase *base) { (void)base; clock_ms += (us + 999) / 1000; }
struct SDIO *WiFiStart(void) { return &radio; }
#ifndef BCM2712
int GenetStart(void) { return 0; }
int GenetLink(void) { return net_wired_link; }
int GenetSend(const uint8_t *p, uint32_t n) { (void)p; (void)n; return 0; }
uint32_t GenetReceive(uint8_t *p) { (void)p; return 0; }
void NetWiredService(void) {}
#endif
void *PPCMMUHostAddress(uint32_t ea, int write)
{
    (void)write;
    if (ea < 0x1000 || ea >= 0x3000 || (missing_page && ea >= 0x2000)) return NULL;
    return pages + ea - 0x1000;
}
of_node_t *dt_find_node(const char *name) { assert(!strcmp(name, "/emu68")); return &node; }
of_property_t *dt_find_property(of_node_t *n, const char *name)
{
    assert(n == &node);
    if (!strcmp(name, "wifi-ssid")) return have_ssid ? &ssid_prop : NULL;
    if (!strcmp(name, "wifi-psk")) return have_psk ? &psk_prop : NULL;
    if (!strcmp(name, "wifi-fake")) return have_fake ? &fake_prop : NULL;
    return NULL;
}
static int io_error(struct SDIO *s) { (void)s; return bus_error; }
static uint8_t *packet(unsigned channel, unsigned n)
{
    assert(in - out < 64 && n >= 12 && n <= 2048);
    uint8_t *p = fifo[in % 64];
    memset(p, 0, 2048);
    sizes[in++ % 64] = (n + 3) & ~3u;
    put16(p, n); put16(p + 2, ~n); p[5] = channel; p[7] = 12;
    p[9] = radio.s_TXSeq + 8;
    return p;
}
static void emit(unsigned type, unsigned status, unsigned flags)
{
    uint8_t *p = packet(CH_EVENT, 16 + sizeof(struct event));
    p[12] = 0x20;
    struct event *e = (void *)(p + 16);
    uint8_t *raw = (void *)e;
    raw[12] = 0x88; raw[13] = 0x6c;
    e->oui[1] = 0x10; e->oui[2] = 0x18;
    raw[23] = 1; raw[27] = flags;
    put_be((void *)&e->type, type); put_be((void *)&e->status, status);
}
static void recv_packet(UBYTE *p, ULONG n, struct SDIO *s)
{
    (void)s;
    n = (n + 3) & ~3u;
    if (out == in) { memset(p, 0, n); return; }
    unsigned slot = out % 64;
    unsigned remaining = sizes[slot] - position;
    /* The initial 16-byte read can include padding of a 12-byte credit-only frame. */
    unsigned copy_n = remaining < n ? remaining : n;
    memcpy(p, fifo[slot] + position, copy_n);
    if (copy_n < n) memset(p + copy_n, 0, n - copy_n);
    position += copy_n;
    if (position == sizes[slot]) { out++; position = 0; }
}
static uint8_t chip_mac[6] = { 2, 0, 0, 0, 0, 1 };
static unsigned mac_sets;
static void send_packet(UBYTE *p, ULONG n, struct SDIO *s)
{
    sends++;
    if ((p[5] & 15) == CH_DATA) {
        memcpy(sent, p, (n + 3) & ~3u); sent_size = n; data_sends++; return;
    }
    unsigned cmd = get32(p + 12), bytes = get32(p + 16);
    int set = get16(p + 20) & BCDC_DCMD_SET;
    int error = (int)cmd == fail_cmd || (cmd == BRCMF_C_SET_VAR && fail_var &&
                !strcmp((char *)p + 28, fail_var));
    if (cmd == BRCMF_C_SET_WSEC_PMK) {
        assert(get16(p + 28) == 8 && get16(p + 30) == 1);
        assert(!memcmp(p + 32, "test-key", 8)); /* synthetic fixture, never a real credential */
    }
    if (suppress_reply) return;
    uint8_t *r = packet(CH_CONTROL, 28 + (set ? 0 : bytes));
    memcpy(r + 12, p + 12, 16);
    if (error) { put16(r + 20, BCDC_DCMD_ERROR); put32(r + 24, (uint32_t)-23); }
    if (!set && cmd == BRCMF_C_GET_RSSI) put32(r + 28, (uint32_t)-42);
    if (!error && cmd == BRCMF_C_SET_VAR && !strcmp((char *)p + 28, "cur_etheraddr")) { memcpy(chip_mac, p + 42, 6); mac_sets++; }
    if (!error && cmd == BRCMF_C_GET_VAR && !strcmp((char *)p + 28, "cur_etheraddr")) memcpy(r + 28, chip_mac, 6);
    if (!error && cmd == BRCMF_C_SET_SSID) {
        if (join_mode == 1) emit(BRCMF_E_LINK, 0, 1);
        if (join_mode == 2) { emit(BRCMF_E_LINK, 0, 1); emit(BRCMF_E_PSK_SUP, 6, 0); }
        if (join_mode == 3) { emit(BRCMF_E_PSK_SUP, 6, 0); emit(BRCMF_E_LINK, 0, 1); }
    }
    (void)s;
}
static void reset_test(void)
{
    memset(&radio, 0, sizeof(radio)); radio.s_TXBuffer = tx; radio.s_RXBuffer = rx;
    radio.SendPKT = send_packet; radio.RecvPKT = recv_packet; radio.IsError = io_error;
    memset(&chip, 0, sizeof(chip)); radio.s_Chip = &chip;
    radio.s_MaxTXSeq = 8;
    in = out = position = sends = data_sends = clock_ms = 0;
    join_mode = fail_cmd = bus_error = missing_page = suppress_reply = 0; fail_var = NULL;
    rx_head = rx_tail = 0; wifi_link = join_active = associated = keys_ready = tx_flow = 0;
    scan_count = scan_truncated = scan_failed = scan_running = 0;
    join_pending = join_failed = join_verified = 0; want_set = 0; tried_at = 0; port_ms = 0;
    wifi_busy = 0; held = requested = state = 0; fake = wired = 0; sdio = NULL;
    current_ssid_len = 0; current_rssi = WIFI_RSSI_UNKNOWN;
}
static void init_errors(void)
{
    static uint8_t clm[4];
    reset_test(); chip.c_CLMBase = clm; chip.c_CLMSize = sizeof(clm); fail_var = "clmload";
    assert(WiFiControlInit(&radio) == -1);
    reset_test(); fail_var = "event_msgs"; assert(WiFiControlInit(&radio) == -1);
    reset_test(); fail_cmd = BRCMF_C_UP; assert(WiFiControlInit(&radio) == -1);
    reset_test(); suppress_reply = 1;
    uint8_t value[4] = {1,2,3,4};
    assert(command(&radio, BRCMF_C_GET_RSSI, 0, value, 0, 4) == -1 && answer == NULL);
    uint8_t *r = packet(CH_CONTROL, 32); put16(r + 22, command_id); put32(r + 28, 99);
    WiFiPoll(&radio); assert(value[0] == 1 && value[3] == 4);
    puts("PASS init failures/late control reply");
}
static void joins(void)
{
    reset_test();
    assert(WiFiJoin(&radio, "lab", NULL) == -1 && !wifi_link); /* no LINK event */
    join_mode = 1; assert(WiFiJoin(&radio, "lab", NULL) == 0 && wifi_link);
    emit(BRCMF_E_DEAUTH_IND, 0, 0); WiFiPoll(&radio); assert(!wifi_link);
    join_mode = 2; assert(!WiFiJoin(&radio, "lab", "test-key") && wifi_link);
    emit(BRCMF_E_DISASSOC_IND, 0, 0); WiFiPoll(&radio); assert(!wifi_link);
    join_mode = 3; assert(!WiFiJoin(&radio, "lab", "test-key") && wifi_link);
    assert(!WiFiRefresh(&radio) && current_rssi == -42);
    uint8_t status[WIFI_STATUS_SIZE]; assert(!WiFiStatus(status));
    assert(get_be(status, 4) == 1 && get_be(status + 12, 4) == 3 && !memcmp(status + 16, "lab", 3));
    assert((int32_t)get_be(status + 8, 4) == -42);
    emit(BRCMF_E_PSK_SUP, 4, 0); WiFiPoll(&radio); assert(!wifi_link);
    const int commands[] = {BRCMF_C_SET_WSEC, BRCMF_C_SET_WSEC_PMK, BRCMF_C_SET_INFRA,
                           BRCMF_C_SET_AUTH, 165, BRCMF_C_SET_SSID};
    for (unsigned i = 0; i < sizeof(commands)/sizeof(*commands); i++) {
        fail_cmd = commands[i];
        assert(WiFiJoin(&radio, "lab", "test-key") == -1 && !wifi_link && !join_active);
    }
    fail_cmd = 0;
    const char *vars[] = {"bsscfg:sup_wpa", "bsscfg:sup_wpa2_eapver", "bsscfg:sup_wpa_tmo"};
    for (unsigned i = 0; i < 3; i++) {
        fail_var = vars[i]; assert(WiFiJoin(&radio, "lab", "test-key") == -1 && !wifi_link);
    }
    fail_var = NULL;
    unsigned before = sends;
    assert(WiFiJoin(&radio, "", NULL) == -1);
    assert(WiFiJoin(&radio, "123456789012345678901234567890123", "short") == -1);
    assert(WiFiJoin(&radio, "12345678901234567890123456789012345", NULL) == -1);
    assert(before == sends);
    have_ssid = have_psk = 1; ssid_prop = (of_property_t){4, "lab"}; psk_prop = (of_property_t){1, ""};
    assert(WiFiJoinConfig(&radio) == -1 && before == sends);
    char unterminated[4] = {'l','a','b','x'}; ssid_prop.op_value = unterminated;
    have_psk = 0; assert(WiFiJoinConfig(&radio) == -1 && before == sends);
    ssid_prop.op_value = "lab"; join_mode = 1; assert(!WiFiJoinConfig(&radio));
    puts("PASS join/security/events/config/status");
}
static void frames(void)
{
    reset_test();
    uint8_t data[1514], received[1514]; memset(data, 0x5a, sizeof(data));
    wifi_link = 1;
    radio.s_TXSeq = radio.s_MaxTXSeq = 255;
    assert(WiFiSend(&radio, data, 14) == -1 && !data_sends); /* no credit */
    uint8_t *credit = packet(CH_CONTROL, 12); credit[9] = 1;
    assert(!WiFiSend(&radio, data, 15) && data_sends == 1 && radio.s_TXSeq == 0);
    assert(sent_size == 31 && sent[4] == 255 && sent[5] == CH_DATA && sent[7] == 12);
    assert(sent[12] == 0x20 && !sent[15] && !memcmp(sent + 16, data, 15) && !sent[31]);
    tx_flow = 1; assert(WiFiSend(&radio, data, 14) == -1 && data_sends == 1);
    tx_flow = 0; bus_error = 1; assert(WiFiSend(&radio, data, 14) == -1); bus_error = 0;
    uint8_t f[64] = {0}; put16(f, 38); put16(f + 2, ~38); f[5] = CH_DATA; f[7] = 12;
    f[12] = 0x20; f[15] = 2; memcpy(f + 24, data, 14);
    assert(sdpcm_frame(&radio, f, 38) == 38 && WiFiReceive(received) == 14 && !memcmp(data, received, 14));
    f[12] = 0x10; sdpcm_frame(&radio, f, 38); assert(!WiFiPending());
    f[12] = 0x20; f[14] = 1; sdpcm_frame(&radio, f, 38); assert(!WiFiPending());
    f[14] = 0; f[15] = 255; sdpcm_frame(&radio, f, 38); assert(!WiFiPending());
    f[15] = 2; assert(!sdpcm_frame(&radio, f, 37));
    f[7] = 0; assert(!sdpcm_frame(&radio, f, 38)); f[7] = 12;
    uint8_t *g = packet(CH_GLOM, 52); memcpy(g + 12, f, 38);
    WiFiPoll(&radio); assert(WiFiReceive(received) == 14);
    g = packet(CH_GLOM, 32); memcpy(g + 12, f, 20); WiFiPoll(&radio); assert(!WiFiPending());
    for (unsigned i = 0; i < RX_FRAMES + 8; i++) { data[0] = i; WiFiInject(data, 14); }
    for (unsigned i = 0; i < RX_FRAMES - 1; i++) { assert(WiFiReceive(received) == 14 && received[0] == i); }
    assert(!WiFiPending());
    puts("PASS SDPCM/BDC/credits/glom/ring");
}
static void scans(void)
{
    reset_test();
    uint8_t raw[sizeof(struct event) + 12 + 128] = {0}; struct event *e = (void *)raw;
    raw[12] = 0x88; raw[13] = 0x6c; raw[21] = 0x10; raw[22] = 0x18;
    /* OUI is bytes 19..21, user subtype bytes 22..23. */
    raw[19] = 0; raw[20] = 0x10; raw[21] = 0x18; raw[22] = 0; raw[23] = 1;
    put_be((void *)&e->type, BRCMF_E_ESCAN_RESULT); put_be((void *)&e->status, 8);
    put_be((void *)&e->datalen, 140);
    uint8_t *d = raw + sizeof(*e), *b = d + 12;
    put16(d + 10, 1); put32(b + 4, 128); b[18] = 3; memcpy(b + 19, "lab", 3);
    b[88] = 6; put16(b + 78, (uint16_t)-55);
    event(e, sizeof(raw)); assert(scan_count == 1 && !scan_cache[0][6]);
    /* One entry per name: a weaker access point of the network is left out, a stronger one takes the entry */
    b[8] = 9; put16(b + 78, (uint16_t)-70); event(e, sizeof(raw));
    assert(scan_count == 1 && scan_cache[0][0] == 0 && (int32_t)get_be(scan_cache[0] + 8, 4) == -55);
    b[8] = 7; b[88] = 11; put16(b + 78, (uint16_t)-40); put16(b + 16, 0x10); event(e, sizeof(raw));
    assert(scan_count == 1 && scan_cache[0][0] == 7 && scan_cache[0][6] == 0x80 && scan_cache[0][7] == 11);
    assert((int32_t)get_be(scan_cache[0] + 8, 4) == -40);
    b[18] = 0; event(e, sizeof(raw)); assert(scan_count == 1);                 /* a hidden name */
    b[18] = 3; b[19] = 0; event(e, sizeof(raw)); assert(scan_count == 1);
    for (unsigned i = 0; i <= WIFI_STATUS_NETWORKS; i++) { b[19] = 'A' + i; event(e, sizeof(raw)); }
    assert(scan_count == WIFI_STATUS_NETWORKS && scan_truncated);
    memcpy(b + 19, "lab", 3);
    scan_count = 0; put32(b + 4, 0); event(e, sizeof(raw)); assert(!scan_count);
    put32(b + 4, 129); event(e, sizeof(raw)); assert(!scan_count);
    put32(b + 4, 128); put_be((void *)&e->datalen, 11); event(e, sizeof(raw)); assert(!scan_count);
    scan_running = 1; put_be((void *)&e->status, 0); put_be((void *)&e->datalen, 0);
    event(e, sizeof(*e)); assert(!scan_running && !scan_failed);
    /* A scan which is only started ends with its last event, or after ten seconds */
    assert(!WiFiScanStart(&radio) && scan_running && !wifi_busy);
    WiFiPoll(&radio); assert(scan_running);
    clock_ms += 10001; WiFiPoll(&radio); assert(!scan_running && scan_failed);
    puts("PASS bounded scan/cache/terminal event");
}
static unsigned reg(unsigned off, int write, unsigned v) { return WiFiPort(off, 4, write, v); }
static void guest(void)
{
    reset_test(); have_fake = 1;
    assert(!reg(0x18, 1, 1)); assert(WiFiService()); assert(reg(4, 0, 0) == (ST_THERE | ST_LINK));
    assert(reg(0x1c, 0, 0) == 15);
    uint8_t data[42]; memset(data, 0xa5, sizeof(data)); WiFiInject(data, sizeof(data));
    assert(reg(4, 0, 0) & ST_RX);
    reg(0x10, 1, 0x1ff8); missing_page = 1;
    assert(reg(0x18, 1, 3) == 1 && (reg(4, 0, 0) & ST_RX));
    /* A status command and then a TX cannot overwrite the held receive frame. */
    reg(0x10, 1, 0x1100); assert(!reg(0x18, 1, 4)); assert(get_be(pages + 256, 4) == 1);
    memset(pages + 256, 0xcc, 42); reg(0x14, 1, 42); assert(!reg(0x18, 1, 2));
    reg(0x10, 1, 0x1ff8); missing_page = 0; assert(!reg(0x18, 1, 3));
    assert(reg(0x14, 0, 0) == 42 && !memcmp(pages + 4088, data, 42));
    assert(!(reg(4, 0, 0) & ST_RX));
    assert(reg(0x18, 1, 5) == 2); /* no scan on wired/fake */
    /* Fake ARP and ICMP, including malformed IPv4 IHL. */
    memset(data, 0, sizeof(data)); data[12] = 8; data[13] = 6; data[21] = 1;
    fake_answer(data, sizeof(data)); assert(WiFiReceive(data) == 42 && data[21] == 2);
    memset(data, 0, sizeof(data)); data[12] = 8; data[14] = 0x45; data[17] = 28;
    data[23] = 1; data[34] = 8; fake_answer(data, 42); assert(WiFiReceive(data) == 42 && data[34] == 0);
    data[14] = 0x4f; data[34] = 8; fake_answer(data, 42); assert(!WiFiPending());
    sdio = &radio;
    assert(!reg(0x18, 1, 6) && requested == 6);
    assert(reg(0x18, 1, 5) == 2); /* do not replace an outstanding request */
    assert(!reg(0x18, 1, 4) && (pages[4088 + 7] & WIFI_WORK_BUSY));
    assert(WiFiService() && !requested && current_rssi == -42);
    wifi_busy = 1; assert(!reg(0x18, 1, 4)); wifi_busy = 0;      /* the status does not wait for the bus */
    puts("PASS fake port/RX level/held frame/status/ARP/ICMP");
}
/* Interrupt of the port: level while asked for and a frame waits; dropped when nobody answers */
static void interrupt(void)
{
    uint8_t data[42]; memset(data, 0x5a, sizeof(data));
    reset_test(); have_fake = 1;
    assert(!reg(0x18, 1, 1)); assert(WiFiService());
    while (WiFiReceive(data)) { }
    irq_armed = irq_on = irq_failures = 0; irq_line = 0;
    WiFiInject(data, sizeof(data)); WiFiIRQPoll(); assert(!irq_line);           /* not asked for */
    reg(0x20, 1, 1); assert(irq_line && reg(0x20, 0, 0) == 3);                  /* asked for: at once */
    reg(0x20, 1, 0); assert(!irq_line && reg(0x20, 0, 0) == 0);                 /* the handler takes it back */
    assert(WiFiReceive(data) == 42);
    reg(0x20, 1, 1); assert(!irq_line);                                         /* nothing waits */
    WiFiInject(data, sizeof(data)); WiFiIRQPoll(); assert(irq_line);            /* a frame arrives */
    reg(0x20, 1, 0); assert(WiFiReceive(data) == 42);
    for (int i = 0; i < 3; i++) {                                               /* a guest which never answers */
        assert(reg(0x1c, 0, 0) == 15);
        WiFiInject(data, sizeof(data)); irq_armed = 1; WiFiIRQPoll(); assert(irq_line);
        port_ms += 30; WiFiIRQPoll(); assert(!irq_line && !irq_armed);
        assert(WiFiReceive(data) == 42);
    }
    assert(reg(0x1c, 0, 0) == 11);
    reg(0x20, 1, 1); assert(!irq_line && !reg(0x20, 0, 0));
    irq_failures = 0;
    puts("PASS port interrupt: level, take back, no answer");
}
/* The guest names the network: commands 7 and 8, the status, a network which goes away */
static unsigned flags(void)
{
    reg(0x10, 1, 0x1100); assert(!reg(0x18, 1, 4));
    return get_be(pages + 256 + 4, 4);
}
static void put_join(const char *name, const char *key)
{
    memset(pages + 512, 0, WIFI_JOIN_SIZE);
    pages[512] = strlen(name); pages[513] = strlen(key);
    memcpy(pages + 514, name, strlen(name)); memcpy(pages + 546, key, strlen(key));
    reg(0x10, 1, 0x1200); reg(0x14, 1, WIFI_JOIN_SIZE);
}
static void guest_join(void)
{
    /* A radio without a network in the boot configuration is there, and waits */
    reset_test(); sdio = &radio; state = ST_THERE;
    assert(!(flags() & (WIFI_KNOWN | WIFI_LINK | WIFI_JOINING)));
    put_join("lab", "short"); assert(reg(0x18, 1, 7) == 2 && !requested && !want_set);
    put_join("", ""); assert(reg(0x18, 1, 7) == 2 && !requested);
    put_join("lab", "test-key"); reg(0x14, 1, 97); assert(reg(0x18, 1, 7) == 2 && !requested);
    put_join("lab", "test-key"); reg(0x10, 1, 0x1ff8); missing_page = 1;
    assert(reg(0x18, 1, 7) == 1 && !requested); missing_page = 0; reg(0x10, 1, 0x1200);
    /* The request only starts the join: the status tells the rest */
    join_mode = 0; assert(!reg(0x18, 1, 7) && requested == 7 && want_set);
    assert(reg(0x18, 1, 5) == 2);
    assert(WiFiService() && !requested && join_pending && !wifi_busy);
    assert((flags() & (WIFI_KNOWN | WIFI_JOINING | WIFI_JOIN_FAILED | WIFI_RADIO)) == (WIFI_KNOWN | WIFI_JOINING | WIFI_RADIO));
    clock_ms += 12001; WiFiService();
    assert((flags() & (WIFI_JOINING | WIFI_JOIN_FAILED | WIFI_VERIFIED)) == WIFI_JOIN_FAILED);
    /* It is tried again, but not at once */
    unsigned before = sends; WiFiService(); assert(sends == before);
    join_mode = 2; port_ms += 15000; WiFiService(); assert(sends > before);
    WiFiService(); assert(wifi_link);
    assert((flags() & (WIFI_LINK | WIFI_JOINING | WIFI_JOIN_FAILED | WIFI_VERIFIED)) == (WIFI_LINK | WIFI_VERIFIED));
    /* The network goes away and comes back */
    emit(BRCMF_E_DEAUTH_IND, 0, 0); WiFiService(); assert(!wifi_link);
    port_ms += 15000; WiFiService(); WiFiService(); assert(wifi_link);
    /* Leave: the network is forgotten, nothing joins it again */
    assert(!reg(0x18, 1, 8) && requested == 8 && !want_set);
    assert(WiFiService() && !wifi_link && !requested);
    before = sends; port_ms += 60000; WiFiService(); assert(sends == before);
    assert(!(flags() & (WIFI_KNOWN | WIFI_LINK | WIFI_JOINING | WIFI_JOIN_FAILED | WIFI_VERIFIED)));
    /* An open network */
    put_join("cafe", ""); join_mode = 1; assert(!reg(0x18, 1, 7)); WiFiService(); WiFiService();
    assert(wifi_link && current_ssid_len == 4 && !want_psk[0]);
    puts("PASS guest join/leave/status flags/rejoin");
}
#ifdef BCM2712
/* Raspberry Pi 5: the cable and the radio behind one port. The cable is a stub here. */
static uint32_t cable_link, cable_calls[2];
static const uint8_t cable_mac[6] = { 2, 0, 0, 0, 0, 0x55 }, own_mac[6] = { 2, 0, 0, 0, 0, 1 };
uint32_t pi5_eth_link(void) { return cable_link; }
uint32_t pi5_eth_port(uint32_t offset, int size, int write, uint32_t value)
{
    (void)size; (void)value;
    if (write) { cable_calls[1]++; return 0; }
    cable_calls[0]++;
    return offset == 0x04 ? 1 | (cable_link ? 2 : 0) : offset == 0x08 ? 0x02000000 : offset == 0x0c ? 0x00550000 : 0;
}
static unsigned net(unsigned off, int write, unsigned v) { return pi5_net_port(off, 4, write, v); }
static void pi5(void)
{
    reset_test(); sdio = &radio; state = ST_THERE; pi5_net_cable = 1; memcpy(chip_mac, own_mac, 6); mac_sets = 0;
    memcpy(wifi_station, cable_mac, 6); cable_up = cable_down = 0; own_address = 0;
    assert(!WiFiControlInit(sdio) && !memcmp(wifi_mac, own_mac, 6));
    /* The guest sees one port with the address of the cable; the radio has no interrupt here */
    cable_link = 1;
    assert(net(0x1c, 0, 0) == (1 | 2 | 8) && net(0x08, 0, 0) == 0x02000000 && net(0x0c, 0, 0) == 0x00550000);
    assert((net(0x04, 0, 0) & 3) == 3);
    /* A join beside the live cable: the passphrase is checked with the address of the chip, then the radio leaves */
    WiFiService();              /* the cable is seen, and has been there for a while when the join comes */
    put_join("lab", "test-key"); join_mode = 2; assert(!net(0x18, 1, 7) && want_set);
    port_ms += 5000; WiFiService(); WiFiService();
    assert(!memcmp(chip_mac, own_mac, 6) && own_address);
    WiFiService(); assert(!wifi_link);
    assert((flags() & (WIFI_KNOWN | WIFI_VERIFIED | WIFI_LINK | WIFI_JOINING)) == (WIFI_KNOWN | WIFI_VERIFIED));
    unsigned before = sends; port_ms += 60000; WiFiService(); assert(sends == before);   /* and stays away */
    /* The cable goes: after a moment the radio joins with the address of the cable and carries the frames */
    cable_link = 0; WiFiService(); assert(sends == before);
    port_ms += 1500; WiFiService(); WiFiService();
    assert(wifi_link && !own_address && !memcmp(chip_mac, cable_mac, 6));
    assert((net(0x04, 0, 0) & 3) == 3);
    unsigned writes = cable_calls[1]; reg(0x14, 1, 60);
    before = data_sends; assert(!net(0x18, 1, 2) && data_sends == before + 1 && cable_calls[1] == writes);
    /* The cable comes back and stays for two seconds: the radio leaves, the frames go by cable */
    cable_link = 1; WiFiService(); assert(wifi_link);
    port_ms += 2000; WiFiService(); assert(!wifi_link);
    before = data_sends; net(0x18, 1, 2); assert(data_sends == before && cable_calls[1] > writes);
    /* The cable is pulled while a join only checks the passphrase: that join cannot carry frames, once more */
    reset_test(); sdio = &radio; state = ST_THERE; cable_up = cable_down = 0; own_address = 0; cable_link = 1;
    put_join("lab", "test-key"); join_mode = 0; assert(!net(0x18, 1, 7));
    WiFiService(); assert(join_pending && own_address && !memcmp(chip_mac, own_mac, 6));
    cable_link = 0; emit(BRCMF_E_LINK, 0, 1); emit(BRCMF_E_PSK_SUP, 6, 0); WiFiService(); WiFiService();
    assert(!wifi_link);
    join_mode = 2; port_ms += 1500; WiFiService(); WiFiService();
    assert(wifi_link && !own_address && !memcmp(chip_mac, cable_mac, 6));
    /* A chip which refuses another address does not join beside the cable at all */
    reset_test(); sdio = &radio; state = ST_THERE; cable_up = cable_down = 0; own_address = 0; cable_link = 1;
    fail_var = "cur_etheraddr"; put_join("lab", "test-key"); join_mode = 2; assert(!net(0x18, 1, 7));
    before = data_sends; WiFiService(); WiFiService(); assert(!wifi_link && !join_pending);
    fail_var = NULL;
    puts("PASS Pi 5: one port, passphrase check with the chip's address, cable first, hand-over both ways");
}
/* guest(), guest_join() and interrupt() are about the port of the Pi 4 (its interrupt, its capabilities) */
int main(void) { (void)guest; (void)guest_join; (void)interrupt; init_errors(); joins(); frames(); scans(); pi5(); return 0; }
#else
int main(void) { init_errors(); joins(); frames(); scans(); guest(); guest_join(); interrupt(); return 0; }
#endif
