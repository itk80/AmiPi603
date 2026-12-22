/* SPDX-License-Identifier: MPL-2.0 */
/* OS4 shell: wifistatus [scan|refresh]. No libc or linear-varargs calls. */
#include <dos/dos.h>
#include <exec/execbase.h>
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

static int argument(const char *args, int length, const char *want)
{
    int i = 0;
    while (i < length && (args[i] == ' ' || args[i] == '\t')) i++;
    while (*want && i < length && args[i] == *want) { i++; want++; }
    if (*want) return 0;
    while (i < length && (args[i] == ' ' || args[i] == '\t' || args[i] == '\n' || args[i] == '\r')) i++;
    return i == length || args[i] == 0;
}

int _start(char *args, int length, struct ExecBase *sys)
{
    struct ExecIFace *e = (struct ExecIFace *)sys->MainInterface;
    struct Library *dos = e->OpenLibrary(e, "dos.library", 50);
    struct DOSIFace *d = dos ? (struct DOSIFace *)e->GetInterface(e, dos, "main", 1, 0) : 0;
    int rc = 20, command = WIFI_GET_STATUS;
    static uint8_t data[WIFI_STATUS_SIZE];
    if (!d) { if (dos) e->CloseLibrary(e, dos); return rc; }
    if (argument(args, length, "scan")) command = WIFI_SCAN;
    else if (argument(args, length, "refresh")) command = WIFI_REFRESH;
    else if (!argument(args, length, "")) {
        d->PutStr(d, "Usage: wifistatus [scan|refresh]\n");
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
        if (e->DoIO(e, &r->ios2_Req))
            d->PutStr(d, "WIFI busy/unavailable; retry after scan/refresh finishes\n");
        else if (command != WIFI_GET_STATUS) {
            d->PutStr(d, "WIFI request queued; read wifistatus again after scan/refresh\n"); rc = 0;
        } else if (r->ios2_DataLength != sizeof(data) || word(data) != 1)
            d->PutStr(d, "WIFI FAIL status version/size\n");
        else {
            uint32_t flags = word(data + 4), count = word(data + 48);
            d->PutStr(d, flags & WIFI_RADIO ? "radio " : "wired/fake ");
            d->PutStr(d, flags & WIFI_LINK ? "link up SSID=\"" : "link down SSID=\"");
            name(d, data + 16, word(data + 12)); d->PutStr(d, "\" RSSI=");
            if ((int32_t)word(data + 8) == WIFI_RSSI_UNKNOWN) d->PutStr(d, "unknown");
            else { number(d, word(data + 8)); d->PutStr(d, " dBm"); }
            d->PutStr(d, "\n");
            if (flags & WIFI_WORK_BUSY) d->PutStr(d, "work pending\n");
            if (flags & WIFI_SCAN_FAILED) d->PutStr(d, "scan failed\n");
            if (flags & WIFI_SCAN_TRUNCATED) d->PutStr(d, "scan truncated to 24 BSSIDs\n");
            if (count > WIFI_STATUS_NETWORKS) count = WIFI_STATUS_NETWORKS;
            for (unsigned i = 0; i < count; i++) {
                uint8_t *p = data + WIFI_STATUS_HEADER + i * WIFI_STATUS_ENTRY;
                d->PutStr(d, "channel="); number(d, (p[6] << 8) | p[7]);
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
