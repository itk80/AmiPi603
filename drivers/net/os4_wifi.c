/* SPDX-License-Identifier: MPL-2.0 */
/*
 * amigappc-net.device - SANA-II device of AmigaOS 4 for the network port of
 * the Blizzard PPC model of the AmigaPPC fork of Emu68 (src/boards/wifi_port.c).
 * The radio of the Raspberry Pi is on the ARM side; this device moves Ethernet
 * frames and hands over the network to join: the one saved by PiWiFi in
 * ENVARC:AmiPi603/WiFi when the unit is opened, or one sent with WIFI_JOIN.
 *
 * One unit. Clients have to bring a native copy hook (S2_SANA2HOOK), as
 * Roadshow does. VBlank signals the sleeping receiver only for RX or a link change.
 */
#include <dos/dos.h>
#include <exec/devices.h>
#include <exec/errors.h>
#include <exec/exectags.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <exec/semaphores.h>
#include <devices/sana2.h>
#include <exec/interrupts.h>
#include <hardware/intbits.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/utility.h>
#include <utility/hooks.h>
#include <stdint.h>
#include <stddef.h>
#include "copy_msg.h"
#include "status.h"

/* adtools gcc passes the interface pointer by itself (libcall); a stock PowerPC gcc needs it spelled out */
#if defined(__amigaos4__) && !defined(WIFI_EXPLICIT_SELF)
#define SELF(i)
#else
#define SELF(i) (i),
#endif

/* The device links without a C library; the compiler asks for this one for structure initialisers */
void *memset(void *p, int c, size_t n)
{
    for (volatile uint8_t *d = p; n--; ) *d++ = c;
    return p;
}

#define DEVICE_NAME "amigappc-net.device"
#define PORT ((volatile uint32_t *)0x00f70200)
enum { PORT_ID, PORT_STATE, PORT_MAC_HIGH, PORT_MAC_LOW, PORT_BUFFER, PORT_LENGTH, PORT_COMMAND, PORT_CAPS, PORT_IRQ };
enum { PORT_MAGIC = 0x41505746, STATE_THERE = 1, STATE_LINK = 2, STATE_FAILED = 4, STATE_RX = 16 };
enum { DO_START = 1, DO_SEND, DO_RECEIVE, DO_STATUS, DO_SCAN, DO_REFRESH, DO_JOIN, DO_LEAVE, DO_REMEMBER, MTU = 1500, HEADER = 14, FRAME = MTU + HEADER };

struct net_base {
    struct Device device;
    struct Unit unit;
    BPTR segment;
    struct ExecIFace *exec;
    struct Library *utility;
    struct UtilityIFace *util;
    struct SignalSemaphore lock;
    struct List readers, events;
    struct Sana2Hook *hook;
    struct Task *task, *rx_task, *opener;
    struct Interrupt interrupt, ports;
    ULONG wake_mask, startup_signal;
    int worker_ready;
    struct Sana2DeviceStats stats;
    uint8_t mac[6], configured, saved;
    volatile uint8_t online, link;
    uint8_t rx[FRAME + 2], tx[FRAME + 2];
};

/* One command of the port with the frame buffer; the ARM side wants the buffer present in the MMU right now */
static uint32_t port(uint8_t *buffer, uint32_t length, uint32_t command)
{
    volatile uint8_t *v = buffer;
    uint32_t result = 1;
    for (int tries = 0; tries < 4 && result == 1; ++tries) {
        v[0] = v[0];
        v[FRAME - 1] = v[FRAME - 1];
        PORT[PORT_BUFFER] = (uint32_t)buffer;
        PORT[PORT_LENGTH] = length;
        PORT[PORT_COMMAND] = command;
        result = PORT[PORT_COMMAND];
    }
    return result;
}

