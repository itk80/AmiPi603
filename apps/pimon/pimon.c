/* SPDX-License-Identifier: MPL-2.0 */
/*
    PiMon for AmigaOS 4: a window about the Raspberry Pi and the firmware behind the PiStorm, read from the monitor port
    of the firmware (0x00f70400, see MonitorPort() in the firmware), with two more pages: the AmigaOS tasks (CPU share
    sampled 50 times a second, stack, Break, Kill, priority) and the system (versions, drivers, loaded libraries).
    COMPACT: the title bar only; ONCE: one printout; TASKS: the tasks printed; REPORT: a file for a problem report.
*/
#include <stdint.h>

#define LINES 10
#define WIDTH 72

struct Line { const char *label; char value[WIDTH]; };

static char *text(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }

static char *number(char *p, uint32_t n, unsigned digits)
{
    char d[10];
    unsigned count = 0;
    do { d[count++] = '0' + n % 10; n /= 10; } while (n);
    while (count < digits) d[count++] = '0';
    while (count) *p++ = d[--count];
    *p = 0;
    return p;
}

static char *hex(char *p, uint32_t n)
{
    for (int i = 28; i >= 0; i -= 4) *p++ = "0123456789abcdef"[(n >> i) & 15];
    *p = 0;
    return p;
}

/* The name of the board from the revision code of the Raspberry Pi firmware (new style codes only) */
static const char *model(uint32_t revision)
{
    if (!(revision & 0x800000)) return "Raspberry Pi";
    switch ((revision >> 4) & 0xff) {
        case 0x08: return "Raspberry Pi 3 Model B";
        case 0x0d: return "Raspberry Pi 3 Model B+";
        case 0x0e: return "Raspberry Pi 3 Model A+";
        case 0x10: return "Compute Module 3+";
        case 0x11: return "Raspberry Pi 4 Model B";
        case 0x12: return "Raspberry Pi Zero 2 W";
        case 0x13: return "Raspberry Pi 400";
        case 0x14: return "Compute Module 4";
        case 0x15: return "Compute Module 4S";
        case 0x17: return "Raspberry Pi 5";
        default:   return "Raspberry Pi";
    }
}

/* The registers of the port (32 words) as lines; bus_rate is the accesses per second since the previous sample */
static void format(struct Line line[LINES], const uint32_t reg[32], uint32_t bus_rate, int gui)
{
    static const char *const labels[LINES] = {
        "Board", "Temperature", "CPU clock", "Core voltage", "Power", "Running for", "Network cable", "Amiga bus",
        "Emulation", "Firmware"
    };
    const uint32_t flags = reg[3], revision = reg[7], up = reg[8];
    char *p;

    for (int i = 0; i < LINES; i++) { line[i].label = labels[i]; line[i].value[0] = 0; }

    p = text(line[0].value, model(revision));
    if (revision & 0x800000) {
        p = text(p, ", "); p = number(p, (256u << ((revision >> 20) & 7)) / 1024, 1);
        p = text(p, " GB, rev 1."); p = number(p, revision & 15, 1);
    }
    p = text(p, " ("); p = hex(p, revision); p = text(p, ")");

    if (!reg[1]) p = text(line[1].value, "no sample yet");
    else {
        const uint32_t tenths = (reg[2] + 50) / 100;
        p = number(line[1].value, tenths / 10, 1); *p++ = '.'; p = number(p, tenths % 10, 1);
        *p++ = ' '; if (gui) *p++ = (char)0xb0; p = text(p, "C");
        if (reg[2] >= 80000) p = text(p, "  HOT");
    }

    p = number(line[2].value, (reg[4] + 500000) / 1000000, 1); p = text(p, " MHz set, ");
    p = number(p, (reg[5] + 500000) / 1000000, 1); p = text(p, " MHz measured");

    p = number(line[3].value, reg[6] / 1000000, 1); *p++ = '.'; p = number(p, reg[6] % 1000000 / 100, 4); p = text(p, " V");

    p = line[4].value;
    if (flags & 1) p = text(p, "UNDER-VOLTAGE ");
    if (flags & 2) p = text(p, "clock capped ");
    if (flags & 4) p = text(p, "THROTTLED ");
    if (flags & 8) p = text(p, "temperature limit ");
    if (!(flags & 15)) p = text(p, "good");
    if (flags & 0xf0000) {
        p = text(p, flags & 15 ? "| earlier:" : ", but earlier:");
        if (flags & 0x10000) p = text(p, " under-voltage");
        if (flags & 0x20000) p = text(p, " clock capped");
        if (flags & 0x40000) p = text(p, " throttled");
        if (flags & 0x80000) p = text(p, " temperature limit");
    }

    p = line[5].value;
    if (up >= 86400) { p = number(p, up / 86400, 1); p = text(p, " d "); }
    p = number(p, up % 86400 / 3600, 1); p = text(p, " h "); p = number(p, up % 3600 / 60, 2); p = text(p, " min ");
    p = number(p, up % 60, 2); p = text(p, " s");

    p = text(line[6].value, reg[9] & 1 ? "link up" : "no link");
    p = text(p, reg[9] & 2 ? ", used by AmigaOS" : ", not used by AmigaOS");

    p = number(line[7].value, bus_rate, 1); p = text(p, " accesses per second");

    if (!reg[10]) p = text(line[8].value, "all cores running");
    else {
        p = text(line[8].value, "FAULT, stopped cores:");
        for (int i = 0; i < 4; i++) if (reg[10] & (1u << i)) { *p++ = ' '; p = number(p, i, 1); }
    }

    p = line[9].value;
    for (int i = 16; i < 32; i++)
        for (int k = 24; k >= 0; k -= 8) {
            const char c = (char)(reg[i] >> k);
            if (!c) { i = 32; break; }
            if (p - line[9].value < WIDTH - 1) *p++ = c;
        }
    *p = 0;
    if (line[9].value[0] == '$') {                   /* "$VER: " in front of the text */
        const char *from = line[9].value;
        while (*from && *from != ' ') from++;
        text(line[9].value, *from ? from + 1 : from);
    }
}

/* 0 no argument, 1 ONCE, 2 COMPACT, 4 TASKS, -1 anything else */
static int arguments(const char *args, int length)
{
    static const char *const words[] = { "once", "compact", "", "tasks" };
    while (length && *args <= ' ') { ++args; --length; }
    while (length && args[length-1] <= ' ') --length;
    if (!length) return 0;
    for (int w = 0; w < 4; w++) {
        int j = 0;
        if (!words[w][0]) continue;
        while (j < length && words[w][j] && (args[j] | 32) == words[w][j]) j++;
        if (j == length && !words[w][j]) return w + 1;
    }
    return -1;
}

/* "REPORT" with an optional file name after it: the start of the name in args (length left in *n), or 0 */
static const char *report(const char *args, int length, int *n)
{
    static const char word[] = "report";
    int j = 0;
    while (length && *args <= ' ') { ++args; --length; }
    while (length && args[length-1] <= ' ') --length;
    while (j < length && word[j] && (args[j] | 32) == word[j]) j++;
    if (word[j] || (j < length && args[j] > ' ')) return 0;
    while (j < length && args[j] <= ' ') j++;
    *n = length - j;
    return args + j;
}

/* How warm: 0 fine, 1 warm (65 C and more), 2 hot (80 C and more, where the Pi starts to slow itself down) */
static int level(uint32_t mc) { return mc >= 80000 ? 2 : mc >= 65000 ? 1 : 0; }

/* Where a temperature falls on a scale of span pixels that runs from 30 C to 90 C */
static int scale(uint32_t mc, int span)
{
    if (mc <= 30000) return 0;
    if (mc >= 90000) return span;
    return (int)((uint64_t)(mc - 30000) * span / 60000);
}

/* The last temperatures, oldest first: five minutes at one sample in two seconds */
#define HISTORY 150
static uint32_t history[HISTORY];
static int history_n;

static void remember(uint32_t mc)
{
    if (history_n == HISTORY) {
        for (int i = 1; i < HISTORY; i++) history[i - 1] = history[i];
        history_n--;
    }
    history[history_n++] = mc;
}

/* 0 nothing wrong, 1 something was wrong earlier, 2 something is wrong now */
static int trouble(const uint32_t reg[32])
{
    return (reg[3] & 15) || reg[10] || (reg[1] && level(reg[2]) == 2) ? 2 : (reg[3] & 0xf0000) ? 1 : 0;
}

/* The title of the small window: board, temperature and the one thing that matters most */
static void compact(char out[WIDTH], const uint32_t reg[32], int gui)
{
    const uint32_t tenths = (reg[2] + 50) / 100;
    char *p = text(out, model(reg[7]));
    p = text(p, "  ");
    if (!reg[1]) p = text(p, "--.-");
    else { p = number(p, tenths / 10, 1); *p++ = '.'; p = number(p, tenths % 10, 1); }
    *p++ = ' '; if (gui) *p++ = (char)0xb0; p = text(p, "C  ");
    text(p, reg[10] ? "FAULT" : reg[3] & 1 ? "UNDER-VOLTAGE" : reg[3] & 4 ? "THROTTLED" : reg[3] & 10 ? "LIMITED" :
            reg[1] && level(reg[2]) == 2 ? "HOT" : reg[3] & 0xf0000 ? "ok now" : "ok");
}

/* One task for the process list. samples: how often it was found running out of total; stack in bytes. */
struct TaskRow { char name[32]; void *task; int process, pri, state; uint32_t samples, stack_used, stack_size; int code; };
enum { ST_RUN, ST_READY, ST_WAIT };
enum { CODE_UNKNOWN, CODE_PPC, CODE_68K };          /* what the code a process runs now is */

/* name (padded), kind, priority, state, CPU share and stack, in columns for a fixed-width font */
/* The word for the KIND column of the window: the code a process runs now, if known */
static const char *kind_word(const struct TaskRow *t)
{
    return t->code == CODE_PPC ? "PPC" : t->code == CODE_68K ? "68k" : t->process ? "process" : "task";
}

static void task_line(char out[96], const struct TaskRow *t, uint32_t total)
{
    static const char *const states[3] = { "running", "ready", "waiting" };
    char *p = out;
    int n = 0;
    while (t->name[n] && n < 30) { *p++ = t->name[n]; n++; }
    while (n++ < 31) *p++ = ' ';
    /* KIND: PPC or 68k for a process whose running code is known, else proc or task */
    p = text(p, t->code == CODE_PPC ? "PPC  " : t->code == CODE_68K ? "68k  " : t->process ? "proc " : "task ");
    {
        const int pri = t->pri < 0 ? -t->pri : t->pri;
        char num[8];
        char *q = number(num, pri, 1);
        int w = (int)(q - num) + (t->pri < 0);
        while (w++ < 4) *p++ = ' ';
        if (t->pri < 0) *p++ = '-';
        p = text(p, num);
    }
    *p++ = ' '; *p++ = ' ';
    p = text(p, states[t->state]);
    for (n = 7 - (int)(t->state == ST_RUN ? 7 : t->state == ST_READY ? 5 : 7); n > 0; n--) *p++ = ' ';
    {
        /* tenths of a percent, right aligned in 6 */
        const uint32_t pm = total ? (t->samples * 1000 + total / 2) / total : 0;
        char num[16], *q = number(num, pm / 10, 1);
        q = text(q, ".");
        number(q, pm % 10, 1);
        for (n = 7 - (int)(text(num, num) - num); n > 0; n--) *p++ = ' ';
        p = text(p, num);
        p = text(p, " %");
    }
    p = text(p, "   ");
    if (t->stack_size) {
        if (t->stack_used) { p = number(p, (t->stack_used + 1023) / 1024, 1); p = text(p, " / "); }
        p = number(p, (t->stack_size + 1023) / 1024, 1);
        p = text(p, " KB");
    } else p = text(p, "-");
}

