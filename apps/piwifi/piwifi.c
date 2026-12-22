/* SPDX-License-Identifier: MPL-2.0 */
/*
 * PiWiFi - the Wi-Fi of the Raspberry Pi from the Workbench of AmigaOS 4.
 *
 * A window with the networks in reach, a passphrase field, Connect, Forget and Scan, and two lines which say
 * what the cable and the radio are doing. The network joined last is kept in ENVARC:AmiPi603/WiFi (the
 * request of WIFI_JOIN as it is, the passphrase included); amigappc-net.device hands it to the firmware when
 * the network starts. Everything goes through that device (commands of fork src/wifi/status.h).
 *
 * The first part of this file has no AmigaOS in it and is tested on the host (run.sh next to it).
 * TCP/IP: the window also keeps one set of values (DHCP, or address, netmask, gateway, name server) for the
 * cable and one for the radio, in ENVARC:AmiPi603/Net, and puts the set of the link in use into the network
 * stack. "PiWiFi WATCH" has no window: it stays in the background (S:Network-Startup) and puts fixed values in
 * at the start and when the frames move from the cable to the radio or back. "PiWiFi APPLY" does that once and
 * says what it did. DHCP is left to the start of the system: a change to DHCP shows after a restart.
 *
 * No C library and no linear varargs: tag lists are arrays.
 */
#include <stdint.h>
#include <stddef.h>
#include "status.h"

struct net { char name[33]; int rssi, secure, channel; };
struct view {
    uint32_t flags;
    int rssi, count;
    char ssid[33];
    struct net nets[WIFI_STATUS_NETWORKS];
};

static uint32_t be32(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void printable(char *to, const uint8_t *from, unsigned n)
{
    if (n > 32) n = 32;
    for (unsigned i = 0; i < n; i++) to[i] = from[i] >= 32 && from[i] != 127 ? from[i] : '?';
    to[n] = 0;
}

/* The status of the device as the window shows it: the strongest network first. 0 if it is not a version 1 status */
static int parse_status(const uint8_t *data, struct view *v)
{
    if (be32(data) != 1) return 0;
    v->flags = be32(data + 4);
    v->rssi = (int32_t)be32(data + 8);
    printable(v->ssid, data + 16, be32(data + 12));
    v->count = be32(data + 48) > WIFI_STATUS_NETWORKS ? WIFI_STATUS_NETWORKS : (int)be32(data + 48);
    for (int i = 0; i < v->count; i++) {
        const uint8_t *p = data + WIFI_STATUS_HEADER + i * WIFI_STATUS_ENTRY;
        struct net n;
        int at = i;
        n.rssi = (int32_t)be32(p + 8); n.secure = (p[6] & 0x80) != 0; n.channel = p[7];
        printable(n.name, p + 16, be32(p + 12));
        while (at > 0 && v->nets[at - 1].rssi < n.rssi) { v->nets[at] = v->nets[at - 1]; at--; }
        v->nets[at] = n;
    }
    return 1;
}

/* -100 dBm and less is nothing, -50 dBm and more is all of it */
static int quality(int rssi)
{
    if (rssi == WIFI_RSSI_UNKNOWN) return -1;
    return rssi <= -100 ? 0 : rssi >= -50 ? 100 : 2 * (rssi + 100);
}

static char *put(char *to, char *end, const char *text)
{
    while (*text && to < end) *to++ = *text++;
    *to = 0;
    return to;
}

static char *put_number(char *to, char *end, int n)
{
    char digits[12]; int i = sizeof(digits) - 1;
    unsigned v = n < 0 ? -(unsigned)n : (unsigned)n;
    digits[i] = 0;
    do { digits[--i] = '0' + v % 10; v /= 10; } while (v);
    if (n < 0) digits[--i] = '-';
    return put(to, end, digits + i);
}

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* The line about the cable. size is the room in to, the end included */
static void cable_line(char *to, unsigned size, const struct view *v)
{
    put(to, to + size - 1, v->flags & WIFI_CABLE ? "Cable: connected, in use." : "Cable: not connected.");
}

/* The line about the radio. want is the network asked for or kept ("" if none), old_device: it cannot join */
static void radio_line(char *to, unsigned size, const struct view *v, const char *want, int old_device)
{
    char *end = to + size - 1, *p = put(to, end, "Wi-Fi: ");
    const int cable = (v->flags & WIFI_CABLE) != 0;

    if (old_device) put(p, end, "this network device is too old. Run AmiPi603Update.");
    else if (!(v->flags & WIFI_RADIO)) put(p, end, "not available with this start-up configuration.");
    else if (v->flags & WIFI_JOINING) {
        p = put(p, end, "connecting to \""); p = put(p, end, want); put(p, end, "\"...");
    }
    else if (v->flags & WIFI_LINK) {
        p = put(p, end, cable ? "\"" : "connected to \""); p = put(p, end, v->ssid);
        p = put(p, end, cable ? "\" works" : "\"");
        if (quality(v->rssi) >= 0) {
            p = put(p, end, ", signal "); p = put_number(p, end, quality(v->rssi)); p = put(p, end, "%");
        }
        put(p, end, cable ? ". The cable stays in use." : ", in use.");
    }
    else if ((v->flags & WIFI_JOIN_FAILED) && want[0]) {
        p = put(p, end, "could not connect to \""); p = put(p, end, want);
        put(p, end, "\". Check the passphrase.");
    }
    else if ((v->flags & WIFI_KNOWN) && cable) {
        p = put(p, end, "\""); p = put(p, end, want);
        put(p, end, v->flags & WIFI_VERIFIED ? "\" is ready and takes over when the cable is unplugged." :
                                               "\" is kept and joined when the cable is unplugged.");
    }
    else if (v->flags & WIFI_KNOWN) {
        p = put(p, end, "waiting for \""); p = put(p, end, want); put(p, end, "\"...");
    }
    else put(p, end, "not set up. Choose a network, type its passphrase and press Connect.");
}

/* The request for WIFI_JOIN from what the user chose. 0 with the reason in why if it cannot be one */
static int join_request(uint8_t *join, const char *name, const char *key, int secure, const char **why)
{
    unsigned n = 0, k = 0;

    while (name[n]) n++;
    while (key[k]) k++;
    if (!secure) k = 0;
    if (!n || n > 32) { *why = "Choose a network in the list first."; return 0; }
    if (secure && (k < 8 || k > 63)) { *why = "The passphrase has 8 to 63 characters."; return 0; }
    for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) join[i] = 0;
    join[0] = n; join[1] = k;
    for (unsigned i = 0; i < n; i++) join[2 + i] = name[i];
    for (unsigned i = 0; i < k; i++) join[34 + i] = key[i];
    return 1;
}