static struct net_base *init(struct net_base *b, BPTR seg, struct ExecIFace *exec)
{
    struct Library *lib = &b->device.dd_Library;
    if (PORT[PORT_ID] != PORT_MAGIC || !(PORT[PORT_CAPS] & 1))
        return 0;
    lib->lib_Node.ln_Name = (STRPTR)DEVICE_NAME;
    lib->lib_Node.ln_Type = NT_DEVICE;
    lib->lib_Version = 1;
    lib->lib_Revision = 5;
    lib->lib_Flags = LIBF_CHANGED | LIBF_SUMUSED;
    lib->lib_IdString = (STRPTR)DEVICE_NAME " 1.5";
    b->exec = exec;
    b->segment = seg;
    exec->InitSemaphore(SELF(exec) &b->lock);
    exec->NewList(SELF(exec) &b->readers);
    exec->NewList(SELF(exec) &b->events);
    b->utility = exec->OpenLibrary(SELF(exec) "utility.library", 50);
    if (!b->utility)
        return 0;
    b->util = (struct UtilityIFace *)exec->GetInterface(SELF(exec) b->utility, "main", 1, 0);
    if (!b->util) {
        exec->CloseLibrary(SELF(exec) b->utility);
        return 0;
    }
    return b;
}

static int copy_packet(struct net_base *b, struct IOSana2Req *r, ULONG method, void *dst, void *src, unsigned n)
{
    struct wifi_copy_msg msg = {method, sizeof(msg), dst, src, n};
    if (!b->hook || (n && (!dst || !src)) ||
        !b->util->CallHookPkt(SELF(b->util) &b->hook->s2h_Hook, r, &msg)) {
        r->ios2_WireError = S2WERR_BUFF_ERROR;
        return S2ERR_NO_RESOURCES;
    }
    return 0;
}

/* A received frame to the first waiting reader of its type; frames nobody waits for are dropped */
static void deliver(struct net_base *b, uint8_t *frame, unsigned n)
{
    unsigned type = (unsigned)frame[12] * 256 + frame[13];
    for (struct Node *node = b->readers.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct IOSana2Req *r = (struct IOSana2Req *)node;
        if (r->ios2_PacketType != type)
            continue;
        b->exec->Remove(SELF(b->exec) node);
        int broadcast = 1;
        for (unsigned i = 0; i < 6; ++i) {
            r->ios2_DstAddr[i] = frame[i];
            r->ios2_SrcAddr[i] = frame[i + 6];
            broadcast &= frame[i] == 255;
        }
        unsigned skip = r->ios2_Req.io_Flags & SANA2IOF_RAW ? 0 : HEADER;
        r->ios2_Req.io_Flags &= ~(SANA2IOF_BCAST | SANA2IOF_MCAST);
        if (broadcast)
            r->ios2_Req.io_Flags |= SANA2IOF_BCAST;
        else if (frame[0] & 1)
            r->ios2_Req.io_Flags |= SANA2IOF_MCAST;
        r->ios2_DataLength = n - skip;
        r->ios2_Req.io_Error = copy_packet(b, r, S2_CopyToBuff, r->ios2_Data, frame + skip, n - skip);
        b->stats.PacketsReceived++;
        b->exec->ReplyMsg(SELF(b->exec) &r->ios2_Req.io_Message);
        return;
    }
    b->stats.UnknownTypesReceived++;
}

/* Complete only subscriptions interested in this transition. */
static void report_events(struct net_base *b, ULONG events)
{
    struct Node *node = b->events.lh_Head;
    while (node->ln_Succ) {
        struct IOSana2Req *r = (struct IOSana2Req *)node;
        node = node->ln_Succ;
        ULONG matched = r->ios2_WireError & events;
        if (matched) {
            b->exec->Remove(SELF(b->exec) &r->ios2_Req.io_Message.mn_Node);
            r->ios2_WireError = matched;
            r->ios2_Req.io_Error = 0;
            b->exec->ReplyMsg(SELF(b->exec) &r->ios2_Req.io_Message);
        }
    }
}

struct ExceptionContext;
struct ExecBase;

