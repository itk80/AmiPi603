/* SPDX-License-Identifier: MPL-2.0 */
/* OS4 shell: wifistatus [scan|refresh|leave|join <network> [<passphrase>]]. No libc or linear-varargs calls.
   A name or passphrase with spaces goes in double quotes. PiWiFi does the same in a window and keeps the network. */
#include <dos/dos.h>
#include <exec/execbase.h>
#include <exec/errors.h>
#include <exec/exectags.h>
#include <devices/sana2.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <stdint.h>
#include "status.h"

static uint32_t word(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | (p[2] << 8) | p[3]; }

static void number(struct DOSIFace *d, int32_t n)
{
    char text[16]; unsigned i = sizeof(text) - 1;
    uint32_t v = n < 0 ? -(uint32_t)n : (uint32_t)n;
    text[i] = 0;
    do { text[--i] = '0' + v % 10; v /= 10; } while (v);
    if (n < 0) text[--i] = '-';
    d->PutStr(d, text + i);
}

static void name(struct DOSIFace *d, const uint8_t *p, unsigned n)
{
    char text[33];
    if (n > 32) n = 32;
    for (unsigned i = 0; i < n; i++) text[i] = p[i] >= 32 && p[i] < 127 ? p[i] : '?';
    text[n] = 0;
    d->PutStr(d, text);
}

/* The next word of the command line, or the text between double quotes. Its length, -1 at the end of the line */
static int word_of(const char **at, const char *end, char *to, int max)
{
    const char *p = *at;
    int n = 0, quoted = 0;

    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p >= end || !*p) return -1;
    if (*p == '"') { quoted = 1; p++; }
    while (p < end && *p && *p != '\n' && *p != '\r' && (quoted ? *p != '"' : (*p != ' ' && *p != '\t'))) {
        if (n < max) to[n] = *p;
        n++; p++;
    }
    if (quoted && p < end && *p == '"') p++;
    *at = p;
    return n;
}

static int same(const char *a, int n, const char *b)
{
    int i = 0;
    while (i < n && b[i] && a[i] == b[i]) i++;
    return i == n && !b[i];
}

static const char version[] __attribute__((used)) = "$VER: wifistatus 1.0 (22.12.2026)";