/* ---- TCP/IP: one set of values for the cable and one for the radio (ENVARC:AmiPi603/Net) ---- */

struct ip_set { int fixed; char address[16], mask[16], gateway[16], dns[16]; };  /* not fixed: DHCP */
struct ip_both { struct ip_set link[2]; };                                       /* 0 the cable, 1 the radio */

/* "192.0.2.20", nothing else: these texts go into a command line. 0 if it is not one */
static int ip_parse(const char *text, uint32_t *ip)
{
    uint32_t value = 0;
    for (int part = 0; part < 4; part++) {
        unsigned n = 0, digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 3) { n = n * 10 + (*text++ - '0'); digits++; }
        if (!digits || n > 255 || *text != (part < 3 ? '.' : 0)) return 0;
        text++;
        value = (value << 8) | n;
    }
    *ip = value;
    return 1;
}

static void ip_text(char *to, uint32_t ip)
{
    char *end = to + 15;
    for (int part = 3; part >= 0; part--) {
        to = put_number(to, end, (ip >> (8 * part)) & 255);
        if (part) to = put(to, end, ".");
    }
}

/* What the user typed for one link. 0 with the reason in why */
static int ip_check(const struct ip_set *set, const char **why)
{
    uint32_t address, mask, other;

    if (!set->fixed) return 1;
    if (!ip_parse(set->address, &address) || !address || address == 0xffffffff) { *why = "The address is not like 192.0.2.20."; return 0; }
    if (!ip_parse(set->mask, &mask) || !mask || (~mask & (~mask + 1))) { *why = "The netmask is not like 255.255.255.0."; return 0; }
    if (set->gateway[0] && (!ip_parse(set->gateway, &other) || !other)) { *why = "The gateway is not like 192.0.2.1."; return 0; }
    if (set->gateway[0] && ((other ^ address) & mask)) { *why = "The gateway is not in the network of the address."; return 0; }
    if (set->dns[0] && (!ip_parse(set->dns, &other) || !other)) { *why = "The name server is not like 192.0.2.1."; return 0; }
    return 1;
}

/* The file: "cable dhcp" or "wifi fixed <address> <netmask> <gateway or -> <name server or ->", one line each */
static unsigned ip_file(char *to, unsigned size, const struct ip_both *both)
{
    char *end = to + size - 1, *at = to;

    *to = 0;
    for (int i = 0; i < 2; i++) {
        const struct ip_set *set = &both->link[i];
        at = put(at, end, i ? "wifi " : "cable ");
        if (!set->fixed) at = put(at, end, "dhcp");
        else {
            at = put(at, end, "fixed "); at = put(at, end, set->address); at = put(at, end, " ");
            at = put(at, end, set->mask); at = put(at, end, " ");
            at = put(at, end, set->gateway[0] ? set->gateway : "-"); at = put(at, end, " ");
            at = put(at, end, set->dns[0] ? set->dns : "-");
        }
        at = put(at, end, "\n");
    }
    return at - to;
}

static const char *word(const char *at, const char *end, char *to, unsigned size)
{
    unsigned n = 0;
    while (at < end && *at == ' ') at++;
    while (at < end && *at != ' ' && *at != '\n') { if (n + 1 < size) to[n++] = *at; at++; }
    to[n] = 0;
    return at;
}

/* A file which is missing, cut or wrong gives DHCP for the link it fails on */
static void ip_read(const char *text, unsigned length, struct ip_both *both)
{
    const char *at = text, *end = text + length;

    for (int i = 0; i < 2; i++) { struct ip_set none = { 0 }; both->link[i] = none; }
    while (at < end) {
        char name[8], kind[8];
        struct ip_set set = { 0 };
        const char *why;
        at = word(at, end, name, sizeof(name)); at = word(at, end, kind, sizeof(kind));
        at = word(at, end, set.address, 16); at = word(at, end, set.mask, 16);
        at = word(at, end, set.gateway, 16); at = word(at, end, set.dns, 16);
        while (at < end && *at != '\n') at++;
        if (at < end) at++;
        if (same(set.gateway, "-")) set.gateway[0] = 0;
        if (same(set.dns, "-")) set.dns[0] = 0;
        set.fixed = same(kind, "fixed");
        if (!set.fixed) { struct ip_set none = { 0 }; set = none; }
        if ((same(name, "cable") || same(name, "wifi")) && ip_check(&set, &why)) both->link[same(name, "wifi")] = set;
    }
}

/* Which link carries the frames, from the status flags: 0 the cable, 1 the radio, -1 none */
static int carrier_of(uint32_t flags)
{
    return flags & WIFI_ON_CABLE ? 0 : flags & WIFI_LINK ? 1 : -1;
}

/* The default gateway in a copy of the routing table (bsdsocket GetRouteInfo): entries of rt_msghdr, header
   bytes each, then the addresses the bits of addrs name (1 destination, 2 gateway), each a sockaddr with its
   length first, padded to four. flags_at/addrs_at: where those two fields are in the header. 0 if none */