/* OS4 native interrupt server ABI. The shared VBlank chain must always continue. */
static uint32 rx_interrupt(struct ExceptionContext *context, struct ExecBase *sysbase, APTR data)
{
    struct net_base *b = data;
    (void)context; (void)sysbase;
    uint32_t state = PORT[PORT_STATE];
    if ((b->online && (state & STATE_RX)) || !!(state & STATE_LINK) != b->link)
        b->exec->Signal(SELF(b->exec) b->rx_task, b->wake_mask);
    return 0;
}

/*
 * The interrupt of the port (PORTS chain, level 2): requested while a frame
 * waits and the task asked for it. Taken back here, asked for again by the
 * task when it has all frames. VBlank stays as the wake-up of last resort.
 */
static uint32 ports_interrupt(struct ExceptionContext *context, struct ExecBase *sysbase, APTR data)
{
    struct net_base *b = data;
    (void)context; (void)sysbase;
    if (!(PORT[PORT_IRQ] & 2))
        return 0;
    PORT[PORT_IRQ] = 0;
    b->exec->Signal(SELF(b->exec) b->rx_task, b->wake_mask);
    return 1;
}

/* No periodic timer requests: VBlank samples a non-destructive RX/link level. */
static void receiver(struct net_base *b)
{
    struct ExecIFace *exec = b->exec;
    int bit = exec->AllocSignal(SELF(exec) -1);
    b->worker_ready = bit >= 0;
    if (b->worker_ready) {
        b->rx_task = exec->FindTask(SELF(exec) 0);
        b->wake_mask = 1u << bit;
        b->interrupt.is_Node.ln_Type = NT_INTERRUPT;
        b->interrupt.is_Node.ln_Name = (STRPTR)DEVICE_NAME;
        b->interrupt.is_Data = b;
        b->interrupt.is_Code = (VOID (*)())rx_interrupt;
        exec->AddIntServer(SELF(exec) INTB_VERTB, &b->interrupt);
        if (PORT[PORT_CAPS] & 4) {
            b->ports.is_Node.ln_Type = NT_INTERRUPT;
            b->ports.is_Node.ln_Name = (STRPTR)DEVICE_NAME;
            b->ports.is_Data = b;
            b->ports.is_Code = (VOID (*)())ports_interrupt;
            exec->AddIntServer(SELF(exec) INTB_PORTS, &b->ports);
        }
    }
    exec->Signal(SELF(exec) b->opener, b->startup_signal);
    if (!b->worker_ready) return;
    for (;;) {
        exec->Wait(SELF(exec) b->wake_mask);
        exec->ObtainSemaphore(SELF(exec) &b->lock);
        uint8_t link = !!(PORT[PORT_STATE] & STATE_LINK);
        if (link != b->link) {
            b->link = link;
            if (b->online) report_events(b, link ? S2EVENT_ONLINE : S2EVENT_OFFLINE);
        }
        int i;
        for (i = 0; i < 64 && b->online; ++i) {
            if (port(b->rx, 0, DO_RECEIVE) != 0 || !PORT[PORT_LENGTH])
                break;
            unsigned n = PORT[PORT_LENGTH];
            if (n >= HEADER && n <= FRAME) deliver(b, b->rx, n);
        }
        exec->ReleaseSemaphore(SELF(exec) &b->lock);
        if (i == 64) exec->Signal(SELF(exec) b->rx_task, b->wake_mask);     /* more may wait: come back, after the others */
        else if (b->online && (PORT[PORT_CAPS] & 4)) PORT[PORT_IRQ] = 1;
    }
}

/* The network saved by PiWiFi goes to the port, once; a start of the system then waits for its link, so that
   the stack does not ask for an address before the radio has joined. */