/* The network line. ip: the address of AmigaOS, 0 if it has none. link: 1 the frames go by radio, 0 by cable,
   -1 neither. name: the wireless network ("" if not known) */
static void network(char out[WIDTH], uint32_t ip, int link, const char *name)
{
    char *p = out;
    if (ip) {
        for (int k = 24; k >= 0; k -= 8) { p = number(p, (ip >> k) & 255, 1); if (k) *p++ = '.'; }
        if (link >= 0) p = text(p, ", ");
    }
    if (link == 1) {
        p = text(p, "Wi-Fi");
        if (name[0]) { p = text(p, " \""); for (int i = 0; name[i] && i < 32; i++) *p++ = name[i]; p = text(p, "\""); }
    } else if (link == 0) p = text(p, "Ethernet");
    if (!ip) text(p, link < 0 ? "not connected" : ", no IP address");
}

/* Which link carries the frames. status: the flags of the network driver (bit 0 the radio has a link, bit 11
   the frames use the cable), have: the driver gave them; without them the cable bit of the monitor port decides */
static int link_of(int have, uint32_t status, uint32_t cable)
{
    if (have) return status & 2048 ? 0 : status & 1 ? 1 : -1;
    return cable & 1 ? 0 : -1;
}

#ifdef PIMON_TEST
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    struct Line l[LINES];
    uint32_t reg[32] = { 0x41504d4e, 7, 48349, 0x50005, 1500000000, 1500398464, 862500, 0xc03141, 3725, 3, 0, 0 };
    reg[16] = 0x24564552; reg[17] = 0x3a20456d; reg[18] = 0x75363820; reg[19] = 0x31000000;
    assert(arguments("  \n", 3) == 0 && arguments(" ONce\n", 6) == 1 && arguments("once a", 6) == -1);
    format(l, reg, 1234, 0);
    assert(!strcmp(l[0].value, "Compute Module 4, 4 GB, rev 1.1 (00c03141)"));
    assert(!strcmp(l[1].value, "48.3 C"));
    assert(!strcmp(l[2].value, "1500 MHz set, 1500 MHz measured"));
    assert(!strcmp(l[3].value, "0.8625 V"));
    assert(!strcmp(l[4].value, "UNDER-VOLTAGE THROTTLED | earlier: under-voltage throttled"));
    assert(!strcmp(l[5].value, "1 h 02 min 05 s"));
    assert(!strcmp(l[6].value, "link up, used by AmigaOS"));
    assert(!strcmp(l[7].value, "1234 accesses per second"));
    assert(!strcmp(l[8].value, "all cores running"));
    assert(!strcmp(l[9].value, "Emu68 1"));
    reg[1] = 0; reg[3] = 0x50000; reg[7] = 0xb03115; reg[8] = 90061; reg[9] = 0; reg[10] = 8; reg[2] = 85000;
    format(l, reg, 0, 1);
    assert(!strcmp(l[0].value, "Raspberry Pi 4 Model B, 2 GB, rev 1.5 (00b03115)"));
    assert(!strcmp(l[1].value, "no sample yet"));
    assert(!strcmp(l[4].value, "good, but earlier: under-voltage throttled"));
    assert(!strcmp(l[5].value, "1 d 1 h 01 min 01 s"));
    assert(!strcmp(l[6].value, "no link, not used by AmigaOS"));
    assert(!strcmp(l[8].value, "FAULT, stopped cores: 3"));
    reg[1] = 1; format(l, reg, 0, 1);
    assert(!strcmp(l[1].value, "85.0 \260C  HOT"));
    {
        char t[WIDTH];
        assert(arguments("compact", 7) == 2 && arguments(" Compact \n", 10) == 2 && arguments("comp", 4) == -1);
        assert(arguments("TASKS", 5) == 4 && arguments("", 0) == 0 && arguments("x", 1) == -1);
        {
            int n = -1;
            assert(report(" Report\n", 8, &n) && n == 0);
            assert(!strncmp(report("report RAM:x.txt \n", 18, &n), "RAM:x.txt", 9) && n == 9);
            assert(!report("reports", 7, &n) && !report("once", 4, &n));
        }
        assert(level(64999) == 0 && level(65000) == 1 && level(79999) == 1 && level(80000) == 2);
        assert(scale(20000, 100) == 0 && scale(30000, 100) == 0 && scale(60000, 100) == 50 && scale(95000, 100) == 100);
        network(t, 0xc633647f, link_of(1, 1, 0), "Dom"); assert(!strcmp(t, "198.51.100.127, Wi-Fi \"Dom\""));
        network(t, 0xc6336405, link_of(1, 2048 | 1024 | 1, 3), "Dom"); assert(!strcmp(t, "198.51.100.5, Ethernet"));
        network(t, 0xc6336405, link_of(0, 0, 3), ""); assert(!strcmp(t, "198.51.100.5, Ethernet"));      /* driver without status */
        network(t, 0, link_of(1, 1, 0), ""); assert(!strcmp(t, "Wi-Fi, no IP address"));
        network(t, 0, link_of(0, 0, 0), ""); assert(!strcmp(t, "not connected"));
        network(t, 0xc6336401, link_of(1, 0, 0), ""); assert(!strcmp(t, "198.51.100.1"));
        network(t, 0, 1, "12345678901234567890123456789012"); assert(strlen(t) < WIDTH);
        for (uint32_t n = 0; n < HISTORY + 3; n++) remember(n);
        assert(history_n == HISTORY && history[0] == 3 && history[HISTORY - 1] == HISTORY + 2);
        reg[1] = 1; reg[2] = 45240; reg[3] = 0; reg[7] = 0xb03141; reg[10] = 0;
        compact(t, reg, 0); assert(!strcmp(t, "Compute Module 4  45.2 C  ok") && trouble(reg) == 0);
        reg[3] = 0x10000; compact(t, reg, 1); assert(!strcmp(t, "Compute Module 4  45.2 \260C  ok now") && trouble(reg) == 1);
        reg[3] = 0x50005; compact(t, reg, 0); assert(!strcmp(t, "Compute Module 4  45.2 C  UNDER-VOLTAGE") && trouble(reg) == 2);
        reg[3] = 0; reg[2] = 81000; compact(t, reg, 0); assert(!strcmp(t, "Compute Module 4  81.0 C  HOT") && trouble(reg) == 2);
        reg[10] = 8; compact(t, reg, 0); assert(!strcmp(t, "Compute Module 4  81.0 C  FAULT"));
    }
    {
        struct TaskRow r = { "Workbench", 0, 1, 1, ST_WAIT, 25, 9000, 65536, CODE_UNKNOWN };
        char out[96];
        task_line(out, &r, 1000);
        assert(!strcmp(out, "Workbench                      proc    1  waiting    2.5 %   9 / 64 KB"));
        struct TaskRow s = { "input.device very long name for", 0, 0, -20, ST_RUN, 1000, 0, 0, CODE_UNKNOWN };
        task_line(out, &s, 1000);
        assert(!strcmp(out, "input.device very long name fo task  -20  running  100.0 %   -"));
        struct TaskRow z = { "x", 0, 0, 127, ST_READY, 0, 1, 4096, CODE_UNKNOWN };
        task_line(out, &z, 0);
        assert(!strcmp(out, "x                              task  127  ready      0.0 %   1 / 4 KB"));
        struct TaskRow ppc = { "MiniSlug.exe", 0, 1, 0, ST_READY, 0, 1, 4096, CODE_PPC };
        task_line(out, &ppc, 0);
        assert(!strcmp(out, "MiniSlug.exe                   PPC     0  ready      0.0 %   1 / 4 KB"));
        struct TaskRow old = { "C:amigentd", 0, 1, 2, ST_WAIT, 0, 1, 4096, CODE_68K };
        task_line(out, &old, 0);
        assert(!strcmp(out, "C:amigentd                     68k     2  waiting    0.0 %   1 / 4 KB"));
        assert(!strcmp(kind_word(&old), "68k") && !strcmp(kind_word(&ppc), "PPC") && !strcmp(kind_word(&r), "process") &&
               !strcmp(kind_word(&z), "task"));
    }
    puts("PASS PiMon lines: board, temperature, clock, voltage, flags, time, cable, bus, faults, version, task rows, PPC/68k");
    return 0;
}
#else
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <exec/execbase.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <graphics/view.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/intuition.h>
#include <interfaces/graphics.h>
#include <interfaces/diskfont.h>
#include <graphics/gfx.h>
#include <graphics/gfxbase.h>
#include <exec/exectags.h>
#include <dos/dostags.h>
#include <devices/sana2.h>
#include <interfaces/bsdsocket.h>

static volatile uint32_t *const port = (volatile uint32_t *)0x00f70400;

/* The compiler copies and clears structures with these; there is no C library here */
void *memcpy(void *d, const void *s, __SIZE_TYPE__ n) { uint8_t *x = d; const uint8_t *y = s; while (n--) *x++ = *y++; return d; }
void *memset(void *d, int c, __SIZE_TYPE__ n) { uint8_t *x = d; while (n--) *x++ = (uint8_t)c; return d; }

/* Take the registers and ask for the next sample; the rate of the bus from the previous call */
/* The address and the link, asked from the TCP/IP stack and from the network driver; into line 6 */
static char net_label[20];
static void take_network(struct ExecIFace *e, struct Line line[LINES], const uint32_t reg[32])
{
    static uint8_t status[56 + 24 * 48];            /* WIFI_STATUS_SIZE of the driver */
    struct Library *base = e->OpenLibrary(e, "bsdsocket.library", 4);
    struct SocketIFace *so = base ? (struct SocketIFace *)e->GetInterface(e, base, "main", 1, 0) : 0;
    struct MsgPort *mp = e->AllocSysObject(e, ASOT_PORT, 0);
    struct TagItem tags[] = { { ASOIOR_Size, sizeof(struct IOSana2Req) }, { ASOIOR_ReplyPort, (uint32)mp }, { TAG_END, 0 } };
    struct IOSana2Req *net = mp ? e->AllocSysObject(e, ASOT_IOREQUEST, tags) : 0;
    uint32_t ip = so ? (uint32_t)so->gethostid(so) : 0, flags = 0;
    char name[33] = "";
    int have = 0, link;

    if (net && !e->OpenDevice(e, "amigappc-net.device", 0, &net->ios2_Req, 0)) {
        net->ios2_Req.io_Command = 0x8000;          /* WIFI_GET_STATUS; a driver without the radio refuses it */
        net->ios2_Data = status;
        net->ios2_DataLength = sizeof(status);
        if (!e->DoIO(e, &net->ios2_Req) && status[3] == 1 && !status[0] && !status[1] && !status[2]) {
            const uint32_t n = status[15] > 32 ? 32 : status[15];
            have = 1;
            flags = ((uint32_t)status[4] << 24) | (status[5] << 16) | (status[6] << 8) | status[7];
            for (uint32_t i = 0; i < n; i++) name[i] = status[16 + i] >= 32 && status[16 + i] != 127 ? status[16 + i] : '?';
            name[n] = 0;
        }
        e->CloseDevice(e, &net->ios2_Req);
    }
    link = link_of(have, flags, reg[9]);
    line[6].label = "Network";
    network(line[6].value, ip, link, name);
    text(net_label, link == 1 ? "Network (Wi-Fi)" : link == 0 ? "Network (Ethernet)" : "Network");
    if (net) e->FreeSysObject(e, ASOT_IOREQUEST, net);
    if (mp) e->FreeSysObject(e, ASOT_PORT, mp);
    if (so) e->DropInterface(e, (struct Interface *)so);
    if (base) e->CloseLibrary(e, base);
}