static uint32_t default_gateway(const uint8_t *table, unsigned header, unsigned flags_at, unsigned addrs_at)
{
    for (unsigned length; (length = (table[0] << 8) | table[1]) != 0; table += length) {
        const uint8_t *at = table + header, *end = table + length;
        if (length < header) return 0;
        if (!(be32(table + flags_at) & 2) || (be32(table + addrs_at) & 3) != 3) continue;      /* 2: RTF_GATEWAY */
        if (at + 8 <= end && at[0] >= 8 && be32(at + 4)) continue;                              /* not the default */
        at += at[0] ? (at[0] + 3u) & ~3u : 4;
        if (at + 8 <= end && at[0] >= 8) return be32(at + 4);
    }
    return 0;
}

#ifndef PIWIFI_HOST_TEST

#include <dos/dos.h>
#include <dos/dosextens.h>
#include <exec/execbase.h>
#include <exec/errors.h>
#include <exec/exectags.h>
#include <exec/lists.h>
#include <devices/sana2.h>
#include <devices/timer.h>
#include <intuition/intuition.h>
#include <intuition/gadgetclass.h>
#include <intuition/classes.h>
#include <classes/window.h>
#include <gadgets/layout.h>
#include <gadgets/button.h>
#include <gadgets/string.h>
#include <gadgets/listbrowser.h>
#include <images/label.h>
#include <images/bevel.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/intuition.h>
#include <interfaces/listbrowser.h>
#include <dos/dostags.h>
#include <gadgets/checkbox.h>
#include <interfaces/bsdsocket.h>

/* The compiler asks for these two for structure initialisers and copies; there is no C library here */
void *memset(void *p, int c, size_t n)
{
    for (volatile uint8_t *d = p; n--; ) *d++ = c;
    return p;
}
void *memcpy(void *to, const void *from, size_t n)
{
    const uint8_t *s = from;
    for (volatile uint8_t *d = to; n--; ) *d++ = *s++;
    return to;
}

static const char version[] __attribute__((used)) = "$VER: PiWiFi 1.1 (23.12.2026)";
#define PREFS "ENVARC:AmiPi603/WiFi"
#define PREFS_NOW "ENV:AmiPi603/WiFi"
#define IP_PREFS "ENVARC:AmiPi603/Net"
#define IP_PREFS_NOW "ENV:AmiPi603/Net"
#define INTERFACE "AmigaPPCNet"         /* DEVS:NetInterfaces/AmigaPPCNet, as the card is made */
#define WATCH_PORT "PiWiFi.watch"

enum { GID_LIST = 1, GID_KEY, GID_CONNECT, GID_FORGET, GID_SCAN, GID_AUTO, GID_AUTO_RADIO, GID_SAVE_IP };

struct app {
    struct ExecIFace *e;
    struct DOSIFace *d;
    struct IntuitionIFace *in;
    struct ListBrowserIFace *lb;
    struct IOSana2Req *net;
    struct Window *win;
    Object *window, *cable, *radio, *note, *list, *key, *connect, *forget, *scan;
    Object *automatic[2], *ip_field[2][4];
    Class *layout_class, *button_class, *string_class, *label_class, *check_class;
    struct ip_both ip;
    int talk;                           /* APPLY: say on the console what is done */
    struct List nodes;
    struct view view;
    uint8_t status[WIFI_STATUS_SIZE], join[WIFI_JOIN_SIZE], saved[WIFI_JOIN_SIZE];
    char want[33], cable_text[96], radio_text[160], note_text[96];
    int old_device, pending, seen_joining, scanning, ticks, have_list;
};

static uint32_t tag_set(struct app *a, Object *gadget, uint32_t tag, uint32_t value)
{
    struct TagItem tags[] = { { tag, value }, { TAG_END, 0 } };
    if (gadget) a->in->RefreshSetGadgetAttrsA(a->in, (struct Gadget *)gadget, a->win, 0, tags);
    return 0;
}

static int net_command(struct app *a, uint32_t command, void *data, uint32_t length)
{
    if (!a->net) return IOERR_OPENFAIL;
    a->net->ios2_Req.io_Command = command;
    a->net->ios2_Data = data;
    a->net->ios2_DataLength = length;
    return a->e->DoIO(a->e, &a->net->ios2_Req);
}

static void say(struct app *a, const char *text)
{
    put(a->note_text, a->note_text + sizeof(a->note_text) - 1, text);
    tag_set(a, a->note, GA_Text, (uint32_t)a->note_text);
}

/* The network kept on the disk: its request into saved and its name into want. 0 if there is none */
static int load_saved(struct app *a)
{
    BPTR f = a->d->Open(a->d, PREFS, MODE_OLDFILE);
    int32 got = 0;

    if (f) { got = a->d->Read(a->d, f, a->saved, WIFI_JOIN_SIZE); a->d->Close(a->d, f); }
    if (got != WIFI_JOIN_SIZE || !a->saved[0] || a->saved[0] > 32) {
        for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) a->saved[i] = 0;
        return 0;
    }
    printable(a->want, a->saved + 2, a->saved[0]);
    return 1;
}

static void write_file(struct app *a, const char *dir, const char *name)
{
    BPTR lock = a->d->CreateDir(a->d, dir), f;
    if (lock) a->d->UnLock(a->d, lock);
    if ((f = a->d->Open(a->d, name, MODE_NEWFILE))) {
        a->d->Write(a->d, f, a->saved, WIFI_JOIN_SIZE);
        a->d->Close(a->d, f);
    }
}

/* ---- TCP/IP ---- */

static void load_ip(struct app *a)
{
    static char text[256];
    BPTR f = a->d->Open(a->d, IP_PREFS, MODE_OLDFILE);
    int32 got = 0;

    if (f) { got = a->d->Read(a->d, f, text, sizeof(text)); a->d->Close(a->d, f); }
    ip_read(text, got > 0 ? got : 0, &a->ip);
}