static void saved_network(struct net_base *b)
{
    struct ExecIFace *exec = b->exec;
    struct Library *dos;
    struct DOSIFace *d;
    int32 got = 0;

    if (b->saved || !(PORT[PORT_CAPS] & 8) || exec->FindTask(SELF(exec) 0)->tc_Node.ln_Type != NT_PROCESS)
        return;
    b->saved = 1;
    if (!(dos = exec->OpenLibrary(SELF(exec) "dos.library", 50)))
        return;
    if ((d = (struct DOSIFace *)exec->GetInterface(SELF(exec) dos, "main", 1, 0))) {
        APTR window = d->SetProcWindow(SELF(d) (APTR)-1);       /* no requester for a missing volume */
        BPTR file = d->Open(SELF(d) "ENVARC:AmiPi603/WiFi", MODE_OLDFILE);
        if (file) {
            got = d->Read(SELF(d) file, b->tx, WIFI_JOIN_SIZE);
            d->Close(SELF(d) file);
        }
        d->SetProcWindow(SELF(d) window);
        exec->DropInterface(SELF(exec) (struct Interface *)d);
    }
    exec->CloseLibrary(SELF(exec) dos);
    if (got == WIFI_JOIN_SIZE && port(b->tx, WIFI_JOIN_SIZE, DO_REMEMBER) == 0 && !(PORT[PORT_STATE] & STATE_LINK)) {
        /* the port gives up a join after twelve seconds; the count is only a second limit */
        int seen = 0;
        for (uint32_t i = 0; i < 150 && !(PORT[PORT_STATE] & STATE_LINK); ++i) {
            if (port(b->rx, 0, DO_STATUS) == 0) {
                if (b->rx[7] & (WIFI_JOINING | WIFI_WORK_BUSY)) seen = 1;
                else if (seen || i > 10) break;
            }
            for (volatile uint32_t spin = 0; spin < 100000 && !(PORT[PORT_STATE] & STATE_LINK); ++spin)
                ;
        }
    }
    for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) b->tx[i] = 0;
}

static void open_unit(struct DeviceManagerInterface *self, struct IORequest *io, uint32 unit, uint32 flags)
{
    struct net_base *b = (struct net_base *)self->Data.LibBase;
    struct ExecIFace *exec = b->exec;
    (void)flags;
    io->io_Error = IOERR_OPENFAIL;
    if (unit)
        return;
    exec->ObtainSemaphore(SELF(exec) &b->lock);
    if (!(PORT[PORT_STATE] & STATE_THERE)) {
        /* Bring the radio up. the caller spins on the state register meanwhile (a second or two,
         * up to ten more for joining the network); a timer if that hurts. */
        PORT[PORT_COMMAND] = DO_START;
        for (uint32_t i = 0; i < 40000000 && !(PORT[PORT_STATE] & (STATE_THERE | STATE_FAILED)); ++i)
            ;
    }
    if (PORT[PORT_STATE] & STATE_THERE) {
        uint32_t high = PORT[PORT_MAC_HIGH], low = PORT[PORT_MAC_LOW];
        saved_network(b);
        b->mac[0] = high >> 24; b->mac[1] = high >> 16; b->mac[2] = high >> 8; b->mac[3] = high;
        b->mac[4] = low >> 24; b->mac[5] = low >> 16;
        if (!b->task) {
            struct TagItem tags[] = { { AT_Param1, (uint32)b }, { TAG_END, 0 } };
            int bit = exec->AllocSignal(SELF(exec) -1);
            if (bit >= 0) {
                b->startup_signal = 1u << bit;
                b->opener = exec->FindTask(SELF(exec) 0);
                b->task = exec->CreateTask(SELF(exec) DEVICE_NAME, 5, receiver, 16384, tags);
                if (b->task) {
                    exec->Wait(SELF(exec) b->startup_signal);
                    if (!b->worker_ready) b->task = 0;
                }
                exec->FreeSignal(SELF(exec) bit);
            }
        }
        if (b->task) {
            b->device.dd_Library.lib_OpenCnt++;
            b->device.dd_Library.lib_Flags &= ~LIBF_DELEXP;
            ((struct IOSana2Req *)io)->ios2_BufferManagement = b;
            io->io_Device = &b->device;
            io->io_Unit = &b->unit;
            io->io_Error = 0;
        }
    }
    exec->ReleaseSemaphore(SELF(exec) &b->lock);
}