static void sample(uint32_t reg[32], uint32_t *rate)
{
    static uint32_t bus, at;

    for (int i = 0; i < 32; i++) reg[i] = port[i];
    *rate = at && reg[8] > at ? (reg[11] - bus) / (reg[8] - at) : 0;
    if (reg[8] != at) { bus = reg[11]; at = reg[8]; }
    port[1] = 1;
}

static int length(const char *s) { int n = 0; while (s[n]) n++; return n; }

/* 1 when the window was closed or Ctrl-C came; otherwise back after two seconds */
static int wait(struct ExecIFace *e, struct DOSIFace *d, struct Window *win)
{
    for (int ticks = 0; ticks < 10; ticks++) {
        struct Message *msg = e->GetMsg(e, win->UserPort);
        if (msg) { e->ReplyMsg(e, msg); return 1; }
        if (e->SetSignal(e, 0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) return 1;
        d->Delay(d, 10);
    }
    return 0;
}

/* The small window: everything in its title bar, in front of the other windows */
static int small(struct ExecIFace *e, struct DOSIFace *d, struct IntuitionIFace *in)
{
    struct Screen *screen = in->LockPubScreen(in, 0);
    if (!screen) return 20;
    char title[2][WIDTH];
    uint32_t reg[32], rate;
    unsigned slot = 0;
    const unsigned width = 46 * screen->RastPort.Font->tf_XSize + 60;

    port[1] = 1;
    d->Delay(d, 35);
    sample(reg, &rate);
    compact(title[0], reg, 1);
    struct TagItem tags[] = {
        { WA_PubScreen, (uint32_t)screen }, { WA_Title, (uint32_t)title[0] },
        { WA_Width, width }, { WA_InnerHeight, 1 },
        { WA_Left, screen->Width > width + 8 ? screen->Width - width - 8 : 0 },
        { WA_Top, screen->BarHeight + 7 }, { WA_Activate, 0 },
        { WA_DragBar, 1 }, { WA_CloseGadget, 1 }, { WA_StayTop, 1 },
        { WA_IDCMP, IDCMP_CLOSEWINDOW }, { TAG_DONE, 0 }
    };
    struct Window *win = in->OpenWindowTagList(in, 0, tags);
    in->UnlockPubScreen(in, 0, screen);
    if (!win) return 20;
    while (!wait(e, d, win)) {
        char *next = title[slot ^ 1];
        int i = 0;
        sample(reg, &rate);
        compact(next, reg, 1);
        while (next[i] && next[i] == title[slot][i]) i++;
        if (next[i] == title[slot][i]) continue;
        slot ^= 1;
        in->SetWindowTitles(in, win, title[slot], (const char *)-1);
    }
    in->CloseWindow(in, win);
    return 0;
}

static int write_report(struct DOSIFace *d, const char *name);

/* ---------------------------------------------------------------- the large window: three pages */

static struct ExecBase *SysBase_;
static struct ExecIFace *IE;
static struct DOSIFace *ID;
static struct GraphicsIFace *IG;
static struct IntuitionIFace *II;

/* Which task the PowerPC was running, sampled 50 times a second by a process above all others: when it wakes, the
   task it took the CPU from is the first one ready. AmigaOS 4's idle.task counts as idle. */
#define SLOTS 160
static struct { void *task; uint32_t n; } counts[SLOTS];
static volatile uint32_t total_n, sampler_quit;
static struct Task *sampler_parent;
static struct Process *sampler_proc;

static int32 sampler(void)
{
    while (!sampler_quit) {
        ID->Delay(ID, 1);
        IE->Disable(IE);
        {
            struct Node *n = SysBase_->TaskReady.lh_Head;
            if (n->ln_Succ) {
                int i = 0;
                while (i < SLOTS && counts[i].task && counts[i].task != n) i++;
                if (i < SLOTS) { counts[i].task = n; counts[i].n++; }
            }
            total_n++;
        }
        IE->Enable(IE);
    }
    IE->Forbid(IE);                                  /* the code stays until this process is gone */
    IE->Signal(IE, sampler_parent, SIGBREAKF_CTRL_F);
    return 0;
}

static void sampler_start(void)
{
    struct TagItem np[] = { { NP_Entry, (uint32_t)sampler }, { NP_Name, (uint32_t)"PiMon sampler" }, { NP_Priority, 20 },
                            { NP_StackSize, 16384 }, { NP_Child, 0 }, { TAG_DONE, 0 } };
    SysBase_ = (struct ExecBase *)IE->Data.LibBase;
    sampler_parent = IE->FindTask(IE, 0);
    sampler_quit = 0;
    sampler_proc = ID->CreateNewProc(ID, np);
}

static void sampler_stop(void)
{
    if (!sampler_proc) return;
    IE->SetSignal(IE, 0, SIGBREAKF_CTRL_F);
    sampler_quit = 1;
    IE->Wait(IE, SIGBREAKF_CTRL_F);
    sampler_proc = 0;
}

#define MAX_TASKS 160
static struct TaskRow rows[MAX_TASKS];
static int row_n;
static uint32_t last_total, load_pm;               /* PowerPC load in per mille over the last period */
static uint32_t period_total;

static int same(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return !*a && !*b; }

static void add_task(struct Task *task, int state)
{
    struct TaskRow *r;
    int k = 0;
    if (row_n >= MAX_TASKS) return;
    r = &rows[row_n++];
    r->task = task;
    r->process = task->tc_Node.ln_Type == NT_PROCESS;
    r->pri = task->tc_Node.ln_Pri;
    r->state = state;
    if (task->tc_Node.ln_Name) while (k < 31 && task->tc_Node.ln_Name[k]) { r->name[k] = task->tc_Node.ln_Name[k]; k++; }
    r->name[k] = 0;
    r->stack_size = (uint32_t)task->tc_SPUpper - (uint32_t)task->tc_SPLower;
    r->stack_used = 0;                                /* tc_SPReg is not kept for waiting tasks on AmigaOS 4 */
    r->samples = 0;
    r->code = CODE_UNKNOWN;
    if (r->process && ID) {
        /* The seglist of the code the process runs now (pr_CurrentSeg). Only the documented head of a pseudo seglist is
           read: ps_Jump and ps_Entry; anything else is an old 68k hunk seglist, run by the emulation. */
        const struct PseudoSegList *ps = (const struct PseudoSegList *)BADDR(ID->GetProcSegList(ID, (struct Process *)task, GPSLF_RUN));
        if (ps) r->code = ps->ps_Jump != PSJUMP_MAGIC || !IE->IsNative(IE, ps->ps_Entry) ? CODE_68K : CODE_PPC;
    }
}

/* All tasks with their share of the samples since the previous call */
static void take_tasks(void)
{
    uint32_t idle = 0;
    row_n = 0;
    IE->Disable(IE);
    add_task(SysBase_->ThisTask, ST_RUN);
    for (struct Node *n = SysBase_->TaskReady.lh_Head; n->ln_Succ && row_n < MAX_TASKS; n = n->ln_Succ) add_task((struct Task *)n, ST_READY);
    for (struct Node *n = SysBase_->TaskWait.lh_Head; n->ln_Succ && row_n < MAX_TASKS; n = n->ln_Succ) add_task((struct Task *)n, ST_WAIT);
    period_total = total_n - last_total;
    last_total = total_n;
    for (int r = 0; r < row_n; r++)
        for (int i = 0; i < SLOTS && counts[i].task; i++)
            if (counts[i].task == rows[r].task) { rows[r].samples = counts[i].n; break; }
    for (int i = 0; i < SLOTS; i++) { counts[i].task = 0; counts[i].n = 0; }
    IE->Enable(IE);
    for (int r = 0; r < row_n; r++) if (same(rows[r].name, "idle.task")) idle += rows[r].samples;
    {
        uint32_t busy = 0;
        for (int r = 0; r < row_n; r++) if (!same(rows[r].name, "idle.task")) busy += rows[r].samples;
        load_pm = period_total ? (busy * 1000 + period_total / 2) / period_total : 0;
        if (load_pm > 1000) load_pm = 1000;
    }
    (void)idle;
}

/* ---- what the system page shows */

static struct {
    char exec_v[72], wb_v[16], cpu[64], cpu_mhz[16], rel[32], fw[WIDTH], board[WIDTH], paula[24];
    uint32_t fast_total, fast_free, chip_total, chip_free;
} si;
static const char *const driver_names[5] = { "amigappc-sd.device", "amigappc-usb.device", "amigappc-net.device",
                                             "AmigaPPCRTG.card", "W3D_AmigaPPC.library" };
static char driver_ver[5][16];
#define LIBS 160
static char lib_name[2][LIBS][40], lib_ver[2][LIBS][12];
static int lib_n[2];

static char *version_of(char *p, struct Library *l)
{
    p = number(p, l->lib_Version, 1); *p++ = '.'; return number(p, l->lib_Revision, 1);
}

static struct Library *find_lib(struct List *l, const char *name)
{
    for (struct Node *n = l->lh_Head; n->ln_Succ; n = n->ln_Succ)
        if (n->ln_Name && same(n->ln_Name, name)) return (struct Library *)n;
    return 0;
}

static void take_system(const uint32_t reg[32], const struct Line line[LINES])
{
    uint64_t speed = 0;
    const char *ms = 0;
    char *p;
    {
        struct TagItem tags[] = { { GCIT_ModelString, (uint32_t)&ms }, { GCIT_ProcessorSpeed, (uint32_t)&speed }, { TAG_DONE, 0 } };
        IE->GetCPUInfo(IE, tags);
    }
    p = version_of(si.exec_v, &SysBase_->LibNode);
    if (SysBase_->LibNode.lib_IdString) {
        /* "exec 54.57 (29.7.2023)": the date in brackets */
        const char *s = (const char *)SysBase_->LibNode.lib_IdString;
        while (*s && *s != '(') s++;
        if (*s) { *p++ = ' '; while (*s && *s != ')' && p - si.exec_v < 60) *p++ = *s++; if (*s) *p++ = ')'; *p = 0; }
    }
    {
        struct Library *v = IE->OpenLibrary(IE, "version.library", 0);
        si.wb_v[0] = 0;
        if (v) { version_of(si.wb_v, v); IE->CloseLibrary(IE, v); }
    }
    p = text(si.cpu, "PowerPC ");
    p = text(p, ms ? ms : "");
    text(p, " (emulated)");
    p = number(si.cpu_mhz, (uint32_t)(speed / 1000000), 1); text(p, " MHz");
    si.fast_total = IE->AvailMem(IE, MEMF_ANY | MEMF_TOTAL); si.fast_free = IE->AvailMem(IE, MEMF_ANY);
    si.chip_total = IE->AvailMem(IE, MEMF_CHIP | MEMF_TOTAL); si.chip_free = IE->AvailMem(IE, MEMF_CHIP);
    {
        const uint32_t rel = port[0x84 / 4], clock = port[0x80 / 4];
        p = si.rel;
        if (rel) { p = number(p, rel >> 16 & 255, 1); *p++ = '.'; p = number(p, rel >> 8 & 255, 1); *p++ = '.'; p = number(p, rel & 255, 1); }
        else p = text(p, "development build");
        text(p, clock == 3546895 ? " \267 PAL" : clock == 3579545 ? " \267 NTSC" : "");
        p = si.paula;
        if (clock) { p = number(p, clock, 1); text(p, " Hz"); } else text(p, "not reported");
    }
    text(si.fw, line[9].value);
    text(si.board, line[0].value);
    for (int i = 0; i < 5; i++) {
        struct Library *l = find_lib(&SysBase_->DeviceList, driver_names[i]);
        if (!l) l = find_lib(&SysBase_->LibList, driver_names[i]);
        driver_ver[i][0] = 0;
        if (l) version_of(driver_ver[i], l);
    }
    IE->Forbid(IE);
    for (int w = 0; w < 2; w++) {
        struct List *l = w ? &SysBase_->DeviceList : &SysBase_->LibList;
        lib_n[w] = 0;
        for (struct Node *n = l->lh_Head; n->ln_Succ && lib_n[w] < LIBS; n = n->ln_Succ) {
            int k = 0;
            if (!n->ln_Name) continue;
            while (k < 39 && n->ln_Name[k]) { lib_name[w][lib_n[w]][k] = n->ln_Name[k]; k++; }
            lib_name[w][lib_n[w]][k] = 0;
            version_of(lib_ver[w][lib_n[w]], (struct Library *)n);
            lib_n[w]++;
        }
    }
    IE->Permit(IE);
    (void)reg;
}

/* ---- drawing: everything goes to a bitmap off the screen, then to the window in one blit */

enum { C_FRAME, C_PANEL, C_BORDER, C_TEXT, C_MUTED, C_BLUE, C_BLUE2, C_BLUE3, C_TRACK, C_AMBER, C_AMBER_T, C_RED,
       C_GREEN, C_GREEN_T, C_GREEN_BG, C_SEL_BG, C_GRAPH_BG, C_HEAD_BG, C_WHITE, C_FILL, C_LINE, C_OUTER, COLORS };
static const uint32_t palette[COLORS] = {
    0xeef2f7, 0xffffff, 0xd5dde8, 0x1d2733, 0x5b6b80, 0x3f6db3, 0x7d9fd6, 0xb6c8e8, 0xe3e9f1, 0xc98500, 0x8a5a00, 0xb3261e,
    0x1f8a3b, 0x1f6a30, 0xe3f3e7, 0xf2f6fc, 0xf6f8fb, 0xf2f5f9, 0xffffff, 0xdfe7f4, 0xeef2f7, 0xb8c4d3 };
static int32_t pens[COLORS];

static struct RastPort brp;                         /* the bitmap's RastPort */
static struct BitMap *bm;
static struct TextFont *f_ui, *f_small, *f_big, *f_mono, *f_mono_big;
static int W, H;

static int truecolor;                               /* RTG screen: colours as RGB, no pens needed */
static void pen(int c)
{
    if (truecolor) {
        struct TagItem tags[] = { { RPTAG_APenColor, 0xff000000u | palette[c] }, { TAG_DONE, 0 } };
        IG->SetRPAttrsA(IG, &brp, tags);
    } else IG->SetAPen(IG, &brp, pens[c]);
}
static void box(int x, int y, int w, int h, int c) { if (w > 0 && h > 0) { pen(c); IG->RectFill(IG, &brp, x, y, x + w - 1, y + h - 1); } }
static void frame(int x, int y, int w, int h, int c, int ground)
{
    box(x, y, w, 1, c); box(x, y + h - 1, w, 1, c); box(x, y, 1, h, c); box(x + w - 1, y, 1, h, c);
    pen(ground);                                     /* the corners a little round */
    IG->WritePixel(IG, &brp, x, y); IG->WritePixel(IG, &brp, x + w - 1, y);
    IG->WritePixel(IG, &brp, x, y + h - 1); IG->WritePixel(IG, &brp, x + w - 1, y + h - 1);
}
static void card(int x, int y, int w, int h) { box(x, y, w, h, C_PANEL); frame(x, y, w, h, C_BORDER, C_PANEL); }
static int text_w(struct TextFont *f, const char *s) { IG->SetFont(IG, &brp, f); return IG->TextLength(IG, &brp, s, length(s)); }
/* s at x, its top at y, clipped to max_w (0: no limit); returns the x after it */
static int put(int x, int y, const char *s, struct TextFont *f, int c, int bold, int max_w)
{
    uint32_t n = length(s);
    IG->SetFont(IG, &brp, f);
    IG->SetSoftStyle(IG, &brp, bold ? FSF_BOLD : 0, FSF_BOLD);
    IG->SetDrMd(IG, &brp, JAM1);
    pen(c);
    if (max_w > 0) {
        struct TextExtent te;
        n = IG->TextFit(IG, &brp, s, n, &te, 0, 1, max_w, f->tf_YSize + 4);
    }
    IG->Move(IG, &brp, x, y + f->tf_Baseline);
    IG->Text(IG, &brp, s, n);
    IG->SetSoftStyle(IG, &brp, 0, FSF_BOLD);
    return brp.cp_x;
}
static void put_right(int right, int y, const char *s, struct TextFont *f, int c, int bold) { put(right - text_w(f, s), y, s, f, c, bold, 0); }
static void bar(int x, int y, int w, int h, uint32_t pm, int c, int track)
{
    box(x, y, w, h, track);
    if (pm) box(x, y, (int)((uint64_t)w * (pm > 1000 ? 1000 : pm) / 1000), h, c);
}

/* An angle in radians, clockwise from straight up, for a point dx to the right and dy down of the centre */
static float clock_angle(float dx, float dy)
{
    const float x = -dy, y = dx;                     /* atan2(y, x) with the axes turned */
    const float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    float a;
    if (ax < 1e-6f && ay < 1e-6f) return 0;
    if (ax > ay) { const float z = ay / ax; a = z * (0.7853982f + 0.273f * (1 - z)); }
    else { const float z = ax / ay; a = 1.5707963f - z * (0.7853982f + 0.273f * (1 - z)); }
    if (x < 0) a = 3.1415927f - a;
    if (y < 0) a = -a;
    return a < 0 ? a + 6.2831853f : a;
}
static void ring(int cx, int cy, int r_out, int r_in, uint32_t pm, int c)
{
    const float limit = 6.2831853f * (pm > 1000 ? 1000 : pm) / 1000;
    for (int dy = -r_out; dy <= r_out; dy++)
        for (int dx = -r_out; dx <= r_out; dx++) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > r_out * r_out || d2 < r_in * r_in) continue;
            pen(clock_angle((float)dx, (float)dy) <= limit ? c : C_TRACK);
            IG->WritePixel(IG, &brp, cx + dx, cy + dy);
        }
}