static int save_ip(struct app *a)
{
    static const char *const names[2][2] = { { "ENVARC:AmiPi603", IP_PREFS }, { "ENV:AmiPi603", IP_PREFS_NOW } };
    char text[256];
    const unsigned n = ip_file(text, sizeof(text), &a->ip);
    int ok = 1;

    for (int i = 0; i < 2; i++) {
        BPTR lock = a->d->CreateDir(a->d, names[i][0]), f;
        if (lock) a->d->UnLock(a->d, lock);
        if (!(f = a->d->Open(a->d, names[i][1], MODE_NEWFILE))) { ok &= i; continue; }     /* ENVARC is the one that counts */
        if (a->d->Write(a->d, f, text, n) != (int32)n) ok &= i;
        a->d->Close(a->d, f);
    }
    return ok;
}

static void tell(struct app *a, const char *one, const char *two)
{
    if (a->talk) { a->d->PutStr(a->d, one); a->d->PutStr(a->d, two); a->d->PutStr(a->d, "\n"); }
}

/* A command of the system, without a console. Its return code */
static int command(struct app *a, const char *text)
{
    BPTR in = a->d->Open(a->d, "NIL:", MODE_OLDFILE), out = a->d->Open(a->d, "NIL:", MODE_NEWFILE);
    struct TagItem tags[] = { { SYS_Input, (uint32)in }, { SYS_Output, (uint32)out }, { TAG_END, 0 } };
    int rc = in && out ? a->d->System(a->d, text, tags) : 20;

    if (in) a->d->Close(a->d, in);
    if (out) a->d->Close(a->d, out);
    tell(a, rc ? "failed: " : "done: ", text);
    return rc;
}

/* Name servers which came from DHCP or from here go; those of DEVS:Internet/name_resolution stay (their count
   is negative). keep: one address to leave alone, 0 if it is not there yet */
static int drop_name_servers(struct SocketIFace *so, struct ExecIFace *e, const char *keep)
{
    char gone[8][16];
    int n = 0, kept = 0;
    struct List *list = so->ObtainDomainNameServerList(so);

    if (list) {
        for (struct Node *node = e->GetHead(e, list); node; node = e->GetSucc(e, node)) {
            const struct DomainNameServerNode *server = (const struct DomainNameServerNode *)node;
            if (keep && same((const char *)server->dnsn_Address, keep)) kept = 1;
            else if (server->dnsn_UseCount >= 0 && n < 8) put(gone[n], gone[n] + 15, (const char *)server->dnsn_Address), n++;
        }
        so->ReleaseDomainNameServerList(so, list);
    }
    while (n--) so->RemoveDomainNameServer(so, (STRPTR)gone[n]);
    return kept;
}

/* The fixed values of one link (0 the cable, 1 the radio) into the network stack. 0 if it took them.
   The address goes in with the system's ConfigureNetInterface; its AddNetRoute adds the route and
   then never returns on this system (2026-12-22), so the gateway and the name server go in through the library */
static int apply(struct app *a, int link)
{
    const struct ip_set *set = &a->ip.link[link];
    struct Library *base = a->e->OpenLibrary(a->e, "bsdsocket.library", 4);
    struct SocketIFace *so = base ? (struct SocketIFace *)a->e->GetInterface(a->e, base, "main", 1, 0) : 0;
    char text[160], quad[16], *end = text + sizeof(text) - 1, *at;
    uint32_t have = 0, want = 0;
    int rc = 20;

    if (so) {
        struct rt_msghdr *table = so->GetRouteInfo(so, AF_INET, RTF_GATEWAY);
        if (table) {
            have = default_gateway((const uint8_t *)table, sizeof(*table), offsetof(struct rt_msghdr, rtm_flags),
                                   offsetof(struct rt_msghdr, rtm_addrs));
            so->FreeRouteInfo(so, table);
        }
        ip_text(quad, have);
        if (!set->fixed) {
            /* DHCP is what the start of the system does (DEVS:NetInterfaces/AmigaPPCNet), and only that.
               Measured 2026-12-22: ConfigureNetInterface CONFIGURE=DHCP on a running interface gives "address is
               already configured"; after RELEASE the address comes back without gateway and name servers; a
               forced RemoveNetInterface took the network down for good. So nothing is touched here, and a
               link that goes from fixed values to DHCP gets them with the next restart */
            tell(a, "DHCP: left as the start of the system set it", "");
            rc = 0;
        } else {
            at = put(text, end, "ConfigureNetInterface " INTERFACE " QUIET ADDRESS="); at = put(at, end, set->address);
            at = put(at, end, " NETMASK="); put(at, end, set->mask);
            rc = command(a, text);
            if (set->gateway[0]) ip_parse(set->gateway, &want);
            if (have != want) {
                struct TagItem old[] = { { RTA_DefaultGateway, (uint32)quad }, { TAG_END, 0 } };
                struct TagItem new[] = { { RTA_DefaultGateway, (uint32)set->gateway }, { TAG_END, 0 } };
                if (have) { so->DeleteRouteTagList(so, old); tell(a, "gateway removed: ", quad); }
                if (want) {
                    const int added = so->AddRouteTagList(so, new) == 0;
                    tell(a, added ? "gateway: " : "gateway refused: ", set->gateway);
                    if (!added) rc = 10;
                }
            }
            if (set->dns[0] && !drop_name_servers(so, a->e, set->dns)) {
                const int added = so->AddDomainNameServer(so, (STRPTR)set->dns) == 0;
                tell(a, added ? "name server: " : "name server refused: ", set->dns);
                if (!added) rc = 10;
            }
        }
        a->e->DropInterface(a->e, (struct Interface *)so);
    }
    if (base) a->e->CloseLibrary(a->e, base);
    return rc;
}

/* Without a window. once: put the values of the link in use in, and leave. Otherwise stay, and put them in each
   time the frames move to the other link. Only fixed values: DHCP is done when the network starts */