static void drain(struct net_base *b, struct List *list, int error)
{
    struct Node *node;
    while ((node = b->exec->RemHead(SELF(b->exec) list))) {
        struct IORequest *io = (struct IORequest *)node;
        io->io_Error = error;
        b->exec->ReplyMsg(SELF(b->exec) &io->io_Message);
    }
}

/* The receiver task lives as long as the system: the device stays in memory */
static APTR expunge(struct DeviceManagerInterface *self) { (void)self; return 0; }

static APTR close_unit(struct DeviceManagerInterface *self, struct IORequest *io)
{
    struct net_base *b = (struct net_base *)self->Data.LibBase;
    b->exec->ObtainSemaphore(SELF(b->exec) &b->lock);
    if (--b->device.dd_Library.lib_OpenCnt == 0) {
        b->online = b->configured = 0;
        b->hook = 0;
        drain(b, &b->readers, IOERR_ABORTED);
        drain(b, &b->events, IOERR_ABORTED);
    }
    io->io_Unit = 0;
    io->io_Device = 0;
    b->exec->ReleaseSemaphore(SELF(b->exec) &b->lock);
    return 0;
}

static int write_packet(struct net_base *b, struct IOSana2Req *r)
{
    unsigned n = r->ios2_DataLength;
    int raw = r->ios2_Req.io_Flags & SANA2IOF_RAW;
    if ((raw && (n < HEADER || n > FRAME)) || (!raw && n > MTU))
        return S2ERR_MTU_EXCEEDED;
    if (!(PORT[PORT_STATE] & STATE_LINK))
        return S2ERR_OUTOFSERVICE;
    int error = copy_packet(b, r, S2_CopyFromBuff, b->tx + (raw ? 0 : HEADER), r->ios2_Data, n);
    if (error)
        return error;
    if (!raw) {
        for (unsigned i = 0; i < 6; ++i) {
            b->tx[i] = r->ios2_Req.io_Command == S2_BROADCAST ? 255 : r->ios2_DstAddr[i];
            b->tx[i + 6] = b->mac[i];
        }
        b->tx[12] = (uint8_t)(r->ios2_PacketType >> 8);
        b->tx[13] = (uint8_t)r->ios2_PacketType;
        n += HEADER;
    }
    if (port(b->tx, n, DO_SEND) != 0)
        return S2ERR_NO_RESOURCES;
    b->stats.PacketsSent++;
    return 0;
}

static int queue(struct net_base *b, struct List *list, struct IOSana2Req *r, int *queued)
{
    r->ios2_Req.io_Flags &= ~IOF_QUICK;
    r->ios2_Req.io_Message.mn_Node.ln_Type = NT_MESSAGE;
    b->exec->AddTail(SELF(b->exec) list, &r->ios2_Req.io_Message.mn_Node);
    *queued = 1;
    return 0;
}