/* ---- clickable places, collected while drawing */

enum { H_TAB = 1, H_CHIP, H_SORT, H_ROW, H_BTN, H_SEARCH, H_TRACK, H_LIBCHIP, H_LIBTRACK, H_UPDATE, H_REPORT };
static struct { int x, y, w, h, id, arg; } hits[128];
static int hit_n;
static void hit(int x, int y, int w, int h, int id, int arg)
{
    if (hit_n < 128) { hits[hit_n].x = x; hits[hit_n].y = y; hits[hit_n].w = w; hits[hit_n].h = h; hits[hit_n].id = id; hits[hit_n].arg = arg; hit_n++; }
}

/* ---- state of the window */

static int page, filter, sort_col = 4, selected_task_i = -1, top_row, lib_page, lib_top, searching;
static void *selected_task;
static char search[32];
static int view[MAX_TASKS], view_n, rows_visible, libs_visible;
static int drag;                                   /* 1 dragging the task scroller, 2 the library scroller */
static int track_y, track_h;                        /* of the scroller being shown */

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int contains(const char *s, const char *q)
{
    if (!*q) return 1;
    for (; *s; s++) {
        int k = 0;
        while (q[k] && lower(s[k]) == lower(q[k])) k++;
        if (!q[k]) return 1;
    }
    return 0;
}
static int is_idle(const struct TaskRow *r) { return same(r->name, "idle.task"); }
static int active(const struct TaskRow *r) { return r->samples > 0 && !is_idle(r); }

static int before(const struct TaskRow *a, const struct TaskRow *b)
{
    const char *x = a->name, *y = b->name;
    switch (sort_col) {
    case 2: if (a->pri != b->pri) return a->pri > b->pri; break;
    case 4: if (a->samples != b->samples) return a->samples > b->samples; break;
    case 5: if (a->stack_size != b->stack_size) return a->stack_size > b->stack_size; break;
    case 1: if (a->process != b->process) return a->process > b->process; break;
    case 3: if (a->state != b->state) return a->state < b->state; break;
    }
    while (*x && lower(*x) == lower(*y)) { x++; y++; }
    return lower(*x) < lower(*y);
}

static void make_view(void)
{
    view_n = 0;
    selected_task_i = -1;
    for (int r = 0; r < row_n; r++) {
        const struct TaskRow *t = &rows[r];
        if ((filter == 1 && !active(t)) || (filter == 2 && !t->process) || (filter == 3 && t->process)) continue;
        if (!contains(t->name, search)) continue;
        view[view_n++] = r;
    }
    for (int a = 1; a < view_n; a++)
        for (int b = a; b > 0 && before(&rows[view[b]], &rows[view[b - 1]]); b--) { int x = view[b]; view[b] = view[b - 1]; view[b - 1] = x; }
    for (int v = 0; v < view_n; v++) if (rows[view[v]].task == selected_task) selected_task_i = view[v];
    if (top_row > view_n - rows_visible) top_row = view_n - rows_visible;
    if (top_row < 0) top_row = 0;
}

/* A scroll bar: track at x,y of h, first shown of total with shown visible */
static void scroller(int x, int y, int h, int first, int shown, int total, int id)
{
    box(x, y, 8, h, C_TRACK);
    if (total > shown) {
        const int kh = h * shown / total < 24 ? 24 : h * shown / total;
        const int ky = y + (h - kh) * first / (total - shown);
        box(x + 1, ky, 6, kh, C_BLUE2);
    } else box(x + 1, y, 6, h, C_BLUE3);
    hit(x - 4, y, 16, h, id, 0);
    track_y = y; track_h = h;
}

static void button(int x, int y, int w, int h, const char *label, int style, int id, int arg)
{
    /* style 0 plain, 1 filled blue, 2 red outline */
    const int ground = style == 1 ? C_BLUE : C_PANEL, edge = style == 1 ? C_BLUE : style == 2 ? C_RED : C_OUTER;
    box(x, y, w, h, ground);
    frame(x, y, w, h, edge, C_PANEL);
    put(x + (w - text_w(f_ui, label)) / 2, y + (h - f_ui->tf_YSize) / 2, label, f_ui, style == 1 ? C_WHITE : style == 2 ? C_RED : C_TEXT, 1, 0);
    hit(x, y, w, h, id, arg);
}

static int chip(int x, int y, const char *label, int on, int id, int arg)
{
    const int w = text_w(f_small, label) + 22, h = f_small->tf_YSize + 10;
    box(x, y, w, h, on ? C_BLUE : C_PANEL);
    frame(x, y, w, h, on ? C_BLUE : C_OUTER, C_PANEL);
    put(x + 11, y + 5, label, f_small, on ? C_WHITE : C_TEXT, on, 0);
    hit(x, y, w, h, id, arg);
    return x + w + 6;
}