static void watch(struct app *a, int once)
{
    struct MsgPort *port = 0;
    int last = -2;

    a->talk = once;
    if (!a->net) { tell(a, "amigappc-net.device does not open", ""); return; }
    if (!once) {
        struct TagItem tags[] = { { ASOPORT_Name, (uint32)WATCH_PORT }, { ASOPORT_Public, TRUE }, { TAG_END, 0 } };
        a->e->Forbid(a->e);
        if (!a->e->FindPort(a->e, WATCH_PORT)) port = a->e->AllocSysObject(a->e, ASOT_PORT, tags);
        a->e->Permit(a->e);
        if (!port) return;                      /* one is enough */
    }
    for (;;) {
        if (!net_command(a, WIFI_GET_STATUS, a->status, sizeof(a->status)) && parse_status(a->status, &a->view)) {
            const int now = carrier_of(a->view.flags);
            if (once && now < 0) tell(a, "no link: nothing to set", "");
            if (now >= 0 && now != last) {
                load_ip(a);
                tell(a, now ? "in use: Wi-Fi, " : "in use: cable, ", a->ip.link[now].fixed ? "fixed values" : "DHCP");
                apply(a, now);
                last = now;
            }
        }
        if (once || (a->e->SetSignal(a->e, 0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C)) break;
        a->d->Delay(a->d, 100);
    }
    if (port) a->e->FreeSysObject(a->e, ASOT_PORT, port);
}

static void field_text(struct app *a, Object *field, char *to)
{
    uint32 text = 0;
    unsigned n = 0;

    a->in->GetAttr(a->in, STRINGA_TextVal, field, &text);
    for (const char *from = (const char *)text; from && *from && n < 15; from++) if (*from != ' ') to[n++] = *from;
    to[n] = 0;
}

static void automatic(struct app *a, int link)
{
    uint32 on = 0;

    a->in->GetAttr(a->in, GA_Selected, a->automatic[link], &on);
    for (int i = 0; i < 4; i++) tag_set(a, a->ip_field[link][i], GA_Disabled, on != 0);
}

static void use_ip(struct app *a)
{
    struct ip_both both;
    const char *why = "";

    for (int link = 0; link < 2; link++) {
        struct ip_set *set = &both.link[link];
        uint32 on = 0;
        a->in->GetAttr(a->in, GA_Selected, a->automatic[link], &on);
        set->fixed = !on;
        field_text(a, a->ip_field[link][0], set->address); field_text(a, a->ip_field[link][1], set->mask);
        field_text(a, a->ip_field[link][2], set->gateway); field_text(a, a->ip_field[link][3], set->dns);
        if (!ip_check(set, &why)) {
            char text[96], *end = text + sizeof(text) - 1;
            put(put(text, end, link ? "Wi-Fi: " : "Cable: "), end, why);
            say(a, text);
            return;
        }
    }
    const int now = carrier_of(a->view.flags), was_fixed = now >= 0 && a->ip.link[now].fixed;
    a->ip = both;
    if (!save_ip(a)) { say(a, "The values could not be written to " IP_PREFS "."); return; }
    if (now < 0) say(a, "Saved. No link is in use now.");
    else if (!a->ip.link[now].fixed) say(a, was_fixed ? "Saved. Automatic (DHCP) values come with the next restart." : "Saved.");
    else say(a, apply(a, now) ? "Saved, but the network did not take the values." :
                now ? "Saved. The Wi-Fi values are in use." : "Saved. The cable values are in use.");
}

static Object *object(struct app *a, Class *class, struct TagItem *tags);

/* The group of one link: DHCP or not, and the four values */
static Object *ip_group(struct app *a, int link)
{
    static const char *const names[4] = { "Address", "Netmask", "Gateway", "Name server" };
    const struct ip_set *set = &a->ip.link[link];
    const char *const values[4] = { set->address, set->mask, set->gateway, set->dns };
    struct TagItem check_tags[] = { { GA_ID, GID_AUTO + link }, { GA_RelVerify, TRUE }, { GA_Text, (uint32)"Automatic (DHCP)" },
        { GA_Selected, !set->fixed }, { TAG_END, 0 } };
    struct TagItem group_tags[20], *tag = group_tags;

    a->automatic[link] = object(a, a->check_class, check_tags);
    *tag++ = (struct TagItem){ LAYOUT_Orientation, LAYOUT_ORIENT_VERT };
    *tag++ = (struct TagItem){ LAYOUT_SpaceOuter, TRUE };
    *tag++ = (struct TagItem){ LAYOUT_BevelStyle, BVS_GROUP };
    *tag++ = (struct TagItem){ LAYOUT_Label, (uint32)(link ? "TCP/IP over Wi-Fi" : "TCP/IP over the cable") };
    *tag++ = (struct TagItem){ LAYOUT_AddChild, (uint32)a->automatic[link] };
    for (int i = 0; i < 4; i++) {
        struct TagItem field_tags[] = { { GA_ID, 0 }, { GA_TabCycle, TRUE }, { STRINGA_MaxChars, 16 },
            { STRINGA_TextVal, (uint32)values[i] }, { GA_Disabled, !set->fixed }, { TAG_END, 0 } };
        struct TagItem label_tags[] = { { LABEL_Text, (uint32)names[i] }, { TAG_END, 0 } };
        a->ip_field[link][i] = object(a, a->string_class, field_tags);
        *tag++ = (struct TagItem){ LAYOUT_AddChild, (uint32)a->ip_field[link][i] };
        *tag++ = (struct TagItem){ CHILD_Label, (uint32)object(a, a->label_class, label_tags) };
    }
    *tag = (struct TagItem){ TAG_END, 0 };
    return object(a, a->layout_class, group_tags);
}

static void fill_list(struct app *a)
{
    struct Node *n;
    static char signal[WIFI_STATUS_NETWORKS][8];

    tag_set(a, a->list, LISTBROWSER_Labels, ~0u);
    a->lb->FreeListBrowserList(a->lb, &a->nodes);
    for (int i = 0; i < a->view.count; i++) {
        const struct net *net = &a->view.nets[i];
        char *end = signal[i] + sizeof(signal[i]) - 1;
        put(put_number(signal[i], end, quality(net->rssi)), end, "%");
        struct TagItem tags[] = {
            { LBNA_Column, 0 }, { LBNCA_CopyText, TRUE }, { LBNCA_Text, (uint32_t)net->name },
            { LBNA_Column, 1 }, { LBNCA_CopyText, TRUE }, { LBNCA_Text, (uint32_t)signal[i] },
            { LBNA_Column, 2 }, { LBNCA_CopyText, TRUE },
            { LBNCA_Text, (uint32_t)(same(net->name, a->want) ? (net->secure ? "protected, kept" : "open, kept") :
                                     net->secure ? "protected" : "open") },
            { TAG_END, 0 } };
        if ((n = a->lb->AllocListBrowserNodeA(a->lb, 3, tags))) a->e->AddTail(a->e, &a->nodes, n);
    }
    tag_set(a, a->list, LISTBROWSER_Labels, (uint32_t)&a->nodes);
    a->have_list = 1;
}

static void show(struct app *a)
{
    char text[160];

    cable_line(text, sizeof(a->cable_text), &a->view);
    if (!same(text, a->cable_text)) {
        put(a->cable_text, a->cable_text + sizeof(a->cable_text) - 1, text);
        tag_set(a, a->cable, GA_Text, (uint32_t)a->cable_text);
    }
    radio_line(text, sizeof(text), &a->view, a->want, a->old_device);
    if (!same(text, a->radio_text)) {
        put(a->radio_text, a->radio_text + sizeof(a->radio_text) - 1, text);
        tag_set(a, a->radio, GA_Text, (uint32_t)a->radio_text);
    }
}

/* Once a second: the status, the end of a scan, the end of a join */
static void tick(struct app *a)
{
    a->ticks++;
    if (net_command(a, WIFI_GET_STATUS, a->status, sizeof(a->status)) || !parse_status(a->status, &a->view))
        return;
    if (a->scanning && !(a->view.flags & (WIFI_SCAN_BUSY | WIFI_WORK_BUSY))) {
        a->scanning = 0;
        fill_list(a);
        say(a, a->view.flags & WIFI_SCAN_FAILED ? "The scan failed. Press Scan to try again." :
               a->view.count ? "" : "No network in reach.");
    }
    if (a->pending) {
        if (a->view.flags & (WIFI_JOINING | WIFI_WORK_BUSY)) a->seen_joining = 1;
        else if (a->seen_joining || ++a->pending > 3) {
            a->pending = a->seen_joining = 0;
            if (a->view.flags & (WIFI_LINK | WIFI_VERIFIED)) {
                for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) a->saved[i] = a->join[i];
                write_file(a, "ENVARC:AmiPi603", PREFS);
                write_file(a, "ENV:AmiPi603", PREFS_NOW);
                say(a, "The network is kept for the next start.");
                if (a->have_list) fill_list(a);
            }
            else {
                /* the firmware goes back to the network kept before, or to none */
                if (load_saved(a)) {
                    net_command(a, WIFI_REMEMBER, a->saved, WIFI_JOIN_SIZE);
                    say(a, "Not connected: check the passphrase. The network kept before stays.");
                } else {
                    net_command(a, WIFI_LEAVE, 0, 0);
                    a->want[0] = 0;
                    say(a, "Not connected: check the passphrase.");
                }
            }
            for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) a->join[i] = 0;
        }
    }
    else if ((a->view.flags & WIFI_LINK) && a->ticks % 5 == 0)
        net_command(a, WIFI_REFRESH, 0, 0);
    show(a);
}

