/*
    AmiPi603 on the Pi 5: fault reports, the monitor port and the start of the HDMI surface.
    Part of support_bcm2712.c, which includes it; apart from it so that Emu68's own file stays close to Emu68's.

    This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0. If a copy of the MPL was not
    distributed with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#if PPC_BOARD
void pi5_fault_poll(void)
{
#if PI5_WATCH_HOST
    extern void pi5_watch_send(const uint32_t *);
    extern void pi5_watch_comp(uint32_t *);
    extern unsigned pi5_watch_gpu(void);
    uint64_t beat=__atomic_load_n(&ppc_heartbeat.ticks,__ATOMIC_ACQUIRE);
    uint64_t now=bcm2712_cntpct(), freq=bcm2712_cntfrq();
    uint32_t fields[11];
    fields[0]=beat && freq && now>=beat ? (now-beat)*1000/freq : UINT32_MAX;
    fields[1]=(ppcHostFaults()<<8) |
        (__atomic_load_n(&ppc_heartbeat.paused,__ATOMIC_RELAXED) ? 2 : 0) |
        ((__atomic_load_n(&ppc_heartbeat.msr,__ATOMIC_RELAXED)>>15)&1);
    fields[2]=__atomic_load_n(&watch_frames,__ATOMIC_RELAXED);
    pi5_watch_comp(fields+3);
    fields[10]=pi5_watch_gpu();
#if PI5_CONSOLE_MAC
    extern void SDState(uint32_t *);
    extern void BPPCState(uint32_t *);
    uint32_t sd[2], board[8];
    SDState(sd);
    BPPCState(board);
    uint32_t info[CON_META]={
        freq ? now/freq : 0,
        __atomic_load_n(&ppc_heartbeat.pc,__ATOMIC_RELAXED),
        sd[0], board[2], board[4], (uint32_t)bcm2712_temp_mc(),
        bcm2712_fan_info(0x6c), bcm2712_fan_info(0x7c),
        bcm2712_fan_info(0x9c), __atomic_load_n(&console_ring.dropped,__ATOMIC_RELAXED)
    };
    for (unsigned i=0;i<CON_META;++i) consoleWord(pi5_console_tail+4*i,info[i]);
    consoleBatch(&console_ring,pi5_console_tail+CON_META*4);
#endif
    pi5_watch_send(fields);
#endif
#if PI5_DIAG_HDMI
    if (!__atomic_test_and_set(&screen_busy, __ATOMIC_ACQUIRE)) {
        pi5_screen_sample();
        __atomic_clear(&screen_busy, __ATOMIC_RELEASE);
    }
#endif
#if PI5_CONSOLE_MAC
    /* The faulting core is parked. Never access ELR in the vector itself. */
    static unsigned seen;
    extern char __bootstrap_start[];
    extern void __vectors_start(void);
    for (unsigned core=0; core<4; ++core) {
        struct HostFault *rec = &host_fault[4+core];
        if ((seen & (1u<<core)) || __atomic_load_n(&rec->claimed, __ATOMIC_ACQUIRE)!=2) continue;
        seen |= 1u<<core;
        uint32_t insn;
        if (pi5TextWord(rec->elr, (uintptr_t)__bootstrap_start, (uintptr_t)&__vectors_start, &insn)) {
            char line[96];
            char *out=diagHex(line, "\n[HOST-TEXT] core=", core, 1);
            out=diagHex(out, " ELR=", rec->elr, 16);
            out=diagHex(out, " word=", insn, 8);
            *out++='\n';
            diagLog(line, out-line);
        }
    }
#endif
    static uint32_t consumed;
    uint32_t end = __atomic_load_n(&log_total, __ATOMIC_ACQUIRE);
    if (end - consumed > LOG_SIZE) consumed = end - LOG_SIZE;
    while (consumed != end) {
        uint8_t ch = __atomic_exchange_n(&log_ring[consumed % LOG_SIZE], 0, __ATOMIC_ACQUIRE);
        if (!ch) break; /* Producer still filling this line. */
        ++consumed;
#if PI5_CONSOLE_MAC
        /* Only the diagnostic ring writes these two kinds of records. */
        static struct ConsoleLine diag;
        if (ch=='\n') {
            if (diag.used) consolePush(&console_ring,&diag);
            diag.used=0;
        } else consoleChar(&diag,ch);
#endif
        bcm2712_tele_putc(ch);
        mon_put((char)ch);
    }
}
#endif