static int dispatch(struct net_base *b, struct IOSana2Req *r, int *queued)
{
    switch (r->ios2_Req.io_Command) {
    case WIFI_GET_STATUS:
        if (!(PORT[PORT_CAPS] & 2)) return IOERR_NOCMD;
        if (!r->ios2_Data || r->ios2_DataLength < WIFI_STATUS_SIZE) return IOERR_BADLENGTH;
        if (port(b->rx, 0, DO_STATUS) != 0) return S2ERR_NO_RESOURCES;
        b->exec->CopyMem(SELF(b->exec) b->rx, r->ios2_Data, WIFI_STATUS_SIZE);
        r->ios2_DataLength = WIFI_STATUS_SIZE;
        return 0;
    case WIFI_SCAN: case WIFI_REFRESH:
        if (!(PORT[PORT_CAPS] & 2)) return IOERR_NOCMD;
        PORT[PORT_COMMAND] = r->ios2_Req.io_Command == WIFI_SCAN ? DO_SCAN : DO_REFRESH;
        return PORT[PORT_COMMAND] ? S2ERR_NO_RESOURCES : 0;
    case WIFI_JOIN: case WIFI_REMEMBER: {
        uint32_t result;
        if (!(PORT[PORT_CAPS] & 8)) return IOERR_NOCMD;
        if (!r->ios2_Data || r->ios2_DataLength != WIFI_JOIN_SIZE) return IOERR_BADLENGTH;
        b->exec->CopyMem(SELF(b->exec) r->ios2_Data, b->tx, WIFI_JOIN_SIZE);
        result = port(b->tx, WIFI_JOIN_SIZE, r->ios2_Req.io_Command == WIFI_JOIN ? DO_JOIN : DO_REMEMBER);
        for (unsigned i = 0; i < WIFI_JOIN_SIZE; i++) b->tx[i] = 0;
        return result ? S2ERR_NO_RESOURCES : 0;
    }
    case WIFI_LEAVE:
        if (!(PORT[PORT_CAPS] & 8)) return IOERR_NOCMD;
        PORT[PORT_COMMAND] = DO_LEAVE;
        return PORT[PORT_COMMAND] ? S2ERR_NO_RESOURCES : 0;
    case S2_DEVICEQUERY: {
        struct Sana2DeviceQuery *q = r->ios2_StatData;
        if (!q || q->SizeAvailable < 2 * sizeof(ULONG))
            return IOERR_BADLENGTH;
        unsigned n = q->SizeAvailable < sizeof(*q) ? q->SizeAvailable : sizeof(*q);
        struct Sana2DeviceQuery answer = { .SizeAvailable = q->SizeAvailable,
            .SizeSupplied = n, .AddrFieldSize = 48, .MTU = MTU, .BPS = 54000000,
            .HardwareType = S2WireType_Ethernet };
        b->exec->CopyMem(SELF(b->exec) &answer, q, n);
        return 0;
    }
    case S2_GETSTATIONADDRESS:
        for (unsigned i = 0; i < 6; ++i)
            r->ios2_SrcAddr[i] = r->ios2_DstAddr[i] = b->mac[i];
        return 0;
    case S2_CONFIGINTERFACE:
        if (b->configured)
            return S2ERR_BAD_STATE;
        for (unsigned i = 0; i < 6; ++i)    /* the address of the radio is the one in use, whatever was asked for */
            r->ios2_SrcAddr[i] = b->mac[i];
        b->configured = b->online = 1;
        b->link = !!(PORT[PORT_STATE] & STATE_LINK);
        if (b->link) report_events(b, S2EVENT_ONLINE);
        return 0;
    case S2_SANA2HOOK: {
        struct Sana2Hook *h = r->ios2_Data;
        if (!h || r->ios2_DataLength < sizeof(*h))
            return IOERR_BADLENGTH;
        b->hook = h;
        return 0;
    }
    case S2_ONLINE:
        b->online = 1;
        b->link = !!(PORT[PORT_STATE] & STATE_LINK);
        if (b->link) report_events(b, S2EVENT_ONLINE);
        return 0;
    case S2_OFFLINE:
        b->online = 0;
        report_events(b, S2EVENT_OFFLINE);
        drain(b, &b->readers, S2ERR_OUTOFSERVICE);
        return 0;
    case S2_GETGLOBALSTATS:
        if (!r->ios2_StatData)
            return IOERR_BADADDRESS;
        b->exec->CopyMem(SELF(b->exec) &b->stats, r->ios2_StatData, sizeof(b->stats));
        return 0;
    case S2_ADDMULTICASTADDRESS: case S2_DELMULTICASTADDRESS: case S2_TRACKTYPE: case S2_UNTRACKTYPE:
        return 0;
    case S2_ONEVENT: {
        ULONG mask = r->ios2_WireError;
        if (!mask || (mask & ~(S2EVENT_ONLINE | S2EVENT_OFFLINE))) {
            r->ios2_WireError = S2WERR_BAD_EVENT;
            return S2ERR_NOT_SUPPORTED;
        }
        ULONG current = b->online && (PORT[PORT_STATE] & STATE_LINK) ? S2EVENT_ONLINE : S2EVENT_OFFLINE;
        if (mask & current) { r->ios2_WireError = current; return 0; }
        return queue(b, &b->events, r, queued);
    }
    case CMD_WRITE: case S2_BROADCAST: case S2_MULTICAST:
        return b->configured && b->online ? write_packet(b, r) : S2ERR_OUTOFSERVICE;
    case CMD_READ:
        if (!b->hook || !b->configured)
            return S2ERR_BAD_STATE;
        return queue(b, &b->readers, r, queued);
    case S2_READORPHAN:
        return IOERR_NOCMD;
    default:
        r->ios2_WireError = S2WERR_GENERIC_ERROR;
        return IOERR_NOCMD;
    }
}