static void start_scan(struct app *a)
{
    if (!(a->view.flags & WIFI_RADIO)) { say(a, "No Wi-Fi with this start-up configuration: this card starts the Pi with the cable only."); return; }
    if (net_command(a, WIFI_SCAN, 0, 0)) say(a, "The radio is busy. Try again in a moment.");
    else { a->scanning = 1; say(a, "Looking for networks..."); }
}

static void join_network(struct app *a)
{
    uint32 selected = ~0u, text = 0;
    const char *why = "", *key = "";
    const struct net *net;

    a->in->GetAttr(a->in, LISTBROWSER_Selected, a->list, &selected);
    a->in->GetAttr(a->in, STRINGA_TextVal, a->key, &text);
    if (text) key = (const char *)text;
    if (selected >= (uint32_t)a->view.count) { say(a, "Choose a network in the list first."); return; }
    net = &a->view.nets[selected];
    if (net->secure && !key[0] && same(net->name, a->want) && a->saved[0]) {
        /* the network kept, and nothing typed: its passphrase from the disk */
        for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) a->join[i] = a->saved[i];
    }
    else if (!join_request(a->join, net->name, key, net->secure, &why)) { say(a, why); return; }
    int error = net_command(a, WIFI_JOIN, a->join, WIFI_JOIN_SIZE);
    if (error == IOERR_NOCMD) { a->old_device = 1; show(a); return; }
    if (error) { say(a, "The radio is busy. Try again in a moment."); return; }
    printable(a->want, a->join + 2, a->join[0]);
    a->pending = 1; a->seen_joining = 0;
    tag_set(a, a->key, STRINGA_TextVal, (uint32_t)"");
    say(a, "");
}

static void forget(struct app *a)
{
    net_command(a, WIFI_LEAVE, 0, 0);
    a->d->Delete(a->d, PREFS);
    a->d->Delete(a->d, PREFS_NOW);
    for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) a->saved[i] = a->join[i] = 0;
    a->want[0] = 0; a->pending = 0;
    if (a->have_list) fill_list(a);
    say(a, "The network is forgotten.");
}

static Object *object(struct app *a, Class *class, struct TagItem *tags) { return a->in->NewObjectA(a->in, class, 0, tags); }

static Object *text_line(struct app *a, Class *button, const char *text)
{
    /* no underscore character: network names have "_" in them, it is not a key here */
    struct TagItem tags[] = { { GA_ReadOnly, TRUE }, { GA_Underscore, 0 }, { GA_Text, (uint32_t)text }, { BUTTON_BevelStyle, BVS_NONE },
        { BUTTON_Transparent, TRUE }, { BUTTON_Justification, BCJ_LEFT }, { TAG_END, 0 } };
    return object(a, button, tags);
}