#if PPC_BOARD
/*
    Monitor port 0x0400 (PiMon, AmiPi603Update): the registers of the Pi 4 (src/raspi/rc.c, MonitorPort), here from
    the VideoCore mailbox of the Pi 5 and a 64 KiB ring of everything the firmware logs. No log of the run before.
*/
#define MON_LOG_SIZE 65536
static uint8_t mon_log[MON_LOG_SIZE];
static volatile uint32_t mon_log_total;
static uint32_t mon[8];
static volatile uint8_t mon_asked;

static void mon_put(char c)
{
    const uint32_t at = __atomic_fetch_add(&mon_log_total, 1, __ATOMIC_RELAXED);
    mon_log[at % MON_LOG_SIZE] = c;
}

/* One mailbox property with two argument words: the first or the second word of the answer, 0 on failure */
static uint32_t mon_prop(uint32_t tag, uint32_t a, uint32_t b, int second)
{
    static const unsigned words = 8;
    const uint32_t req[8] = { words * 4u, 0u, tag, 8u, 0u, a, b, 0u };
    for (unsigned i = 0; i < words; ++i) wr32le(BCM2712_VPU_PROP_VA + i * 4u, req[i]);
#if PI5_PCM
    mbox_feed_pcm = 1;
#endif
    const bool ok = bcm2712_vpu_mbox_call();
#if PI5_PCM
    mbox_feed_pcm = 0;
#endif
    if (!ok) return 0;
    return rd32le(BCM2712_VPU_PROP_VA + (second ? 24u : 20u));
}

/* From the housekeeper: a new sample when the guest asked, at most two a second */
void pi5_monitor_service(void)
{
    static uint64_t last;
    if (!mon_asked) return;
    const uint64_t now = bcm2712_cntpct(), freq = bcm2712_cntfrq();
    if (last && now - last < freq / 2) return;
    last = now;
    mon[2] = (uint32_t)bcm2712_temp_mc();
    mon[3] = mon_prop(0x00030046u, 0, 0, 0);        /* throttled */
    mon[4] = mon_prop(0x00030002u, 3, 0, 1);        /* ARM clock set */
    mon[5] = mon_prop(0x00030047u, 3, 0, 1);        /* ARM clock measured */
    mon[6] = mon_prop(0x00030003u, 1, 0, 1);        /* core voltage */
    if (!mon[7]) mon[7] = mon_prop(0x00010002u, 0, 0, 0);  /* board revision */
    mon_asked = 0;
    __atomic_fetch_add(&mon[1], 1, __ATOMIC_RELEASE);
}

