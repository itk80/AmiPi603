/* This Source Code Form is subject to the Mozilla Public License, v. 2.0.
 * If a copy was not distributed with this file, see http://mozilla.org/MPL/2.0/. */
#pragma once
/* Test images only. No listener. PMW1 learns the workstation from an
 * Amigent reply. PMU1 sends selected firmware diagnostics to a fixed
 * workstation MAC and IP. Neither mode forwards guest Ethernet payload. */
#define WATCH_IP (0xc0a80200u | PI5_WATCH_HOST)
static uint8_t watch_busy;
static uint32_t watch_sequence, watch_polls;
#if PI5_CONSOLE_MAC
#include "ppc_console.h"
#define WATCH_BYTES (14 + 20 + 8 + 16 * 4 + CON_BYTES)
_Static_assert(WATCH_BYTES<=MAX_FRAME, "console frame bounds");
_Static_assert((PI5_CONSOLE_MAC>>48)==0 && !(PI5_CONSOLE_MAC & (1ULL<<40)), "unicast peer");
#ifdef PI5_WATCH_PORT
#define WATCH_PORT PI5_WATCH_PORT
#else
#define WATCH_PORT 46802u
#endif
#define WATCH_MAGIC 0x504d5531u /* PMU1 */
#else
#define WATCH_PORT 46801u
#define WATCH_MAGIC 0x504d5731u /* PMW1 */
#define WATCH_BYTES (14 + 20 + 8 + 16 * 4)
static uint8_t watch_peer[6];
static uint64_t watch_until;
static void watchLearn(const uint8_t *f, unsigned n)
{
    if (n < 54 || (f[0]&1) || f[12]!=8 || f[13] || f[14]!=0x45 || f[23]!=6 ||
        (f[20]&0x3f) || f[21] || f[34]!=6801/256 || f[35]!=6801%256) return;
    unsigned src=sample(ipv4);
    if ((src>>8)!=(WATCH_IP>>8) || src==WATCH_IP) return;
    for (unsigned i=0; i<4; ++i)
        if (f[26+i]!=(uint8_t)(src>>(24-8*i)) || f[30+i]!=(uint8_t)(WATCH_IP>>(24-8*i))) return;
    for (unsigned i=0; i<6; ++i) {
        if (f[6+i]!=mac[i]) return;
    }
    for (unsigned i=0; i<6; ++i) watch_peer[i]=f[i];
    watch_until=bcm2712_cntpct()+1200ULL*bcm2712_cntfrq();
}

#endif

static void watchWord(uint8_t *p, uint32_t v)
{
    p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=v;
}

/* Called by core 2 once per thermal tick. Never wait for the guest or GEM.
 * The lock serializes TX descriptors only. No change to RX or PHY ownership. */
void pi5_watch_send(const uint32_t fields[11])
{
#if PI5_WATCH_EARLY
    /* Diagnostic: from power-on, before the guest owns the port (stage 5), with an address of its own
       (host PI5_WATCH_EARLY of the same network) until the guest's is seen. Nobody else polls the link then. */
    if (sample(stage)==5) poll_link();
    if (sample(stage)<5 || !sample(speed) || __atomic_test_and_set(&watch_busy,__ATOMIC_ACQUIRE)) return;
    struct pool *p=pool_va;
    unsigned src=sample(ipv4);
    if (!src) src=(WATCH_IP&~255u)|PI5_WATCH_EARLY;
#else
    if (sample(stage)!=6 || !sample(speed) || __atomic_test_and_set(&watch_busy,__ATOMIC_ACQUIRE)) return;
    struct pool *p=pool_va;
    unsigned src=sample(ipv4);
#endif
    if (
#if !PI5_CONSOLE_MAC
        bcm2712_cntpct()<watch_until &&
#endif
        (src>>8)==(WATCH_IP>>8) && (src&255) && (src&255)!=255 && src!=WATCH_IP &&
        (load(p->tx[tx].ctl)&TX_FREE)) {
        fence();
        uint8_t *f=p->output[tx];
        for (unsigned j=0; j<6; ++j) {
#if PI5_CONSOLE_MAC
            f[j]=(uint8_t)(PI5_CONSOLE_MAC>>(40-8*j));
#else
            f[j]=watch_peer[j];
#endif
            f[j+6]=mac[j];
        }
        f[12]=8; f[13]=0;
        uint8_t *ip=f+14;
        watchWord(ip,0x45000000u|(WATCH_BYTES-14));
        watchWord(ip+4,0x4000);
        watchWord(ip+8,0x01110000); /* TTL=1, UDP */
        watchWord(ip+12,src);
        watchWord(ip+16,WATCH_IP);
        unsigned sum=0;
        for (unsigned i=0; i<20; i+=2) sum+=(ip[i]<<8)|ip[i+1];
        sum=(sum&65535)+(sum>>16);
        sum=~((sum&65535)+(sum>>16));
        ip[10]=sum>>8; ip[11]=sum;
        watchWord(ip+20,(WATCH_PORT<<16)|WATCH_PORT);
        watchWord(ip+24,(WATCH_BYTES-34)<<16); /* IPv4 UDP checksum omitted */
        uint8_t *body=ip+28;
        watchWord(body,WATCH_MAGIC);
        watchWord(body+4,++watch_sequence);
        for (unsigned i=0;i<11;++i) watchWord(body+8+4*i,fields[i]);
        watchWord(body+52,sample(sent));
        watchWord(body+56,sample(received));
        watchWord(body+60,sample(watch_polls));
#if PI5_CONSOLE_MAC
        for (unsigned i=0;i<CON_BYTES;++i) body[64+i]=pi5_console_tail[i];
#endif
        fence();
        store(p->tx[tx].ctl,WATCH_BYTES|TX_LAST|(tx==NTX-1?TX_WRAP:0));
        fence();
        put(NCR,RUN|KICK);
        tx=(tx+1)%NTX;
    }
    __atomic_clear(&watch_busy,__ATOMIC_RELEASE);
}