static Object *push(struct app *a, Class *button, uint32_t id, const char *text)
{
    struct TagItem tags[] = { { GA_ID, id }, { GA_RelVerify, TRUE }, { GA_Text, (uint32_t)text }, { TAG_END, 0 } };
    return object(a, button, tags);
}

static void run(struct app *a, struct MsgPort *timer_port, struct TimeRequest *timer)
{
    static struct ColumnInfo columns[] = { { 60, "Network", 0 }, { 15, "Signal", 0 }, { 25, "Security", 0 },
                                           { -1, (CONST_STRPTR)~0, -1 } };
    Class *window_class = 0, *layout = 0, *button = 0, *string = 0, *browser = 0, *label = 0, *check = 0;
    struct IntuitionIFace *in = a->in;
    struct ClassLibrary *libs[7] = { in->OpenClass(in, "gadgets/checkbox.gadget", 52, &check),
        in->OpenClass(in, "window.class", 52, &window_class), in->OpenClass(in, "gadgets/layout.gadget", 52, &layout),
        in->OpenClass(in, "gadgets/button.gadget", 52, &button), in->OpenClass(in, "gadgets/string.gadget", 52, &string),
        in->OpenClass(in, "gadgets/listbrowser.gadget", 52, &browser), in->OpenClass(in, "images/label.image", 52, &label) };
    int ok = libs[0] && libs[1] && libs[2] && libs[3] && libs[4] && libs[5] && libs[6];

    a->layout_class = layout; a->button_class = button; a->string_class = string; a->label_class = label; a->check_class = check;
    a->lb = ok ? (struct ListBrowserIFace *)a->e->GetInterface(a->e, (struct Library *)libs[5], "main", 1, 0) : 0;
    a->e->NewList(a->e, &a->nodes);
    if (a->lb) {
        struct TagItem list_tags[] = { { GA_ID, GID_LIST }, { GA_RelVerify, TRUE },
            { LISTBROWSER_ColumnInfo, (uint32_t)columns }, { LISTBROWSER_ColumnTitles, TRUE },
            { LISTBROWSER_Labels, (uint32_t)&a->nodes }, { LISTBROWSER_ShowSelected, TRUE },
            { LISTBROWSER_MinVisible, 8 }, { TAG_END, 0 } };
        struct TagItem key_tags[] = { { GA_ID, GID_KEY }, { GA_RelVerify, TRUE }, { GA_TabCycle, TRUE },
            { STRINGA_MaxChars, 64 }, { STRINGA_HookType, SHK_PASSWORD }, { TAG_END, 0 } };
        struct TagItem label_tags[] = { { LABEL_Text, (uint32_t)"Passphrase" }, { TAG_END, 0 } };
        a->cable = text_line(a, button, "Cable:");
        a->radio = text_line(a, button, "Wi-Fi:");
        a->note = text_line(a, button, "");
        a->list = object(a, browser, list_tags);
        a->key = object(a, string, key_tags);
        a->connect = push(a, button, GID_CONNECT, "Connect");
        a->forget = push(a, button, GID_FORGET, "Forget");
        a->scan = push(a, button, GID_SCAN, "Scan");
        struct TagItem row_tags[] = { { LAYOUT_AddChild, (uint32_t)a->connect }, { LAYOUT_AddChild, (uint32_t)a->forget },
            { LAYOUT_AddChild, (uint32_t)a->scan }, { TAG_END, 0 } };
        Object *row = object(a, layout, row_tags);
        load_ip(a);
        struct TagItem ip_tags[] = { { LAYOUT_AddChild, (uint32_t)ip_group(a, 0) }, { LAYOUT_AddChild, (uint32_t)ip_group(a, 1) },
            { TAG_END, 0 } };
        Object *ip_row = object(a, layout, ip_tags), *save = push(a, button, GID_SAVE_IP, "Save and use the TCP/IP values");
        struct TagItem main_tags[] = { { LAYOUT_Orientation, LAYOUT_ORIENT_VERT }, { LAYOUT_SpaceOuter, TRUE },
            { LAYOUT_DeferLayout, TRUE },
            { LAYOUT_AddChild, (uint32_t)a->cable }, { CHILD_WeightedHeight, 0 },
            { LAYOUT_AddChild, (uint32_t)a->radio }, { CHILD_WeightedHeight, 0 },
            { LAYOUT_AddChild, (uint32_t)a->list },
            { LAYOUT_AddChild, (uint32_t)a->key }, { CHILD_Label, (uint32_t)object(a, label, label_tags) },
            { CHILD_WeightedHeight, 0 },
            { LAYOUT_AddChild, (uint32_t)row }, { CHILD_WeightedHeight, 0 },
            { LAYOUT_AddChild, (uint32_t)ip_row }, { CHILD_WeightedHeight, 0 },
            { LAYOUT_AddChild, (uint32_t)save }, { CHILD_WeightedHeight, 0 },
            { LAYOUT_AddChild, (uint32_t)a->note }, { CHILD_WeightedHeight, 0 },
            { TAG_END, 0 } };
        Object *main = object(a, layout, main_tags);
        struct TagItem window_tags[] = { { WA_Title, (uint32_t)"PiWiFi" }, { WA_DragBar, TRUE }, { WA_CloseGadget, TRUE },
            { WA_DepthGadget, TRUE }, { WA_SizeGadget, TRUE }, { WA_Activate, TRUE }, { WA_InnerWidth, 460 },
            { WINDOW_Position, WPOS_CENTERSCREEN }, { WINDOW_Layout, (uint32_t)main }, { TAG_END, 0 } };
        a->window = a->list && a->key && row && ip_row && save && main ? object(a, window_class, window_tags) : 0;
    }
    if (a->window) {
        uint32 open = WM_OPEN, mask = 0, timer_mask = 1u << timer_port->mp_SigBit;
        int16 code = 0;
        struct wmHandle handle = { WM_HANDLEINPUT, &code };
        int running = 1;

        a->win = (struct Window *)in->IDoMethodA(in, a->window, (Msg)&open);
        in->GetAttr(in, WINDOW_SigMask, a->window, &mask);
        if (!a->win) running = 0;
        if (!a->net) { say(a, "amigappc-net.device does not open: is this an AmiPi603 system?"); }
        else {
            load_saved(a);
            tick(a);
            if (a->view.flags & WIFI_RADIO) start_scan(a);
        }
        timer->Request.io_Command = TR_ADDREQUEST; timer->Time.Seconds = 1; timer->Time.Microseconds = 0;
        a->e->SendIO(a->e, &timer->Request);
        while (running) {
            uint32 got = a->e->Wait(a->e, mask | timer_mask | SIGBREAKF_CTRL_C), result;
            if (got & SIGBREAKF_CTRL_C) running = 0;
            if ((got & timer_mask) && a->e->GetMsg(a->e, timer_port)) {
                tick(a);
                timer->Request.io_Command = TR_ADDREQUEST; timer->Time.Seconds = 1; timer->Time.Microseconds = 0;
                a->e->SendIO(a->e, &timer->Request);
            }
            while ((result = in->IDoMethodA(in, a->window, (Msg)&handle)) != WMHI_LASTMSG) {
                if ((result & WMHI_CLASSMASK) == WMHI_CLOSEWINDOW) running = 0;
                else if ((result & WMHI_CLASSMASK) == WMHI_GADGETUP) {
                    switch (result & WMHI_GADGETMASK) {
                        case GID_KEY: case GID_CONNECT: join_network(a); break;
                        case GID_FORGET: forget(a); break;
                        case GID_SCAN: start_scan(a); break;
                        case GID_AUTO: automatic(a, 0); break;
                        case GID_AUTO_RADIO: automatic(a, 1); break;
                        case GID_SAVE_IP: use_ip(a); break;
                    }
                }
            }
        }
        if (!a->e->CheckIO(a->e, &timer->Request)) a->e->AbortIO(a->e, &timer->Request);
        a->e->WaitIO(a->e, &timer->Request);
        in->DisposeObject(in, a->window);      /* the window takes its layout and gadgets with it */
    }
    if (a->lb) {
        a->lb->FreeListBrowserList(a->lb, &a->nodes);
        a->e->DropInterface(a->e, (struct Interface *)a->lb);
    }
    for (int i = 0; i < 7; i++) if (libs[i]) in->CloseClass(in, libs[i]);
    for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) a->saved[i] = a->join[i] = 0;
}