int _start(char *args, int length, struct ExecBase *sys)
{
    struct ExecIFace *e = (struct ExecIFace *)sys->MainInterface;
    struct Library *dos = e->OpenLibrary(e, "dos.library", 50);
    struct DOSIFace *d = dos ? (struct DOSIFace *)e->GetInterface(e, dos, "main", 1, 0) : 0;
    int rc = 20, command = WIFI_GET_STATUS, n, bad = 0;
    static uint8_t data[WIFI_STATUS_SIZE], join[WIFI_JOIN_SIZE];
    const char *at = args, *end = args + length;
    char verb[8];
    if (!d) { if (dos) e->CloseLibrary(e, dos); return rc; }
    n = word_of(&at, end, verb, sizeof(verb));
    if (n < 0) {}
    else if (same(verb, n, "scan")) command = WIFI_SCAN;
    else if (same(verb, n, "refresh")) command = WIFI_REFRESH;
    else if (same(verb, n, "leave")) command = WIFI_LEAVE;
    else if (same(verb, n, "join")) {
        int name_length = word_of(&at, end, (char *)join + 2, 32), key = word_of(&at, end, (char *)join + 34, 63);
        command = WIFI_JOIN;
        if (key < 0) key = 0;
        if (name_length < 1 || name_length > 32 || key > 63 || (key && key < 8)) bad = 1;
        join[0] = name_length; join[1] = key;
    }
    else bad = 1;
    if (bad || word_of(&at, end, verb, 0) >= 0) {
        d->PutStr(d, "Usage: wifistatus [scan|refresh|leave|join <network> [<passphrase of 8 to 63 characters>]]\n");
        e->DropInterface(e, (struct Interface *)d); e->CloseLibrary(e, dos);
        return 20;
    }
    struct MsgPort *port = e->AllocSysObject(e, ASOT_PORT, 0);
    struct TagItem tags[] = { { ASOIOR_Size, sizeof(struct IOSana2Req) },
        { ASOIOR_ReplyPort, (uint32)port }, { TAG_END, 0 } };
    struct IOSana2Req *r = port ? e->AllocSysObject(e, ASOT_IOREQUEST, tags) : 0;
    if (!r || e->OpenDevice(e, "amigappc-net.device", 0, &r->ios2_Req, 0))
        d->PutStr(d, "WIFI FAIL open\n");
    else {
        r->ios2_Req.io_Command = command;
        r->ios2_Data = data; r->ios2_DataLength = sizeof(data);
        if (command == WIFI_JOIN) { r->ios2_Data = join; r->ios2_DataLength = sizeof(join); }
        if (e->DoIO(e, &r->ios2_Req))
            d->PutStr(d, r->ios2_Req.io_Error == IOERR_NOCMD ? "WIFI FAIL: this firmware or device cannot do that\n" :
                         "WIFI busy/unavailable; retry in a moment\n");
        else if (command != WIFI_GET_STATUS) {
            d->PutStr(d, "WIFI request queued; read wifistatus again in a few seconds\n"); rc = 0;
        } else if (r->ios2_DataLength != sizeof(data) || word(data) != 1)
            d->PutStr(d, "WIFI FAIL status version/size\n");
        else {
            uint32_t flags = word(data + 4), count = word(data + 48);
            if (flags & WIFI_CABLE) d->PutStr(d, "cable link up, in use\n");
            d->PutStr(d, flags & WIFI_RADIO ? "radio " : "wired/fake ");
            d->PutStr(d, flags & WIFI_LINK ? "link up SSID=\"" : "link down SSID=\"");
            name(d, data + 16, word(data + 12)); d->PutStr(d, "\" RSSI=");
            if ((int32_t)word(data + 8) == WIFI_RSSI_UNKNOWN) d->PutStr(d, "unknown");
            else { number(d, word(data + 8)); d->PutStr(d, " dBm"); }
            d->PutStr(d, "\n");
            if (flags & WIFI_JOINING) d->PutStr(d, "joining\n");
            if (flags & WIFI_JOIN_FAILED) d->PutStr(d, "join failed: wrong passphrase, or the network is out of reach\n");
            if ((flags & WIFI_KNOWN) && !(flags & WIFI_LINK))
                d->PutStr(d, flags & WIFI_VERIFIED ? "network kept, passphrase checked\n" : "network kept\n");
            if (flags & WIFI_WORK_BUSY) d->PutStr(d, "work pending\n");
            if (flags & WIFI_SCAN_FAILED) d->PutStr(d, "scan failed\n");
            if (flags & WIFI_SCAN_TRUNCATED) d->PutStr(d, "scan truncated to 24 networks\n");
            if (count > WIFI_STATUS_NETWORKS) count = WIFI_STATUS_NETWORKS;
            for (unsigned i = 0; i < count; i++) {
                uint8_t *p = data + WIFI_STATUS_HEADER + i * WIFI_STATUS_ENTRY;
                d->PutStr(d, p[6] & 0x80 ? "protected " : "open ");
                d->PutStr(d, "channel="); number(d, p[7]);
                d->PutStr(d, " RSSI="); number(d, word(p + 8));
                d->PutStr(d, " dBm SSID=\""); name(d, p + 16, word(p + 12)); d->PutStr(d, "\"\n");
            }
            rc = 0;
        }
        e->CloseDevice(e, &r->ios2_Req);
    }
    if (r) e->FreeSysObject(e, ASOT_IOREQUEST, r);
    if (port) e->FreeSysObject(e, ASOT_PORT, port);
    e->DropInterface(e, (struct Interface *)d); e->CloseLibrary(e, dos);
    return rc;
}