/* ---- the pages */

static int tab_bottom, content_x, content_y, content_w, content_h;

static void draw_frame(void)
{
    static const char *const names[3] = { "Raspberry Pi", "Processes", "System" };
    const int th = f_ui->tf_YSize + 16;
    int x = 14;
    box(0, 0, W, H, C_FRAME);
    tab_bottom = 10 + th;
    box(0, tab_bottom, W, 1, C_OUTER);
    for (int i = 0; i < 3; i++) {
        const int w = text_w(f_ui, names[i]) + 36;
        if (i == page) {
            box(x, 10, w, th + 1, C_PANEL);
            box(x, 10, w, 1, C_OUTER); box(x, 10, 1, th, C_OUTER); box(x + w - 1, 10, 1, th, C_OUTER);
        }
        put(x + 18, 10 + (th - f_ui->tf_YSize) / 2, names[i], f_ui, i == page ? C_TEXT : C_MUTED, i == page, 0);
        hit(x, 10, w, th, H_TAB, i);
        x += w + 4;
    }
    box(0, tab_bottom + 1, W, H - tab_bottom - 1, C_PANEL);
    content_x = 16; content_y = tab_bottom + 14; content_w = W - 32; content_h = H - content_y - 14;
}

static void draw_pi(const uint32_t reg[32], const struct Line line[LINES], uint32_t rate)
{
    const int gap = 12, sh = f_small->tf_YSize, bh = f_big->tf_YSize, fh = f_ui->tf_YSize;
    const int tw = (content_w - 3 * gap) / 4, tile_h = sh + bh + sh + 30;
    int y = content_y;
    char v[WIDTH], s[WIDTH], *p;
    /* the four tiles */
    for (int i = 0; i < 4; i++) {
        const int x = content_x + i * (tw + gap);
        int tx = x + 14, sub_c = C_MUTED;
        card(x, y, tw, tile_h);
        v[0] = s[0] = 0;
        if (i == 0) {
            const int lv = reg[1] ? level(reg[2]) : 0, ringc = lv == 2 ? C_RED : lv == 1 ? C_AMBER : C_GREEN;
            const int r = (tile_h - 20) / 2 > 27 ? 27 : (tile_h - 20) / 2;
            ring(x + 14 + r, y + tile_h / 2, r, r - 7, reg[1] ? (uint32_t)scale(reg[2], 1000) : 0, ringc);
            tx = x + 14 + 2 * r + 12;
            text(v, line[1].value);
            text(s, lv == 2 ? "HOT \267 the Pi slows down" : lv == 1 ? "warm \267 hot at 80 \260C" : "normal \267 warm at 65 \260C");
            sub_c = lv == 2 ? C_RED : lv == 1 ? C_AMBER_T : C_GREEN_T;
            put(tx, y + 10, "TEMPERATURE", f_small, C_MUTED, 1, 0);
        } else if (i == 1) {
            p = number(v, (reg[4] + 500000) / 1000000, 1); text(p, " MHz");
            p = text(s, "measured "); p = number(p, (reg[5] + 500000) / 1000000, 1); text(p, " MHz");
            put(tx, y + 10, "CPU CLOCK", f_small, C_MUTED, 1, 0);
        } else if (i == 2) {
            p = number(v, reg[6] / 1000000, 1); *p++ = '.'; p = number(p, reg[6] % 1000000 / 1000, 3); text(p, " V");
            p = number(s, (256u << ((reg[7] >> 20) & 7)) / 1024, 1); p = text(p, " GB RAM \267 rev 1."); number(p, reg[7] & 15, 1);
            put(tx, y + 10, "CORE VOLTAGE", f_small, C_MUTED, 1, 0);
        } else {
            const int bad = reg[3] & 15;
            put(tx, y + 10, "POWER", f_small, C_MUTED, 1, 0);
            box(tx, y + 14 + sh + (bh - 12) / 2, 12, 12, bad ? C_RED : C_GREEN);
            put(tx + 20, y + 14 + sh, bad ? (reg[3] & 1 ? "under-voltage" : "throttled") : "good", f_big, bad ? C_RED : C_TEXT, 1, tw - 40);
            text(s, reg[3] & 0xf0000 ? "throttled earlier since start" : "no throttling since start");
            put(tx, y + 18 + sh + bh, s, f_small, bad ? C_RED : C_MUTED, 0, tw - 28);
            continue;
        }
        put(tx, y + 14 + sh, v, f_mono_big, C_TEXT, 1, x + tw - tx - 8);
        put(tx, y + 18 + sh + bh, s, f_small, sub_c, 0, x + tw - tx - 8);
    }
    y += tile_h + gap;
    {
        /* the graph of the last five minutes */
        const int strip_h = sh + fh + 14, cores_h = fh + 2 * (sh + 3) + 30;
        const int gh_total = content_y + content_h - strip_h - cores_h - 2 * gap - y;
        const int gx = content_x + 14, gw = content_w - 28, gy = y + fh + 18, gh = gh_total - fh - 30;
        const int base = gy + gh - 1;
        card(content_x, y, content_w, gh_total);
        put(gx, y + 10, "Temperature - last 5 minutes", f_ui, C_TEXT, 1, 0);
        {
            int lx = content_x + content_w - 14 - text_w(f_small, "65 \260C warm") - text_w(f_small, "80 \260C hot") - 70;
            for (int k = 0; k < 2; k++) {
                for (int d = 0; d < 16; d += 6) box(lx + d, y + 10 + sh / 2, 4, 2, k ? C_RED : C_AMBER);
                lx = put(lx + 20, y + 10, k ? "80 \260C hot" : "65 \260C warm", f_small, C_MUTED, 0, 0) + 16;
            }
        }
        box(gx, gy, gw, gh, C_GRAPH_BG);
        for (int k = 1; k < 4; k++) box(gx, gy + gh * k / 4, gw, 1, C_TRACK);
        for (int k = 0; k < 2; k++) {
            const int ty = base - scale(k ? 80000 : 65000, gh - 1);
            for (int d = 0; d < gw; d += 11) box(gx + d, ty, 6, 2, k ? C_RED : C_AMBER);
            put(gx + 4, ty - sh - 1, k ? "80" : "65", f_small, C_MUTED, 0, 0);
        }
        put(gx + 4, base - sh - 2, "30 \260C", f_small, C_MUTED, 0, 0);
        if (history_n > 1) {
            int px = 0, py = 0;
            for (int i = 0; i < history_n; i++) {
                const int x = gx + gw - 1 - (history_n - 1 - i) * (gw - 1) / (HISTORY - 1);
                const int yy = base - scale(history[i], gh - 1);
                if (i) for (int c = px; c <= x; c++) {
                    const int cy = px == x ? yy : py + (yy - py) * (c - px) / (x - px);
                    box(c, cy + 2, 1, base - cy - 1, C_FILL);
                }
                px = x; py = yy;
            }
            pen(C_BLUE);
            for (int t = 0; t < 3; t++) {
                for (int i = 0; i < history_n; i++) {
                    const int x = gx + gw - 1 - (history_n - 1 - i) * (gw - 1) / (HISTORY - 1);
                    const int yy = base - scale(history[i], gh - 1) + t - 1;
                    if (!i) IG->Move(IG, &brp, x, yy); else IG->Draw(IG, &brp, x, yy);
                }
            }
            {
                const int yy = base - scale(history[history_n - 1], gh - 1);
                box(gx + gw - 5, yy - 3, 6, 6, C_BLUE);
            }
        } else put(gx + gw / 2 - text_w(f_small, "collecting...") / 2, gy + gh / 2, "collecting...", f_small, C_MUTED, 0, 0);
        y += gh_total + gap;
        {
            /* the cores of the Pi */
            static const char *const roles[4][2] = {
                { "68k emulation,", "the picture copy to HDMI" }, { "SD card, USB, network,", "remote console" },
                { "Housekeeper: watchdog,", "3D jobs, sound" }, { "All AmigaOS 4 tasks", "" } };
            for (int c = 0; c < 4; c++) {
                const int x = content_x + c * (tw + gap), stopped = reg[10] & (1u << c);
                char name[24];
                p = text(name, "Core "); p = number(p, c, 1); if (c == 3) text(p, " \267 PowerPC");
                if (c == 3) { box(x, y, tw, cores_h, C_SEL_BG); frame(x, y, tw, cores_h, C_BLUE, C_PANEL); frame(x + 1, y + 1, tw - 2, cores_h - 2, C_BLUE, C_SEL_BG); }
                else card(x, y, tw, cores_h);
                put(x + 12, y + 10, name, f_ui, C_TEXT, 1, 0);
                if (c == 3 && !stopped) {
                    char l[16];
                    p = number(l, load_pm / 10, 1); text(p, " %");
                    put_right(x + tw - 12, y + 10, l, f_mono, C_TEXT, 1);
                } else put_right(x + tw - 12, y + 12, stopped ? "stopped" : "running", f_small, stopped ? C_RED : C_GREEN_T, 1);
                put(x + 12, y + 14 + fh, roles[c][0], f_small, C_MUTED, 0, tw - 24);
                if (roles[c][1][0]) put(x + 12, y + 17 + fh + sh, roles[c][1], f_small, C_MUTED, 0, tw - 24);
                if (c == 3) bar(x + 12, y + cores_h - 14, tw - 24, 6, load_pm, C_BLUE, C_TRACK);
            }
            y += cores_h + gap;
        }
        {
            /* the strip at the bottom */
            const int cw = content_w / 5;
            const char *labels[5] = { "Board", "Running for", net_label, "Amiga bus", "Firmware" };
            char vals[5][WIDTH];
            text(vals[0], model(reg[7]));
            p = vals[1];
            if (reg[8] >= 86400) { p = number(p, reg[8] / 86400, 1); p = text(p, " d "); }
            p = number(p, reg[8] % 86400 / 3600, 1); p = text(p, " h "); p = number(p, reg[8] % 3600 / 60, 2); text(p, " min");
            { int n = 0; while (line[6].value[n] && line[6].value[n] != ',') n++;     /* the address; the link is in the label */
              text(vals[2], line[6].value); if (line[6].value[0] >= '0' && line[6].value[0] <= '9') vals[2][n] = 0; }
            p = number(vals[3], rate, 1); text(p, " /s");
            if (port[0x84 / 4]) { p = text(vals[4], "AmiPi603 "); text(p, si.rel); } else text(vals[4], line[9].value);
            box(content_x, y, content_w, 1, C_LINE);
            for (int k = 0; k < 5; k++) {
                put(content_x + k * cw, y + 8, labels[k], f_small, C_MUTED, 0, 0);
                put(content_x + k * cw, y + 10 + sh, vals[k], k == 1 || k == 3 ? f_mono : f_ui, C_TEXT, 1, cw - 10);
            }
        }
    }
}