static void begin_io(struct DeviceManagerInterface *self, struct IORequest *io)
{
    struct net_base *b = (struct net_base *)self->Data.LibBase;
    struct IOSana2Req *r = (struct IOSana2Req *)io;
    int queued = 0;
    b->exec->ObtainSemaphore(SELF(b->exec) &b->lock);
    if (io->io_Command != S2_ONEVENT) r->ios2_WireError = 0;
    io->io_Error = dispatch(b, r, &queued);
    b->exec->ReleaseSemaphore(SELF(b->exec) &b->lock);
    if (!queued && !(io->io_Flags & IOF_QUICK))
        b->exec->ReplyMsg(SELF(b->exec) &io->io_Message);
}

static void abort_io(struct DeviceManagerInterface *self, struct IORequest *io)
{
    struct net_base *b = (struct net_base *)self->Data.LibBase;
    struct List *lists[] = { &b->readers, &b->events };
    b->exec->ObtainSemaphore(SELF(b->exec) &b->lock);
    for (int l = 0; l < 2; ++l)
        for (struct Node *n = lists[l]->lh_Head; n->ln_Succ; n = n->ln_Succ)
            if (n == &io->io_Message.mn_Node) {
                b->exec->Remove(SELF(b->exec) n);
                io->io_Error = IOERR_ABORTED;
                b->exec->ReplyMsg(SELF(b->exec) &io->io_Message);
                l = 2;
                break;
            }
    b->exec->ReleaseSemaphore(SELF(b->exec) &b->lock);
}

static uint32 obtain(struct DeviceManagerInterface *self)
{ return __sync_fetch_and_add(&self->Data.RefCount, 1); }
static uint32 release(struct DeviceManagerInterface *self)
{ return __sync_fetch_and_sub(&self->Data.RefCount, 1); }
static const APTR vectors[] = {
    (APTR)obtain, (APTR)release, 0, 0, (APTR)open_unit, (APTR)close_unit,
    (APTR)expunge, 0, (APTR)begin_io, (APTR)abort_io, (APTR)-1
};
static const struct TagItem manager[] = {
    { MIT_Name, (uint32)"__device" }, { MIT_VectorTable, (uint32)vectors },
    { MIT_Version, 1 }, { TAG_END, 0 }
};
static const struct TagItem * const interfaces[] = { manager, 0 };
static const struct TagItem create[] = {
    { CLT_DataSize, sizeof(struct net_base) }, { CLT_Interfaces, (uint32)interfaces },
    { CLT_InitFunc, (uint32)init }, { TAG_END, 0 }
};
const struct Resident resident = {
    RTC_MATCHWORD, (struct Resident *)&resident, (APTR)(&resident + 1),
    RTF_NATIVE | RTF_AUTOINIT, 1, NT_DEVICE, 0, (STRPTR)DEVICE_NAME,
    (STRPTR)DEVICE_NAME " 1.5", (APTR)create
};
int _start(void) { return 20; }