int _start(char *args, int length, struct ExecBase *sys)
{
    struct ExecIFace *e = (struct ExecIFace *)sys->MainInterface;
    struct Process *me = (struct Process *)e->FindTask(e, 0);
    struct Message *workbench = 0;
    static struct app app;
    int rc = 20;
    int mode = 0;                       /* 1 WATCH, 2 APPLY */
    (void)version;

    for (int i = 0; i + 5 <= length; i++) {
        char w[6] = { args[i] & ~32, args[i + 1] & ~32, args[i + 2] & ~32, args[i + 3] & ~32, args[i + 4] & ~32, 0 };
        if (same(w, "WATCH")) mode = 1;
        if (same(w, "APPLY")) mode = 2;
    }

    if (!me->pr_CLI) { e->WaitPort(e, &me->pr_MsgPort); workbench = e->GetMsg(e, &me->pr_MsgPort); }
    struct Library *dos = e->OpenLibrary(e, "dos.library", 50), *intuition = e->OpenLibrary(e, "intuition.library", 52);
    app.e = e;
    app.d = dos ? (struct DOSIFace *)e->GetInterface(e, dos, "main", 1, 0) : 0;
    app.in = intuition ? (struct IntuitionIFace *)e->GetInterface(e, intuition, "main", 1, 0) : 0;
    struct MsgPort *port = e->AllocSysObject(e, ASOT_PORT, 0), *timer_port = e->AllocSysObject(e, ASOT_PORT, 0);
    struct TagItem net_tags[] = { { ASOIOR_Size, sizeof(struct IOSana2Req) }, { ASOIOR_ReplyPort, (uint32)port }, { TAG_END, 0 } };
    struct TagItem timer_tags[] = { { ASOIOR_Size, sizeof(struct TimeRequest) }, { ASOIOR_ReplyPort, (uint32)timer_port }, { TAG_END, 0 } };
    struct IOSana2Req *net = port ? e->AllocSysObject(e, ASOT_IOREQUEST, net_tags) : 0;
    struct TimeRequest *timer = timer_port ? e->AllocSysObject(e, ASOT_IOREQUEST, timer_tags) : 0;

    if (app.d && app.in && net && timer && !e->OpenDevice(e, "timer.device", UNIT_VBLANK, &timer->Request, 0)) {
        if (!e->OpenDevice(e, "amigappc-net.device", 0, &net->ios2_Req, 0)) app.net = net;
        if (mode) watch(&app, mode == 2); else run(&app, timer_port, timer);
        if (app.net) e->CloseDevice(e, &net->ios2_Req);
        e->CloseDevice(e, &timer->Request);
        rc = 0;
    }
    if (timer) e->FreeSysObject(e, ASOT_IOREQUEST, timer);
    if (net) e->FreeSysObject(e, ASOT_IOREQUEST, net);
    if (timer_port) e->FreeSysObject(e, ASOT_PORT, timer_port);
    if (port) e->FreeSysObject(e, ASOT_PORT, port);
    if (app.in) e->DropInterface(e, (struct Interface *)app.in);
    if (app.d) e->DropInterface(e, (struct Interface *)app.d);
    if (intuition) e->CloseLibrary(e, intuition);
    if (dos) e->CloseLibrary(e, dos);
    if (workbench) { e->Forbid(e); e->ReplyMsg(e, workbench); }
    return rc;
}

#endif /* PIWIFI_HOST_TEST */