static void draw_processes(void)
{
    static const char *const cols[6] = { "NAME", "KIND", "PRI", "STATE", "CPU", "STACK" };
    static const int frac[6] = { 26, 8, 6, 10, 20, 10 };   /* tenths of the table width, of 80 */
    static const char *const state_words[3] = { "running", "ready", "waiting" };
    const int sh = f_small->tf_YSize, fh = f_ui->tf_YSize, rh = fh + 8;
    int y = content_y, colx[7], x;
    char t[WIDTH], *p;
    /* the load and the search field */
    {
        const int sw = 220, lw = content_w - sw - 24;
        int top3[3] = { -1, -1, -1 }, bx = content_x;
        put(content_x, y, "PowerPC load", f_ui, C_TEXT, 1, 0);
        p = number(t, load_pm / 10, 1); *p++ = '.'; p = number(p, load_pm % 10, 1);
        p = text(p, " % \267 idle "); p = number(p, (1000 - load_pm) / 10, 1); *p++ = '.'; p = number(p, (1000 - load_pm) % 10, 1); text(p, " %");
        put_right(content_x + lw, y, t, f_mono, C_TEXT, 0);
        box(content_x, y + fh + 6, lw, 10, C_TRACK);
        for (int r = 0; r < row_n; r++) {
            if (is_idle(&rows[r]) || !rows[r].samples) continue;
            for (int k = 0; k < 3; k++)
                if (top3[k] < 0 || rows[r].samples > rows[top3[k]].samples) {
                    for (int m = 2; m > k; m--) top3[m] = top3[m - 1];
                    top3[k] = r; break;
                }
        }
        {
            uint32_t rest = load_pm;
            for (int k = 0; k < 3; k++) {
                uint32_t share;
                int w;
                if (top3[k] < 0 || !period_total) continue;
                share = (rows[top3[k]].samples * 1000 + period_total / 2) / period_total;
                if (share > rest) share = rest;
                rest -= share;
                w = (int)((uint64_t)lw * share / 1000);
                box(bx, y + fh + 6, w, 10, k == 0 ? C_BLUE : k == 1 ? C_BLUE2 : C_BLUE3);
                bx += w;
            }
            box(bx, y + fh + 6, (int)((uint64_t)lw * rest / 1000), 10, C_BLUE3);
        }
        put(content_x, y + fh + 22, "All AmigaOS tasks run on Raspberry Pi core 3 \267 sampled 50 times a second", f_small, C_MUTED, 0, lw);
        put(content_x + content_w - sw, y, "Search", f_small, C_MUTED, 1, 0);
        {
            const int fy = y + sh + 4, fhh = fh + 10;
            box(content_x + content_w - sw, fy, sw, fhh, C_PANEL);
            frame(content_x + content_w - sw, fy, sw, fhh, searching ? C_BLUE : C_OUTER, C_PANEL);
            if (search[0] || searching) {
                const int ex = put(content_x + content_w - sw + 9, fy + 5, search, f_ui, C_TEXT, 0, sw - 24);
                if (searching) box(ex + 1, fy + 4, 2, fh + 2, C_BLUE);
            } else put(content_x + content_w - sw + 9, fy + 5, "task name", f_ui, C_MUTED, 0, 0);
            hit(content_x + content_w - sw, fy, sw, fhh, H_SEARCH, 0);
        }
        y += fh + 22 + sh + 12;
    }
    /* the filters */
    {
        int n[4] = { 0, 0, 0, 0 };
        static const char *const names[4] = { "All ", "Active ", "Processes ", "Tasks " };
        for (int r = 0; r < row_n; r++) { n[0]++; n[1] += active(&rows[r]); n[2] += rows[r].process; n[3] += !rows[r].process; }
        x = content_x;
        for (int k = 0; k < 4; k++) { p = text(t, names[k]); number(p, n[k], 1); x = chip(x, y, t, filter == k, H_CHIP, k); }
        y += sh + 10 + 10;
    }
    /* the table */
    {
        const int bh = fh + 14, table_h = content_y + content_h - bh - 12 - y, tw = content_w - 14;
        const int head_h = sh + 12;
        card(content_x, y, content_w, table_h);
        box(content_x + 1, y + 1, content_w - 2, head_h, C_HEAD_BG);
        box(content_x + 1, y + head_h, content_w - 2, 1, C_BORDER);
        colx[0] = content_x + 12;
        for (int c = 0; c < 6; c++) colx[c + 1] = colx[c] + (tw - 24) * frac[c] / 80;
        for (int c = 0; c < 6; c++) {
            const int right = c == 2 || c == 5;
            p = text(t, cols[c]);
            if (c == sort_col) text(p, c == 0 || c == 3 ? " \253" : " \273");
            if (right) put_right(colx[c + 1] - 10, y + 6, t, f_small, c == sort_col ? C_BLUE : C_MUTED, 1);
            else put(colx[c], y + 6, t, f_small, c == sort_col ? C_BLUE : C_MUTED, 1, 0);
            hit(colx[c], y, colx[c + 1] - colx[c], head_h, H_SORT, c);
        }
        rows_visible = (table_h - head_h - 2) / rh;
        make_view();
        for (int v = 0; v < rows_visible && top_row + v < view_n; v++) {
            const int r = view[top_row + v], ry = y + head_h + 1 + v * rh, sel = r == selected_task_i;
            const struct TaskRow *row = &rows[r];
            const uint32_t pm = period_total ? (row->samples * 1000 + period_total / 2) / period_total : 0;
            const int fg = sel ? C_WHITE : C_TEXT;
            if (sel) box(content_x + 1, ry, content_w - 15, rh, C_BLUE);
            else box(content_x + 12, ry + rh - 1, content_w - 38, 1, C_LINE);
            put(colx[0], ry + 4, row->name, f_ui, fg, 1, colx[1] - colx[0] - 10);
            put(colx[1], ry + 4, kind_word(row), f_ui, fg, 0, 0);
            p = t; if (row->pri < 0) *p++ = '-'; number(p, row->pri < 0 ? -row->pri : row->pri, 1);
            put_right(colx[3] - 10, ry + 4, t, f_mono, fg, 0);
            put(colx[3], ry + 4, state_words[row->state], f_ui, fg, 0, 0);
            {
                const int bw = colx[5] - colx[4] - 70;
                const int c = sel ? C_WHITE : pm >= 100 ? C_AMBER : C_BLUE;
                bar(colx[4], ry + rh / 2 - 3, bw, 6, pm * 5 > 1000 ? 1000 : pm * 5, c, sel ? C_BLUE : C_TRACK);
                p = number(t, pm / 10, 1); *p++ = '.'; p = number(p, pm % 10, 1); text(p, " %");
                put_right(colx[5] - 10, ry + 4, t, f_mono, fg, 0);
            }
            p = number(t, (row->stack_size + 1023) / 1024, 1); text(p, " KB");
            put_right(colx[6] - 4, ry + 4, t, f_mono, fg, 0);
            hit(content_x, ry, content_w - 14, rh, H_ROW, r);
        }
        if (!view_n) put(content_x + 12, y + head_h + 10, "No task matches.", f_ui, C_MUTED, 0, 0);
        scroller(content_x + content_w - 12, y + head_h + 4, table_h - head_h - 8, top_row, rows_visible, view_n, H_TRACK);
        y += table_h + 12;
        /* the actions */
        {
            static const char *const labels[4] = { "Priority -1", "Priority +1", "Break (Ctrl-C)", "Kill..." };
            static const int style[4] = { 0, 0, 1, 2 };
            int bx = content_x + content_w;
            for (int k = 3; k >= 0; k--) {
                const int w = text_w(f_ui, labels[k]) + 30;
                bx -= w;
                button(bx, y, w, bh, labels[k], style[k], H_BTN, k);
                bx -= 8;
            }
            if (selected_task_i >= 0) {
                const struct TaskRow *row = &rows[selected_task_i];
                int ex = put(content_x, y + (bh - fh) / 2, "Selected: ", f_ui, C_MUTED, 0, 0);
                ex = put(ex, y + (bh - fh) / 2, row->name, f_ui, C_TEXT, 1, bx - ex - 190 > 60 ? bx - ex - 190 : 60);
                p = text(t, " \267 "); p = text(p, kind_word(row)); p = text(p, " \267 priority ");
                if (row->pri < 0) *p++ = '-';
                number(p, row->pri < 0 ? -row->pri : row->pri, 1);
                put(ex, y + (bh - fh) / 2, t, f_ui, C_MUTED, 0, bx - ex - 8);
            } else put(content_x, y + (bh - fh) / 2, "Select a task in the list.", f_ui, C_MUTED, 0, bx - content_x - 8);
        }
    }
}

static int kv(int x, int y, int label_w, int w, const char *label, const char *value, int bold)
{
    put(x, y, label, f_ui, C_MUTED, 0, label_w - 8);
    put(x + label_w, y, value, f_ui, C_TEXT, bold, w - label_w);
    return y + f_ui->tf_YSize + 7;
}