uint32_t MonitorPort(uint32_t offset, int size, int write, uint32_t value)
{
    extern const char _verstring_object[];
    const uint32_t r = (offset & 0xfc) >> 2;
    static uint32_t at;                                 /* one reader at a time */

    if (size != 4) return 0;
#if PI5_RTG
    if (r == 59) return write ? 0 : pi5_rtg_size();     /* the HDMI surface: width << 16 | height (0: not the guest's) */
    if (r == 60) {      /* a pixel of the HDMI surface as it is shown (for tests): write x << 16 | y, read 0x00RRGGBB */
        static uint32_t where;
        const uint32_t x = where >> 16, y = where & 0xffff;

        if (write) { where = value; return 0; }
        if (!screen.base || screen.bytes != 4 || x >= screen.width || y >= screen.height) return 0xff000000u;
        return __builtin_bswap32(*(volatile uint32_t *)(screen.base + y * screen.pitch + x * 4)) & 0xffffff;
    }
#endif
#if USER_HOST
    if (r == 61 || r == 62) {       /* the user-level host: the memory shared with it; asks for a run, tells how it went */
        extern uint32_t user_host_port(unsigned r, int write, uint32_t value);
        return user_host_port(r, write, value);
    }
#endif
    if (write) {
        if (r == 1) mon_asked = 1;
        if (r == 13) at = value;
        return 0;
    }
#if PI5_BLACKBOX
    if (r == 11) return 0x42425831;
    if (r == 14) return BB_R(rdbb.n);
    if (r == 15) return bb_waiters();
#endif
    if (r == 12) return mon_log_total;
    if (r == 13) {
        uint32_t word = 0;
        const uint32_t total = __atomic_load_n(&mon_log_total, __ATOMIC_ACQUIRE);
        if (total > MON_LOG_SIZE && at < total - MON_LOG_SIZE) at = total - MON_LOG_SIZE;
        for (int k = 0; k < 4; k++, at++) word = (word << 8) | (at < total ? mon_log[at % MON_LOG_SIZE] : 0);
        return word;
    }
    if (r == 0) return 0x41504d4e;                      /* APMN */
    if (r < 8) return __atomic_load_n(&mon[r], __ATOMIC_ACQUIRE);
    if (r == 8) return (uint32_t)(bcm2712_cntpct() / bcm2712_cntfrq());
    if (r == 9) {
#if PI5_ETH
        extern uint32_t pi5_eth_link(void);
        return pi5_eth_link();
#else
        return 0;
#endif
    }
    if (r == 10) return ppcHostFaults();

#if PI5_RAMPERF
    if (r >= 34 && r < 34 + RD_WORDS) return rd_get(r - 34);
#endif
    if (r == 32) return PPC_PAULA_CLOCK_HZ;
    if (r == 33) return AMIPI603_RELEASE;
    if (r >= 16 && r < 32) {
        uint32_t i = 0, word = 0;
        const uint32_t from = (r - 16) * 4;
        const char *text = _verstring_object;
        while (text[i] && i < from) i++;
        for (int k = 0; k < 4; k++) { word = (word << 8) | (uint8_t)text[i]; if (text[i]) i++; }
        return word;
    }
    return 0;
}
#endif

#if PPC_BOARD && PI5_DIAG_HDMI
static void pi5_screen_init(void)
{
    uint32_t reply[sizeof(pi5_fb_request) / sizeof(uint32_t)];
    for (unsigned i = 0; i < sizeof(reply) / sizeof(*reply); ++i)
        wr32le(BCM2712_VPU_PROP_VA + i * 4, pi5_fb_request[i]);
    if (!bcm2712_vpu_mbox_call()) return;
    for (unsigned i = 0; i < sizeof(reply) / sizeof(*reply); ++i)
        reply[i] = rd32le(BCM2712_VPU_PROP_VA + i * 4);
    uint32_t pa = pi5_fb_layout(&screen, reply);
    if (!pa) return;
    screen.base = (volatile uint8_t *)BCM2712_PA_TO_UNCACHED_KVA(pa);
    for (unsigned y = 0; y < reply[11]; ++y) {
        volatile uint32_t *line = (volatile uint32_t *)(screen.base + y * screen.pitch);
        for (unsigned x = 0; x < screen.pitch / 4; ++x) line[x] = 0;
    }
    pi5_status_line(&screen, 0, "AmiPi603  Pi 5  starting");
    kprintf("[HDMI] Pi 5 diagnostics %ux%u depth %u\n", reply[10], reply[11], reply[15]);
}
#endif

/* The GPU as it is after bcm2712_v3d_init(), whatever a job left it in: the SMS woken and reset as above (what
   Linux's v3d_reset_sms() does). No mailbox call: the clock stays.
   Limit: the reset line in PM_GRAFX is left alone. Pulsed without the bridge's handshake it stopped the machine
   at the first register read (cm5gl22). */
void bcm2712_v3d_reset(void) {
    const uintptr_t sms_ree = 0xf2c0c800ULL, sms_tee = 0xf2c0cc00ULL;

    wr32le(sms_tee, (1u << 29));
    for (int i = 0; i < 10000 && (rd32le(sms_tee) & 0xFu) != 0u; i++) bcm2712_udelay(10);
    wr32le(sms_ree, 0x4u);
    for (int i = 0; i < 10000; i++) {
        const uint32_t st = rd32le(sms_ree) & 0xFu;
        if (st != 1u && st != 2u) break;
        bcm2712_udelay(10);
    }
    dsb();
}