static void draw_system(void)
{
    const int gap = 14, cw = (content_w - gap) / 2, fh = f_ui->tf_YSize, sh = f_small->tf_YSize, line_h = fh + 7;
    const int lx = content_x, rx = content_x + cw + gap, lab = 150;
    int y = content_y, h;
    char a[WIDTH], b[WIDTH], *p;
    /* AmigaOS */
    h = 12 + fh + 10 + 4 * line_h + 6;
    card(lx, y, cw, h);
    put(lx + 14, y + 12, "AmigaOS", f_ui, C_TEXT, 1, 0);
    {
        int ky = y + 12 + fh + 10;
        ky = kv(lx + 14, ky, lab, cw - 28, "Kernel (exec)", si.exec_v, 0);
        ky = kv(lx + 14, ky, lab, cw - 28, "Workbench", si.wb_v, 0);
        ky = kv(lx + 14, ky, lab, cw - 28, "Processor", si.cpu, 0);
        kv(lx + 14, ky, lab, cw - 28, "Clock as counted", si.cpu_mhz, 0);
    }
    y += h + gap;
    /* memory */
    h = 12 + fh + 12 + 2 * (fh + 6 + 10 + 10);
    card(lx, y, cw, h);
    put(lx + 14, y + 12, "Memory", f_ui, C_TEXT, 1, 0);
    {
        int ky = y + 12 + fh + 12;
        for (int k = 0; k < 2; k++) {
            const uint32_t total = k ? si.chip_total : si.fast_total, used = total - (k ? si.chip_free : si.fast_free);
            const uint32_t shift = k ? 10 : 20;
            put(lx + 14, ky, k ? "Chip memory (A1200)" : "Fast memory", f_ui, C_TEXT, 0, 0);
            p = number(a, used >> shift, 1); p = text(p, k ? " KB used of " : " MB used of "); p = number(p, total >> shift, 1); text(p, k ? " KB" : " MB");
            put_right(lx + cw - 14, ky, a, f_mono, C_TEXT, 0);
            bar(lx + 14, ky + fh + 6, cw - 28, 10, total ? (uint32_t)((uint64_t)used * 1000 / total) : 0, k ? C_BLUE2 : C_BLUE, C_TRACK);
            ky += fh + 6 + 10 + 10;
        }
    }
    y += h + gap;
    /* AmiPi603 */
    h = content_y + content_h - y;
    card(lx, y, cw, h);
    put(lx + 14, y + 12, "AmiPi603 and the Raspberry Pi", f_ui, C_TEXT, 1, 0);
    {
        int ky = y + 12 + fh + 10;
        ky = kv(lx + 14, ky, lab, cw - 28, "Release", si.rel, 1);
        ky = kv(lx + 14, ky, lab, cw - 28, "Firmware", si.fw, 0);
        ky = kv(lx + 14, ky, lab, cw - 28, "Board", si.board, 0);
        ky = kv(lx + 14, ky, lab, cw - 28, "Paula clock", si.paula, 0);
        {
            const int bh = fh + 14, w1 = text_w(f_ui, "Check for updates") + 30, w2 = text_w(f_ui, "Save report") + 30;
            const int by = y + h - bh - 14 > ky + 4 ? y + h - bh - 14 : ky + 4;
            button(lx + 14, by, w1, bh, "Check for updates", 1, H_UPDATE, 0);
            button(lx + 14 + w1 + 8, by, w2, bh, "Save report", 0, H_REPORT, 0);
        }
    }
    /* drivers */
    y = content_y;
    h = 12 + fh + 10 + 5 * (fh + 13) + 4;
    card(rx, y, cw, h);
    put(rx + 14, y + 12, "AmiPi603 drivers", f_ui, C_TEXT, 1, 0);
    {
        int ky = y + 12 + fh + 10;
        for (int i = 0; i < 5; i++) {
            const int loaded = driver_ver[i][0] != 0, cwid = text_w(f_small, loaded ? "loaded" : "not loaded") + 18;
            box(rx + 14, ky, cw - 28, 1, C_LINE);
            put(rx + 14, ky + 7, driver_names[i], f_ui, C_TEXT, 0, cw - 160);
            put_right(rx + cw - 14 - cwid - 12, ky + 7, loaded ? driver_ver[i] : "-", f_mono, C_TEXT, 0);
            box(rx + cw - 14 - cwid, ky + 5, cwid, sh + 6, loaded ? C_GREEN_BG : C_LINE);
            put(rx + cw - 14 - cwid + 9, ky + 8, loaded ? "loaded" : "not loaded", f_small, loaded ? C_GREEN_T : C_MUTED, 1, 0);
            ky += fh + 13;
        }
    }
    y += h + gap;
    /* libraries and devices */
    h = content_y + content_h - y;
    card(rx, y, cw, h);
    put(rx + 14, y + 12, "Loaded", f_ui, C_TEXT, 1, 0);
    {
        int cx = rx + cw - 14;
        p = text(a, "Devices "); number(p, lib_n[1], 1);
        p = text(b, "Libraries "); number(p, lib_n[0], 1);
        cx -= text_w(f_small, a) + 22;
        chip(cx, y + 9, a, lib_page == 1, H_LIBCHIP, 1);
        cx -= text_w(f_small, b) + 22 + 6;
        chip(cx, y + 9, b, lib_page == 0, H_LIBCHIP, 0);
    }
    {
        const int ly = y + 12 + fh + 14, lh = h - (ly - y) - 10, rh = fh + 5;
        libs_visible = lh / rh;
        if (lib_top > lib_n[lib_page] - libs_visible) lib_top = lib_n[lib_page] - libs_visible;
        if (lib_top < 0) lib_top = 0;
        box(rx + 14, ly - 4, cw - 28, 1, C_LINE);
        for (int i = 0; i < libs_visible && lib_top + i < lib_n[lib_page]; i++) {
            const int iy = ly + i * rh;
            put(rx + 14, iy, lib_name[lib_page][lib_top + i], f_ui, C_TEXT, 0, cw - 120);
            put_right(rx + cw - 28, iy, lib_ver[lib_page][lib_top + i], f_mono, C_MUTED, 0);
        }
        scroller(rx + cw - 18, ly - 2, lh - 2, lib_top, libs_visible, lib_n[lib_page], H_LIBTRACK);
    }
}

static int confirm(struct Window *w, const char *msg, const char *buttons)
{
    struct EasyStruct es = { sizeof(struct EasyStruct), 0, (STRPTR)"PiMon", (STRPTR)msg, (STRPTR)buttons, 0, 0 };
    return II->EasyRequestArgs(II, w, &es, 0, 0);
}

/* The task chosen in the list, if it still exists */
static struct Task *chosen(void)
{
    int valid = 0;
    if (selected_task_i < 0) return 0;
    {
        struct TagItem tags[] = { { GTATAG_IsValidTask, (uint32_t)&valid }, { TAG_DONE, 0 } };
        if (IE->GetTaskAttrs(IE, rows[selected_task_i].task, tags) <= 0 || !valid) return 0;
    }
    return rows[selected_task_i].task;
}

static struct TextFont *open_font(struct Library *diskfont, struct DiskfontIFace *df, const char *name, int size, struct TextFont *fallback)
{
    struct TextAttr ta = { (STRPTR)name, (uint16_t)size, 0, 0 };
    struct TextFont *f = df ? df->OpenDiskFont(df, &ta) : 0;
    (void)diskfont;
    return f ? f : fallback;
}

static void close_font(struct TextFont *f, struct TextFont *keep1, struct TextFont *keep2)
{
    if (f && f != keep1 && f != keep2) IG->CloseFont(IG, f);
}

static int monitor(struct ExecIFace *e, struct DOSIFace *d, struct IntuitionIFace *in, struct GraphicsIFace *g)
{
    struct Screen *scr;
    struct Window *win = 0;
    struct Library *dfl;
    struct DiskfontIFace *df;
    struct Line line[LINES];
    uint32_t reg[32], rate = 0;
    int quit = 0, tick = 0, dirty = 1;
    char title[WIDTH];
    IE = e; ID = d; IG = g; II = in;
    scr = in->LockPubScreen(in, 0);
    if (!scr) return 20;
    dfl = e->OpenLibrary(e, "diskfont.library", 50);
    df = dfl ? (struct DiskfontIFace *)e->GetInterface(e, dfl, "main", 1, 0) : 0;
    {
        struct GfxBase *gb = (struct GfxBase *)g->Data.LibBase;
        struct TextFont *def = gb->DefaultFont;
        const char *ui = (const char *)scr->Font->ta_Name, *mono = def->tf_Message.mn_Node.ln_Name;
        const int size = scr->Font->ta_YSize;
        f_ui = g->OpenFont(g, scr->Font);
        f_small = open_font(dfl, df, ui, size * 85 / 100, f_ui);
        f_big = open_font(dfl, df, ui, size * 17 / 10, f_ui);
        f_mono = 0;                                  /* small numbers: the UI font reads better */
        f_mono_big = open_font(dfl, df, mono, size * 17 / 10, f_big);
    }
    if (!f_ui) goto out;
    f_mono = f_ui;
    W = 64 * f_ui->tf_YSize; if (W < 880) W = 880; if (W > scr->Width - 40) W = scr->Width - 40;
    H = 46 * f_ui->tf_YSize; if (H < 640) H = 640; if (H > scr->Height - scr->BarHeight - 60) H = scr->Height - scr->BarHeight - 60;
    {
        struct TagItem tags[] = {
            { WA_PubScreen, (uint32_t)scr }, { WA_Title, (uint32_t)"PiMon" },
            { WA_InnerWidth, W }, { WA_InnerHeight, H },
            { WA_Left, 40 }, { WA_Top, scr->BarHeight + 16 }, { WA_Activate, 1 }, { WA_ReportMouse, 1 },
            { WA_DragBar, 1 }, { WA_CloseGadget, 1 }, { WA_DepthGadget, 1 }, { WA_SmartRefresh, 1 }, { WA_RMBTrap, 1 },
            { WA_IDCMP, IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW | IDCMP_MOUSEBUTTONS | IDCMP_MOUSEMOVE | IDCMP_INTUITICKS |
                        IDCMP_VANILLAKEY | IDCMP_EXTENDEDMOUSE },
            { TAG_DONE, 0 }
        };
        win = in->OpenWindowTagList(in, 0, tags);
    }
    if (!win) goto out;
    bm = g->AllocBitMap(g, W, H, g->GetBitMapAttr(g, win->RPort->BitMap, BMA_DEPTH), BMF_DISPLAYABLE | BMF_MINPLANES, win->RPort->BitMap);
    if (!bm) goto out;
    g->InitRastPort(g, &brp);
    brp.BitMap = bm;
    truecolor = g->GetBitMapAttr(g, bm, BMA_DEPTH) > 8;
    {
        /* exact colours: the default precision maps the light greys of the design onto white */
        struct TagItem exact[] = { { OBP_Precision, PRECISION_EXACT }, { TAG_DONE, 0 } };
        for (int i = 0; i < COLORS; i++)
            pens[i] = truecolor ? -1 : g->ObtainBestPenA(g, scr->ViewPort.ColorMap, (palette[i] >> 16 & 255) * 0x01010101u,
                                        (palette[i] >> 8 & 255) * 0x01010101u, (palette[i] & 255) * 0x01010101u, exact);
    }
    sampler_start();
    port[1] = 1;
    d->Delay(d, 35);
    sample(reg, &rate);
    format(line, reg, rate, 1);
    take_network(e, line, reg);
    if (reg[1]) remember(reg[2]);
    take_tasks();
    take_system(reg, line);

    while (!quit) {
        struct IntuiMessage *m;
        if (dirty) {
            hit_n = 0;
            draw_frame();
            if (page == 0) draw_pi(reg, line, rate);
            else if (page == 1) draw_processes();
            else draw_system();
            g->BltBitMapRastPort(g, bm, 0, 0, win->RPort, win->BorderLeft, win->BorderTop, W, H, 0xc0);
            dirty = 0;
        }
        e->WaitPort(e, win->UserPort);
        while ((m = (struct IntuiMessage *)e->GetMsg(e, win->UserPort))) {
            const uint32_t cls = m->Class;
            const uint16_t code = m->Code;
            const int mx = m->MouseX - win->BorderLeft, my = m->MouseY - win->BorderTop;
            int wheel = 0;
            if (cls == IDCMP_EXTENDEDMOUSE && code == IMSGCODE_INTUIWHEELDATA) wheel = ((struct IntuiWheelData *)m->IAddress)->WheelY;
            e->ReplyMsg(e, (struct Message *)m);
            if (cls == IDCMP_CLOSEWINDOW) quit = 1;
            else if (cls == IDCMP_REFRESHWINDOW) {
                in->BeginRefresh(in, win);
                g->BltBitMapRastPort(g, bm, 0, 0, win->RPort, win->BorderLeft, win->BorderTop, W, H, 0xc0);
                in->EndRefresh(in, win, 1);
            } else if (cls == IDCMP_INTUITICKS) {
                if (++tick >= 20) {                   /* every two seconds */
                    tick = 0;
                    sample(reg, &rate);
                    format(line, reg, rate, 1);
                    take_network(e, line, reg);
                    if (reg[1]) remember(reg[2]);
                    take_tasks();
                    if (page == 2) take_system(reg, line);
                    {
                        char *p = text(title, "PiMon - ");
                        p = text(p, model(reg[7]));
                        p = text(p, "   ");
                        p = text(p, line[1].value);
                        p = text(p, " \267 ");
                        p = number(p, (reg[4] + 500000) / 1000000, 1);
                        text(p, " MHz");
                        in->SetWindowTitles(in, win, title, (const char *)-1);
                    }
                    dirty = 1;
                }
            } else if (wheel) {
                if (page == 1) top_row += wheel * 3; else if (page == 2) lib_top += wheel * 3;
                dirty = 1;
            } else if (cls == IDCMP_MOUSEBUTTONS && code == SELECTUP) drag = 0;
            else if (cls == IDCMP_MOUSEMOVE && drag) {
                const int total = drag == 1 ? view_n : lib_n[lib_page], shown = drag == 1 ? rows_visible : libs_visible;
                const int first = track_h > 0 ? (my - track_y) * total / track_h - shown / 2 : 0;
                if (drag == 1) top_row = first; else lib_top = first;
                dirty = 1;
            } else if (cls == IDCMP_VANILLAKEY && searching) {
                int n = length(search);
                if (code == 8 && n) search[n - 1] = 0;
                else if (code == 13 || code == 27) searching = 0;
                else if (code >= 32 && code != 127 && n < 30) { search[n] = (char)code; search[n + 1] = 0; }
                top_row = 0;
                dirty = 1;
            } else if (cls == IDCMP_MOUSEBUTTONS && code == SELECTDOWN) {
                int h = -1;
                for (int i = 0; i < hit_n; i++)
                    if (mx >= hits[i].x && mx < hits[i].x + hits[i].w && my >= hits[i].y && my < hits[i].y + hits[i].h) h = i;
                if (searching && (h < 0 || hits[h].id != H_SEARCH)) { searching = 0; dirty = 1; }
                if (h < 0) continue;
                dirty = 1;
                switch (hits[h].id) {
                case H_TAB: page = hits[h].arg; if (page == 2) take_system(reg, line); break;
                case H_CHIP: filter = hits[h].arg; top_row = 0; break;
                case H_SORT: sort_col = hits[h].arg; break;
                case H_ROW: selected_task = rows[hits[h].arg].task; selected_task_i = hits[h].arg; break;
                case H_SEARCH: searching = 1; break;
                case H_TRACK: drag = 1; top_row = (my - track_y) * view_n / (track_h ? track_h : 1) - rows_visible / 2; break;
                case H_LIBTRACK: drag = 2; lib_top = (my - track_y) * lib_n[lib_page] / (track_h ? track_h : 1) - libs_visible / 2; break;
                case H_LIBCHIP: lib_page = hits[h].arg; lib_top = 0; break;
                case H_UPDATE: {
                    /* Run reports a missing program only in its own output, so look for it first */
                    BPTR lock = d->Lock(d, "SYS:Utilities/AmiPi603Update", SHARED_LOCK);
                    if (lock) d->UnLock(d, lock);
                    if (!lock || d->SystemTagList(d, "Run >NIL: <NIL: SYS:Utilities/AmiPi603Update", 0) != 0)
                        confirm(win, "AmiPi603Update is not in SYS:Utilities.\nIt comes with AmiPi603 0.2.6 and newer: run Update-AmiPi603\nfrom the 0.2.6 release folder to install it.", "OK");
                    break;
                }
                case H_REPORT:
                    confirm(win, write_report(d, "RAM:AmiPi603-report.txt") ? "The report could not be written." :
                            "The report is in RAM:AmiPi603-report.txt.\nIt holds the firmware log: read it before you post it.", "OK");
                    break;
                case H_BTN: {
                    struct Task *t = chosen();
                    const int a = hits[h].arg;
                    if (!t) { confirm(win, "Select a task in the list first\n(or it has ended meanwhile).", "OK"); break; }
                    if (a == 2) e->Signal(e, t, SIGBREAKF_CTRL_C);
                    else if (a == 3) {
                        char q[200], *p = q;
                        p = text(p, "Remove the task \""); p = text(p, rows[selected_task_i].name);
                        text(p, "\"?\n\nAmigaOS cannot clean up after it: its memory, windows,\nfiles and locks stay. A system task can take the machine down.\nTry Break first.");
                        if (t == sampler_parent || (sampler_proc && t == &sampler_proc->pr_Task)) confirm(win, "PiMon does not remove itself.", "OK");
                        else if (confirm(win, q, "Remove|Cancel") == 1) { e->RemTask(e, t); selected_task = 0; }
                    } else {
                        const int pri = rows[selected_task_i].pri + (a == 1 ? 1 : -1);
                        if (pri >= -128 && pri <= 127) e->SetTaskPri(e, t, pri);
                    }
                    take_tasks();
                    break;
                }
                }
            }
        }
    }
out:
    sampler_stop();
    if (win) {
        for (int i = 0; i < COLORS; i++) if (pens[i] >= 0) g->ReleasePen(g, scr->ViewPort.ColorMap, pens[i]);
        in->CloseWindow(in, win);
    }
    if (bm) { g->WaitBlit(g); g->FreeBitMap(g, bm); bm = 0; }
    close_font(f_small, f_ui, 0);
    close_font(f_big, f_ui, 0);
    close_font(f_mono_big, f_big, f_ui);
    if (f_ui) g->CloseFont(g, f_ui);
    if (df) e->DropInterface(e, (struct Interface *)df);
    if (dfl) e->CloseLibrary(e, dfl);
    in->UnlockPubScreen(in, 0, scr);
    return 0;
}

/* TASKS: one second of samples, the tasks printed busiest first */
static int print_tasks(struct ExecIFace *e, struct DOSIFace *d)
{
    char out[96];
    IE = e; ID = d;
    sampler_start();
    if (!sampler_proc) return 20;
    take_tasks();
    d->Delay(d, 50);
    take_tasks();
    sampler_stop();
    for (int a = 1; a < row_n; a++)
        for (int b = a; b > 0 && rows[b].samples > rows[b - 1].samples; b--) { struct TaskRow x = rows[b]; rows[b] = rows[b - 1]; rows[b - 1] = x; }
    d->PutStr(d, "Name                           kind   pri  state       CPU   stack\n");
    for (int r = 0; r < row_n; r++) { task_line(out, &rows[r], period_total); d->PutStr(d, out); d->PutStr(d, "\n"); }
    {
        char *p = text(out, "PowerPC load ");
        p = number(p, load_pm / 10, 1); *p++ = '.'; p = number(p, load_pm % 10, 1); text(p, " % (idle.task counts as idle)\n");
        d->PutStr(d, out);
    }
    return 0;
}

/* The lines, the log of the run before and the log of this run, into a file to attach to a problem report */
static int write_report(struct DOSIFace *d, const char *name)
{
    static const char *const versions[] = {
        "Version >>\"%s\" FULL", "Version >>\"%s\" amigappc-sd.device FULL", "Version >>\"%s\" amigappc-net.device FULL", 0
    };
    struct Line line[LINES];
    uint32_t reg[32], rate;
    char chunk[1024];
    BPTR file = d->Open(d, name, MODE_NEWFILE);

    if (!file) return 20;
    sample(reg, &rate);
    d->Delay(d, 60);
    sample(reg, &rate);
    format(line, reg, rate, 0);
    take_network(IE, line, reg);
    d->FPuts(d, file, "AmiPi603 report. It holds the firmware log; read it before you post it.\n\n");
    for (int i = 0; i < LINES; i++) {
        char pad[16] = "               ";
        pad[15 - length(line[i].label)] = 0;
        d->FPuts(d, file, line[i].label); d->FPuts(d, file, pad); d->FPuts(d, file, line[i].value); d->FPuts(d, file, "\n");
    }
    for (int which = 1; which >= 0; which--) {
        /* registers 0x30/0x34 this run, 0x38/0x3c the run before */
        const uint32_t total = port[which ? 14 : 12];
        uint32_t from = !which && total > 65536 ? total - 65536 : 0;
        d->FPuts(d, file, which ? "\n--- Firmware log, end of the run before ---\n" : "\n--- Firmware log, this run ---\n");
        if (which && !total) d->FPuts(d, file, "(none: the Pi was not restarted by its watchdog)\n");
        port[which ? 15 : 13] = from;
        while (from < total) {
            int n = 0;
            while (n < (int)sizeof chunk && from < total) {
                const uint32_t word = port[which ? 15 : 13];
                for (int k = 24; k >= 0 && from < total; k -= 8, from++) chunk[n++] = (char)(word >> k);
            }
            d->FWrite(d, file, chunk, 1, n);        /* buffered, as FPuts above: the order in the file holds */
        }
    }
    d->FPuts(d, file, "\n--- Versions ---\n");
    d->Close(d, file);
    for (int i = 0; versions[i]; i++) {
        char *p = chunk;
        for (const char *f = versions[i]; *f; f++) {
            if (f[0] == '%' && f[1] == 's') { p = text(p, name); f++; }
            else *p++ = *f;
        }
        *p = 0;
        d->SystemTagList(d, chunk, 0);
    }
    return 0;
}

static const char version[] __attribute__((used)) = "$VER: PiMon 1.1 (24.12.2026)";

int _start(char *args, int arg_length, struct ExecBase *sys)
{
    struct ExecIFace *e = (struct ExecIFace *)sys->MainInterface;
    struct Process *me = (struct Process *)e->FindTask(e, 0);
    struct Message *wb = 0;
    if (!me->pr_CLI) {
        e->WaitPort(e, &me->pr_MsgPort);
        wb = e->GetMsg(e, &me->pr_MsgPort);
    }
    IE = e;
    struct Library *dos = e->OpenLibrary(e, "dos.library", 50);
    struct DOSIFace *d = dos ? (struct DOSIFace *)e->GetInterface(e, dos, "main", 1, 0) : 0;
    int rc = 20;
    if (d) {
        int name_length = 0;
        const char *name = wb || !args || arg_length <= 0 ? 0 : report(args, arg_length, &name_length);
        const int mode = name ? 3 : wb || !args || arg_length <= 0 ? 0 : arguments(args, arg_length);
        if (mode < 0 || name_length > 200) {
            d->PutStr(d, "Usage: PiMon [ONCE|COMPACT|TASKS|REPORT [file]]\n");
            rc = 10;
        } else if (port[0] != 0x41504d4e) {
            if (!wb) d->PutStr(d, "PiMon needs AmiPi603 firmware with the monitor port.\n");
            rc = 10;
        } else if (mode == 3) {
            char path[204];
            for (int i = 0; i < name_length; i++) path[i] = name[i];
            path[name_length] = 0;
            if (!name_length) text(path, "RAM:AmiPi603-report.txt");
            rc = write_report(d, path);
            d->PutStr(d, rc ? "PiMon: cannot write " : "Report written to "); d->PutStr(d, path); d->PutStr(d, "\n");
        } else if (mode == 4) {
            rc = print_tasks(e, d);
        } else if (mode == 1) {
            struct Line line[LINES];
            uint32_t reg[32], rate;
            sample(reg, &rate);                     /* asks for a sample and notes the bus count */
            d->Delay(d, 60);                        /* the firmware samples at most twice a second */
            sample(reg, &rate);
            format(line, reg, rate, 0);
            take_network(e, line, reg);
            for (int i = 0; i < LINES; i++) {
                char pad[16] = "               ";
                pad[15 - length(line[i].label)] = 0;
                d->PutStr(d, line[i].label); d->PutStr(d, pad); d->PutStr(d, line[i].value); d->PutStr(d, "\n");
            }
            rc = trouble(reg) == 2 ? 5 : 0;
        } else {
            struct Library *il = e->OpenLibrary(e, "intuition.library", 50);
            struct Library *gl = e->OpenLibrary(e, "graphics.library", 50);

            struct IntuitionIFace *in = il ? (struct IntuitionIFace *)e->GetInterface(e, il, "main", 1, 0) : 0;
            struct GraphicsIFace *g = gl ? (struct GraphicsIFace *)e->GetInterface(e, gl, "main", 1, 0) : 0;
            if (in && g) rc = mode == 2 ? small(e, d, in) : monitor(e, d, in, g);
            if (g) e->DropInterface(e, (struct Interface *)g);
            if (in) e->DropInterface(e, (struct Interface *)in);
            if (gl) e->CloseLibrary(e, gl);
            if (il) e->CloseLibrary(e, il);
        }
        e->DropInterface(e, (struct Interface *)d);
    }
    if (dos) e->CloseLibrary(e, dos);
    if (wb) e->ReplyMsg(e, wb);
    return rc;
}
#endif
