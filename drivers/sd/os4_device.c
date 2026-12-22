/* SPDX-License-Identifier: MPL-2.0 */
#include <dos/dos.h>
#include <exec/devices.h>
#include <exec/errors.h>
#include <exec/interfaces.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/resident.h>
#include <exec/semaphores.h>
#include <exec/exectags.h>
#include <exec/interrupts.h>
#include <exec/tasks.h>
#include <hardware/intbits.h>
#include <interfaces/exec.h>
#include <devices/trackdisk.h>
#include <utility/tagitem.h>
#include <devices/newstyle.h>
#include <devices/scsidisk.h>
#include "bridge.h"

/* adtools gcc passes the interface pointer by itself (libcall); a stock PowerPC gcc needs it spelled out */
#if defined(__amigaos4__) && !defined(SD_EXPLICIT_SELF)
#define SELF(i)
#else
#define SELF(i) (i),
#endif

#ifndef SD_FORCE_SYNC
#define SD_FORCE_SYNC 0
#endif

/* Opt-in first-sleep diagnostics; SD_WAIT_ALL reproduces the installed 1.4 policy. */
#if SD_TRACE_TIME    /* measurement only: time marks for the counters of the emulator (PPC_PERF build) */
#define SD_MARK(n) SD_PORT_WRITE(PORT_TRACE, 0x53540000u | (n))
#else
#define SD_MARK(n) ((void)0)
#endif
#ifndef SD_TRACE_WAKE
#define SD_TRACE_WAKE 0
#endif
#ifndef SD_WAIT_ALL
#define SD_WAIT_ALL 0
#endif

#ifndef SD_TRACE_REQUESTS
#define SD_TRACE_REQUESTS 0
#endif

#ifndef TD_READ64
#define TD_READ64 24
#define TD_WRITE64 25
#define TD_SEEK64 26
#define TD_FORMAT64 27
#endif

#ifdef SD_LOOPBACK
#define DEVICE_NAME "amigappc-sd-test.device"
#include "fixture.h"
#else
#ifndef DEVICE_NAME
#define DEVICE_NAME "amigappc-sd.device"
#endif
/*
 * SD card port of the Blizzard PPC model of the AmigaPPC fork of Emu68
 * (src/boards/sdcard.c): 32-bit registers, the ARM side does the transfer
 * to or from the buffer while the write to PORT_COMMAND is in progress.
 */
#ifndef PORT
#define PORT ((volatile uint32_t *)0x00f70000)
#endif
#ifndef SD_PORT_READ
#define SD_PORT_READ(reg) PORT[reg]
#define SD_PORT_WRITE(reg, value) (PORT[reg] = (value))
#endif
/* PORT_MAX: sectors per command the ARM side takes (0 on the first versions: 8). PORT_FAULT: after PORT_RETRY, the
 * address in the buffer that had no translation. */
enum { PORT_COMMAND, PORT_LBA, PORT_COUNT, PORT_BUFFER, PORT_CAPACITY, PORT_ID, PORT_TRACE, PORT_MAX, PORT_FAULT,
       PORT_CAPS, PORT_REQUEST_ID, PORT_STATE, PORT_DONE_ID, PORT_RESULT, PORT_IRQ, PORT_RETIRE, PORT_EPOCH, PORT_WAIT,
       PORT_BOOT /* sectors of the card's FAT boot partition, 0 on firmware without it */,
       PORT_SLICES /* number of further type 0x76 partitions (CAPS bit 4), then the sectors of each at PORT_SLICE0 + n */,
       PORT_SLICE0 };

enum { ASYNC_READ = 0x101, ASYNC_WRITE, ASYNC_COLLECT };
enum { STATE_IDLE, STATE_PREPARING, STATE_QUEUED, STATE_RUNNING, STATE_DONE, STATE_COLLECTED, STATE_CLOSED };
enum { PORT_ACCEPTED = 8, PORT_BUSY = 9 };
enum { PORT_OK, PORT_ABSENT, PORT_RANGE, PORT_IO, PORT_RETRY };
enum { PORT_MAGIC = 0x41505344, PORT_BATCH = 8 };
#endif

enum { SD_SLICES = 7, DISK_SHIFT = 16 }; /* further disk n (1..7): n << 16 in the command, sectors count from its start */

/* 32 concurrent preparations/requests; exhaustion fails before admission.
 * Grow this resident pool if real callers need more; no allocation in the worker. */
#define SD_REQUESTS 32
struct sd_work {
    struct Message message;
    struct IOStdReq *request;
    struct IOStdReq io;
    struct SCSICmd scsi;
    uint8_t cdb[10];
    struct { APTR address; uint32_t size; } pins[5];
    unsigned pin_count;
#if SD_TRACE_WAKE
    unsigned trace_attempts, trace_refused;
#endif
    int state; /* free, preparing, queued, active, cancelled */
};

struct sd_base {
    struct Device device;
    struct Unit unit, boot_unit, slice_unit[SD_SLICES]; /* units 0, 1 and 2..8 */
    struct ExecIFace *exec;
    BPTR segment;
    struct SignalSemaphore lock;
    uint8_t sense_key, sense_asc;
#ifndef SD_LOOPBACK
    int async;
    uint8_t *bounce;
    uint32_t bounce_sectors;
    volatile int waiting;
    struct Task *task, *opener, *worker;
    uint32_t startup_signal, wake_mask, next_id;
    struct MsgPort port;
    struct List cancelled;
    struct Interrupt ports, vblank;
    struct sd_work work[SD_REQUESTS];
#if SD_TRACE_WAKE
    struct sd_work *trace_work;
    int trace_started, trace_active;
#endif
#endif
    /* four registered change requests (the file system sends one); a fifth stays pending
     * and unknown to AbortIO, as all of them did before 1.3. The card never changes, so none is ever caused. */
    struct IORequest *change[4];
#ifdef SD_LOOPBACK
    struct sd_link link;
    struct sd_window test_window;
#endif
};

#ifdef SD_LOOPBACK
static void ring(void *context)
{
    sd_serve(context, &sd_fixture);
}

static enum sd_result media_capacity(struct sd_base *base, uint32_t *sectors)
{
    return sd_capacity(&base->link, sectors);
}
static uint32_t boot_sectors(void)
{
    return 0;
}
static uint32_t slice_sectors(uint32_t slice)
{
    (void)slice;
    return 0;
}

static enum sd_result media_io(struct sd_base *base, uint32_t disk, uint32_t lba, uint8_t *data,
                               uint32_t count, int write, uint32_t *completed)
{
    uint32_t sectors, actual = 0;
    (void)disk;
    *completed = 0;
    enum sd_result result = sd_capacity(&base->link, &sectors);
    if (write)
        return SD_PROTOCOL;
    if (result != SD_OK)
        return result;
    result = sd_read(&base->link, sectors, lba * SD_SECTOR, data, count * SD_SECTOR, &actual);
    *completed = actual / SD_SECTOR;
    return result;
}
#else
static enum sd_result media_capacity(struct sd_base *base, uint32_t *sectors)
{
    (void)base;
    *sectors = SD_PORT_READ(PORT_CAPACITY);
    return *sectors ? SD_OK : SD_ABSENT;
}
static uint32_t boot_sectors(void)
{
    return SD_PORT_READ(PORT_BOOT);
}
/* Sectors of the further 0x76 partition n (0-based), 0 if there is none or the firmware does not know them */
static uint32_t slice_sectors(uint32_t slice)
{
    if ((SD_PORT_READ(PORT_CAPS) & 0xffffff10u) != 0x53440110u || slice >= SD_SLICES
        || slice >= SD_PORT_READ(PORT_SLICES))
        return 0;
    return SD_PORT_READ(PORT_SLICE0 + slice);
}

/* One resident buffer, used only under the sync semaphore or by the sole worker.
 * CHIP is known up front; other bus RAM is detected by a repeated fault
 * on a page we just touched. A transient missing fast-RAM translation stays direct. */
static uint32_t port_batch(void)
{
    uint32_t n = SD_PORT_READ(PORT_MAX);
    return n >= PORT_BATCH && n <= 256 ? n : PORT_BATCH;
}

static uint8_t *batch_buffer(struct sd_base *b, uint8_t *data, uint32_t bytes, int write)
{
    if (!(b->exec->TypeOfMem(SELF(b->exec) data) & MEMF_CHIP)) return data;
    if (write) b->exec->CopyMem(SELF(b->exec) data, b->bounce, bytes);
    return b->bounce;
}

static int retry_buffer(struct sd_base *b, uint8_t *data, uint32_t bytes, int write,
                        uint8_t **buffer, uint32_t *at, uint32_t *last_page)
{
    uint32_t fault = SD_PORT_READ(PORT_FAULT);
    *at = fault - (uint32_t)(uintptr_t)*buffer;
    if (*at >= bytes) { *at = 0; *last_page = UINT32_MAX; return 0; }
    uint32_t page = fault & ~4095u;
    if (*buffer == data && page == *last_page) {
        if (write) b->exec->CopyMem(SELF(b->exec) data, b->bounce, bytes);
        *buffer = b->bounce; *at = 0; *last_page = UINT32_MAX;
        return 1;
    }
    *last_page = page;
    return 0;
}

static enum sd_result async_io(struct sd_base *, uint32_t, uint32_t, uint8_t *, uint32_t, int, uint32_t *);

static enum sd_result media_io(struct sd_base *base, uint32_t disk, uint32_t lba, uint8_t *data,
                               uint32_t count, int write, uint32_t *completed)
{
    if (base->async)
        return async_io(base, disk, lba, data, count, write, completed);
    uint32_t batch = port_batch();
    *completed = 0;
    if (batch > base->bounce_sectors) batch = base->bounce_sectors;
    while (count) {
        uint32_t n = count < batch ? count : batch, status = PORT_RETRY, at = 0;
        uint8_t *buffer = batch_buffer(base, data, n * SD_SECTOR, write);
        uint32_t last_page = UINT32_MAX;
        for (int tries = 0; tries < 1000 && status == PORT_RETRY; ++tries) {
            volatile uint8_t *v = buffer;
            /* The ARM side follows the translations the CPU has for the buffer
             * right now: make sure both ends of the piece have one, and the
             * place it missed last time. */
            if (write) {
                (void)v[0];
                (void)v[at];
                (void)v[n * SD_SECTOR - 1];
            } else {
                v[0] = v[0];
                v[at] = v[at];
                v[n * SD_SECTOR - 1] = v[n * SD_SECTOR - 1];
            }
            SD_PORT_WRITE(PORT_LBA, lba);
            SD_PORT_WRITE(PORT_COUNT, n);
            SD_PORT_WRITE(PORT_BUFFER, (uint32_t)(uintptr_t)buffer);
            SD_PORT_WRITE(PORT_COMMAND, disk << DISK_SHIFT | (write ? 2 : 1));
            status = SD_PORT_READ(PORT_COMMAND);
            if (status == PORT_RETRY) {
                retry_buffer(base, data, n * SD_SECTOR, write, &buffer, &at, &last_page);
            }
        }
        if (status != PORT_OK)
            return status == PORT_ABSENT ? SD_ABSENT : status == PORT_RANGE ? SD_RANGE : SD_IO;
        if (!write && buffer != data) base->exec->CopyMem(SELF(base->exec) buffer, data, n * SD_SECTOR);
        *completed += n;
        lba += n;
        data += n * SD_SECTOR;
        count -= n;
    }
    return SD_OK;
}
#endif

#ifndef SD_LOOPBACK
#if SD_TRACE_WAKE
static inline __attribute__((always_inline)) uint32_t wake_sp(void)
{
#if defined(__powerpc__) || defined(__PPC__)
    uint32_t sp;
    __asm__ volatile("mr %0,1" : "=r"(sp));
    return sp;
#else
    return (uint32_t)(uintptr_t)__builtin_frame_address(0); /* native harness only */
#endif
}
/* Fixed four-word records. No tracing in interrupt servers or Exec calls here. */
static inline __attribute__((always_inline)) void wake_trace(uint32_t stage, uint32_t a, uint32_t b, uint32_t c)
{
    SD_PORT_WRITE(PORT_TRACE, 0x53570000u | stage);
    SD_PORT_WRITE(PORT_TRACE, a);
    SD_PORT_WRITE(PORT_TRACE, b);
    SD_PORT_WRITE(PORT_TRACE, c);
}
#endif

/* Full barriers order guest data and the retained MMIO state on PPC. */
static void port_barrier(void) { __sync_synchronize(); }

static uint32 ports_interrupt(struct ExceptionContext *context, struct ExecBase *sysbase, APTR data)
{
    struct sd_base *b = data;
    (void)context; (void)sysbase;
    if ((SD_PORT_READ(PORT_IRQ) & 3) == 3) {
        SD_PORT_WRITE(PORT_IRQ, 0);
        port_barrier();
        b->exec->Signal(SELF(b->exec) b->worker, b->wake_mask);
    }
    return 0; /* PORTS is shared with network and CIA servers. */
}

static uint32 vblank_interrupt(struct ExceptionContext *context, struct ExecBase *sysbase, APTR data)
{
    struct sd_base *b = data;
    (void)context; (void)sysbase;
    uint32_t state = SD_PORT_READ(PORT_STATE);
    /* lost IRQ costs up to one VBlank (20 ms); no private timer. */
    if (b->waiting || state == STATE_DONE || state == STATE_COLLECTED || state == STATE_CLOSED)
        b->exec->Signal(SELF(b->exec) b->worker, b->wake_mask);
    return 0;
}

static enum sd_result async_io(struct sd_base *b, uint32_t disk, uint32_t lba, uint8_t *data,
                               uint32_t count, int write, uint32_t *completed)
{
    struct ExecIFace *exec = b->exec;
    uint32_t batch = port_batch();
    *completed = 0;
    if (batch > b->bounce_sectors) batch = b->bounce_sectors;
    while (count) {
        uint32_t n = count < batch ? count : batch, status = PORT_RETRY, at = 0;
        uint32_t id = b->next_id, epoch = SD_PORT_READ(PORT_EPOCH);
        uint8_t *buffer = batch_buffer(b, data, n * SD_SECTOR, write);
        uint32_t last_page = UINT32_MAX;
        if (SD_PORT_READ(PORT_STATE) != STATE_IDLE) return SD_IO;
        /* Consume stale signals before submission, using only the Wi-Fi Exec API.
         * Signal self guarantees this Wait cannot block. Never clear after checking DONE. */
#if SD_SETSIGNAL
        exec->SetSignal(SELF(exec) 0, b->wake_mask);
#else
        exec->Signal(SELF(exec) b->worker, b->wake_mask);
        exec->Wait(SELF(exec) b->wake_mask);
#endif
        for (int tries = 0; tries < 1000 && status == PORT_RETRY; ++tries) {
            /* RETRY has not admitted a card command; changing the buffer is safe. */
            volatile uint8_t *v = buffer;
            if (write) { (void)v[0]; (void)v[at]; (void)v[n * SD_SECTOR - 1]; }
            else { v[0] = v[0]; v[at] = v[at]; v[n * SD_SECTOR - 1] = v[n * SD_SECTOR - 1]; }
            SD_PORT_WRITE(PORT_LBA, lba);
            SD_PORT_WRITE(PORT_COUNT, n);
            SD_PORT_WRITE(PORT_BUFFER, (uint32_t)(uintptr_t)buffer);
            SD_PORT_WRITE(PORT_REQUEST_ID, id);
            port_barrier();
            SD_PORT_WRITE(PORT_COMMAND, disk << DISK_SHIFT | (write ? ASYNC_WRITE : ASYNC_READ));
            port_barrier();
            status = SD_PORT_READ(PORT_COMMAND);
            if (status == PORT_RETRY) {
                retry_buffer(b, data, n * SD_SECTOR, write, &buffer, &at, &last_page);
            }
        }
        if (status == PORT_ACCEPTED) {
            b->waiting = 1;
            for (int first = 1;; first = 0) {
                /* Short reads can finish within SD_WAIT_US (ARM-side knob).
                 * Writes and large reads sleep immediately instead of spending
                 * the same spin budget before an inevitable task switch. */
                uint32_t state = SD_PORT_READ(first && (SD_WAIT_ALL || (!write && n <= 8)) ? PORT_WAIT : PORT_STATE);
                port_barrier();
                if (SD_PORT_READ(PORT_EPOCH) != epoch || state == STATE_CLOSED) {
                    b->waiting = 0;
                    SD_PORT_WRITE(PORT_IRQ, 0);
                    return SD_IO; /* Session invalidated: never collect, retire or replay stale work. */
                }
                if (state == STATE_DONE && SD_PORT_READ(PORT_DONE_ID) == id) break;
                /* The interrupt is enabled only when there is something to sleep for: one which arrives
                 * after WAIT has already seen the end costs more than the request (A1200, measured).
                 * A request finished meanwhile raises it at once; the state is read again anyway. */
                if (first) { SD_PORT_WRITE(PORT_IRQ, 1); port_barrier(); continue; }
                /* Retained state checked before EVERY sleeping wait. No lock is held.
                 * no worker timeout/replay; a stuck owner requires reset. */
#if SD_TRACE_WAKE
                if (!b->trace_started) {
                    struct sd_work *w = b->trace_work;
                    b->trace_started = b->trace_active = 1;
                    wake_trace(10, (uint32_t)(uintptr_t)b->worker, (uint32_t)(uintptr_t)b->worker->tc_SPLower,
                               (uint32_t)(uintptr_t)b->worker->tc_SPUpper);
                    wake_trace(11, (uint32_t)(uintptr_t)b, (uint32_t)(uintptr_t)w, w ? (uint32_t)(uintptr_t)w->request : 0);
                    if (w) {
                        wake_trace(12, w->trace_attempts, w->trace_refused, w->pin_count);
                        for (unsigned i = 0; i < w->pin_count; ++i)
                            wake_trace(13, i, (uint32_t)(uintptr_t)w->pins[i].address, w->pins[i].size);
                    }
                }
                if (b->trace_active) {
                    wake_trace(1, wake_sp(), id, (uint32_t)(uintptr_t)completed);
                    wake_trace(14, (uint32_t)(uintptr_t)data, count, write);
                }
#endif
                exec->Wait(SELF(exec) b->wake_mask);
#if SD_TRACE_WAKE
                if (b->trace_active) {
                    wake_trace(2, wake_sp(), id, (uint32_t)(uintptr_t)completed);
                    wake_trace(15, (uint32_t)(uintptr_t)data, count, write);
                }
#endif
            }
            b->waiting = 0;
            status = SD_PORT_READ(PORT_RESULT);
            if (status == PORT_OK && !write) {
                status = PORT_RETRY;
                at = 0; last_page = UINT32_MAX;
                for (int tries = 0; tries < 1000 && status == PORT_RETRY; ++tries) {
                    volatile uint8_t *v = buffer;
                    v[0] = v[0]; v[at] = v[at]; v[n * SD_SECTOR - 1] = v[n * SD_SECTOR - 1];
                    port_barrier();
                    SD_PORT_WRITE(PORT_COMMAND, ASYNC_COLLECT);
                    port_barrier();
                    status = SD_PORT_READ(PORT_COMMAND);
                    if (status == PORT_RETRY) {
                        if (retry_buffer(b, data, n * SD_SECTOR, 0, &buffer, &at, &last_page)) {
                            /* collect() uses PORT_BUFFER afresh: receive the retained read,
                             * never issue a second card READ after admission. */
                            SD_PORT_WRITE(PORT_BUFFER, (uint32_t)(uintptr_t)buffer);
                        }
                    }
                }
            }
            if (SD_PORT_READ(PORT_EPOCH) != epoch) return SD_IO;
            SD_PORT_WRITE(PORT_RETIRE, id | (!write && status != PORT_OK ? 0x80000000u : 0));
            port_barrier();
            if (SD_PORT_READ(PORT_STATE) != STATE_IDLE) return SD_IO;
            b->next_id = id == 0x7fffffffu ? 1 : id + 1;
        } else if (status == PORT_OK) status = PORT_IO; /* Only ACCEPTED admits an async batch. */
        SD_PORT_WRITE(PORT_IRQ, 0);
        if (status != PORT_OK)
            return status == PORT_ABSENT ? SD_ABSENT : status == PORT_RANGE ? SD_RANGE : SD_IO;
        if (!write && buffer != data) exec->CopyMem(SELF(exec) buffer, data, n * SD_SECTOR);
        *completed += n;
        lba += n; data += n * SD_SECTOR; count -= n;
#if SD_TRACE_WAKE
        if (b->trace_active) wake_trace(3, wake_sp(), (uint32_t)(uintptr_t)completed, *completed);
#endif
    }
    return SD_OK;
}

static void unit_task(struct sd_base *b);

static void start_async(struct sd_base *b)
{
    struct ExecIFace *exec = b->exec;
    uint32_t caps = SD_PORT_READ(PORT_CAPS);
    b->async = b->waiting = 0;
    b->task = b->worker = 0;
#if SD_TRACE_WAKE
    b->trace_work = 0;
    b->trace_started = b->trace_active = 0;
#endif
    if (SD_FORCE_SYNC || (caps & 0xffffff00u) != 0x53440100u || !(caps & 1)) return;
    int bit = exec->AllocSignal(SELF(exec) -1);
    if (bit < 0) return;
    b->startup_signal = 1u << bit;
    b->opener = exec->FindTask(SELF(exec) 0);
    struct TagItem tags[] = { { AT_Param1, (uintptr_t)b }, { TAG_END, 0 } };
    b->task = exec->CreateTask(SELF(exec) DEVICE_NAME, 5, unit_task, 16384, tags);
    if (b->task) exec->Wait(SELF(exec) b->startup_signal);
    if (!b->async) b->task = 0;
    exec->FreeSignal(SELF(exec) bit);
}
#endif

static struct sd_base *init(struct sd_base *base, BPTR segment, struct ExecIFace *exec)
{
    struct Library *lib = &base->device.dd_Library;
#ifndef SD_LOOPBACK
    if (SD_PORT_READ(PORT_ID) != PORT_MAGIC)
        return 0;
#endif
    lib->lib_Node.ln_Type = NT_DEVICE;
    lib->lib_Node.ln_Name = (STRPTR)DEVICE_NAME;
    lib->lib_Flags = LIBF_CHANGED | LIBF_SUMUSED;
    lib->lib_Version = 1;
    lib->lib_Revision = 7;
    lib->lib_IdString = (STRPTR)DEVICE_NAME " 1.7";
    base->sense_key = 0;
    base->sense_asc = 0;
    for (int i = 0; i < 4; ++i)
        base->change[i] = 0;
    base->exec = exec;
    base->segment = segment;
    exec->InitSemaphore(SELF(exec) &base->lock);
#ifdef SD_LOOPBACK
    base->link.window = &base->test_window;
    base->link.context = &base->test_window;
    base->link.submit = ring;
#else
    const struct TagItem tags[] = {
        { AVT_Type, MEMF_SHARED }, { AVT_Alignment, 4096 }, { AVT_Lock, 1 }, { TAG_END, 0 }
    };
    base->bounce_sectors = port_batch();
    base->bounce = exec->AllocVecTagList(SELF(exec) base->bounce_sectors * SD_SECTOR, tags);
    if (!base->bounce) return 0;
    if (exec->TypeOfMem(SELF(exec) base->bounce) & MEMF_CHIP) {
        exec->FreeVec(SELF(exec) base->bounce); base->bounce = 0;
        return 0; /* A bounce allocation must itself be ordinary shared memory. */
    }
    SD_PORT_WRITE(PORT_TRACE, 2000);
    start_async(base);
#endif
    return base;
}

static uint32 obtain(struct DeviceManagerInterface *self)
{
    return __sync_fetch_and_add(&self->Data.RefCount, 1);
}

static uint32 release(struct DeviceManagerInterface *self)
{
    return __sync_fetch_and_sub(&self->Data.RefCount, 1);
}

static void open_unit(struct DeviceManagerInterface *self, struct IORequest *io,
                      uint32 unit, uint32 flags)
{
    struct sd_base *base = (struct sd_base *)self->Data.LibBase;
    (void)flags;
    io->io_Error = IOERR_OPENFAIL;
#ifndef SD_LOOPBACK
#if !SD_TRACE_WAKE
    SD_PORT_WRITE(PORT_TRACE, 1000 + unit);
#endif
#endif
    /* mn_Length is not checked: callers commonly leave it unset. */
    /* 0: the first Amiga partition of the card, 1: its FAT boot partition, 2..8: the further 0x76 partitions */
    if (unit > 1 + SD_SLICES || (unit == 1 && !boot_sectors()) || (unit > 1 && !slice_sectors(unit - 2)))
        return;
    base->device.dd_Library.lib_OpenCnt++;
    base->device.dd_Library.lib_Flags &= ~LIBF_DELEXP;
    io->io_Device = &base->device;
    io->io_Unit = unit > 1 ? &base->slice_unit[unit - 2] : unit ? &base->boot_unit : &base->unit;
    io->io_Error = 0;
}

static APTR expunge(struct DeviceManagerInterface *self)
{
    struct sd_base *base = (struct sd_base *)self->Data.LibBase;
#ifndef SD_LOOPBACK
    /* async stays resident, including after Close with outstanding IO.
     * Unloading would need RemIntServer and a task join; neither is done here. */
    if (base->async) return 0;
#endif
    if (base->device.dd_Library.lib_OpenCnt) {
        base->device.dd_Library.lib_Flags |= LIBF_DELEXP;
        return 0;
    }
    APTR segment = (APTR)base->segment;
#ifndef SD_LOOPBACK
    base->exec->FreeVec(SELF(base->exec) base->bounce);
    base->bounce = 0;
#endif
    base->exec->Remove(SELF(base->exec) &base->device.dd_Library.lib_Node);
    base->exec->DeleteLibrary(SELF(base->exec) &base->device.dd_Library);
    return segment;
}

static APTR close_unit(struct DeviceManagerInterface *self, struct IORequest *io)
{
    struct sd_base *base = (struct sd_base *)self->Data.LibBase;
    io->io_Unit = 0;
    io->io_Device = 0;
    if (--base->device.dd_Library.lib_OpenCnt == 0 &&
        (base->device.dd_Library.lib_Flags & LIBF_DELEXP))
        return expunge(self);
    return 0;
}

/* Unit 1: the FAT boot partition (the Pi's firmware files), sectors with bit 31 set on the port */
#define BOOT_SECTOR 0x80000000u

/* Which further 0x76 partition (0-based) a request is for, -1 for the other units */
static int unit_slice(struct sd_base *base, struct IORequest *io)
{
    const struct Unit *u = (const struct Unit *)io->io_Unit;
    return u >= base->slice_unit && u < base->slice_unit + SD_SLICES ? (int)(u - base->slice_unit) : -1;
}

/* The size of the unit a request is for, and the first port sector of that unit */
static enum sd_result unit_capacity(struct sd_base *base, struct IORequest *io, uint32_t *sectors)
{
    const int slice = unit_slice(base, io);
    if (slice >= 0)
        *sectors = slice_sectors(slice);
    else if (io->io_Unit != &base->boot_unit)
        return media_capacity(base, sectors);
    else
        *sectors = boot_sectors();
    return *sectors ? SD_OK : SD_ABSENT;
}
static uint32_t unit_first(struct sd_base *base, struct IORequest *io)
{
    return io->io_Unit == &base->boot_unit ? BOOT_SECTOR : 0;
}
/* The further disk the port is to address, 0 for units 0 and 1 */
static uint32_t unit_disk(struct sd_base *base, struct IORequest *io)
{
    return (uint32_t)(unit_slice(base, io) + 1);
}

/* diskboot stops looking for units after a disk whose RigidDiskBlock says it is the last one (RDBFF_LAST,
 * RDBFF_LASTTID). Partitioning tools set that on every 0x76 partition they see alone, so hide it from the reader
 * where another 0x76 unit follows, and keep the block checksum right. The card is not written. */
enum { RDB_LIMIT = 16, RDB_LAST_BITS = 0x01 | 0x04 };

static uint32_t be32_at(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void hide_last_disk(struct sd_base *base, struct IORequest *io, uint32_t lba, uint8_t *data, uint32_t count)
{
    const int slice = unit_slice(base, io);
    if (lba >= RDB_LIMIT || (slice < 0 && io->io_Unit != &base->unit) || !slice_sectors((uint32_t)(slice + 1)))
        return;
    if (count > RDB_LIMIT - lba)
        count = RDB_LIMIT - lba;
    for (; count; --count, data += SD_SECTOR) {
        const uint32_t longs = be32_at(data + 4);
        uint32_t sum = 0;
        if (be32_at(data) != 0x5244534bu /* RDSK */ || longs < 6 || longs > SD_SECTOR / 4 || !(data[23] & RDB_LAST_BITS))
            continue;
        for (uint32_t i = 0; i < longs; ++i)
            sum += be32_at(data + 4 * i);
        if (sum)
            continue;
        sum = be32_at(data + 8) + (data[23] & RDB_LAST_BITS);
        data[23] &= (uint8_t)~RDB_LAST_BITS;
        data[8] = sum >> 24; data[9] = sum >> 16; data[10] = sum >> 8; data[11] = sum;
    }
}

static int exec_error(enum sd_result result)
{
    switch (result) {
    case SD_OK: return 0;
    case SD_ABSENT: return TDERR_DiskChanged;
    case SD_ALIGNMENT:
    case SD_RANGE: return IOERR_BADLENGTH;
    default: return TDERR_NotSpecified;
    }
}

static const uint16 commands[] = {
    CMD_READ, CMD_WRITE, CMD_UPDATE, CMD_CLEAR, TD_MOTOR, TD_SEEK, TD_FORMAT,
    TD_CHANGENUM, TD_CHANGESTATE, TD_PROTSTATUS, TD_GETGEOMETRY, TD_ADDCHANGEINT,
    TD_REMCHANGEINT, TD_READ64, TD_WRITE64, TD_SEEK64, TD_FORMAT64,
    HD_SCSICMD, NSCMD_DEVICEQUERY, NSCMD_TD_READ64, NSCMD_TD_WRITE64, NSCMD_TD_SEEK64,
    NSCMD_TD_FORMAT64, 0
};

static void sense_data(uint8_t *out, uint32_t n, uint8_t key, uint8_t asc)
{
    for (uint32_t i = 0; i < n; ++i)
        out[i] = i == 0 ? 0x70 : i == 2 ? key : i == 7 ? 10 : i == 12 ? asc : 0;
}

static int scsi_error(struct sd_base *base, struct SCSICmd *c, uint8_t key, uint8_t asc)
{
#ifndef SD_LOOPBACK
    if (base->async) base->exec->ObtainSemaphore(SELF(base->exec) &base->lock);
#endif
    base->sense_key = key;
    base->sense_asc = asc;
#ifndef SD_LOOPBACK
    if (base->async) base->exec->ReleaseSemaphore(SELF(base->exec) &base->lock);
#endif
    c->scsi_Status = 2;
    if ((c->scsi_Flags & SCSIF_AUTOSENSE) && c->scsi_SenseData) {
        uint32_t n = c->scsi_SenseLength < 18 ? c->scsi_SenseLength : 18;
        sense_data(c->scsi_SenseData, n, key, asc);
        c->scsi_SenseActual = n;
    }
    return HFERR_BadStatus;
}

/* The few SCSI commands partitioning tools and diskboot use to look at a disk */
static int scsi(struct sd_base *base, struct IOStdReq *io, int prepare)
{
    struct SCSICmd *c = io->io_Data;
    volatile uint8_t reply[60]; /* volatile keeps this zeroing free of libc calls */
    uint8_t *cmd, *out;
    uint32_t sectors, n = 0, lba, count, completed, length;
    enum sd_result result;
    io->io_Actual = 0;
    if (!c)
        return IOERR_BADLENGTH;
    c->scsi_Actual = 0;
    c->scsi_CmdActual = 0;
    c->scsi_Status = 0;
    c->scsi_SenseActual = 0;
    if (io->io_Length < sizeof(*c) || !c->scsi_Command || !c->scsi_CmdLength)
        return scsi_error(base, c, 5, 0x24);
    cmd = c->scsi_Command;
    out = (uint8_t *)c->scsi_Data;
    switch (cmd[0]) {
    case 0x00: case 0x03: case 0x12: case 0x1a: case 0x1b: case 0x1e:
        length = 6;
        break;
    case 0x25: case 0x28: case 0x2a: case 0x35:
        length = 10;
        break;
    default:
        c->scsi_CmdActual = 1;
        return scsi_error(base, c, 5, 0x20);
    }
    /* A longer CDB is taken: callers pad commands to 10 or 12 bytes (ATAPI habit), diskboot must not fail on that. */
    if (c->scsi_CmdLength < length)
        return scsi_error(base, c, 5, 0x24);
    c->scsi_CmdActual = length;
    for (int i = 0; i < 60; ++i)
        reply[i] = 0;
    if (unit_capacity(base, (struct IORequest *)io, &sectors) != SD_OK)
        sectors = 0;
    if (!sectors && cmd[0] != 0x03 && cmd[0] != 0x12)
        return scsi_error(base, c, 2, 0x3a);
    if (prepare) {
        if (cmd[0] == 0x28 || cmd[0] == 0x2a) {
            lba = (uint32_t)cmd[2] << 24 | (uint32_t)cmd[3] << 16 | cmd[4] << 8 | cmd[5];
            count = cmd[7] << 8 | cmd[8];
            if (lba > sectors || count > sectors - lba)
                return scsi_error(base, c, 5, 0x21);
            if (c->scsi_Length < count * SD_SECTOR || (count && !out))
                return scsi_error(base, c, 5, 0x24);
        }
        if (cmd[0] == 0x1a && (cmd[2] & 0x3f) != 3 && (cmd[2] & 0x3f) != 4 && (cmd[2] & 0x3f) != 0x3f)
            return scsi_error(base, c, 5, 0x24);
        return 0;
    }
    switch (cmd[0]) {
    case 0x00: case 0x1b: case 0x1e: case 0x35:
        /* FIFO barriers in async mode, no sticky uncertain-write error. */
        return 0;
    case 0x03: /* request sense, including the last failure without autosense */
        n = cmd[4] && cmd[4] < 18 ? cmd[4] : 18; /* allocation length 0 means "what the buffer holds", as before 1.2 */
        if (n > c->scsi_Length)
            n = c->scsi_Length;
        if (!out)
            n = 0;
#ifndef SD_LOOPBACK
        if (base->async) base->exec->ObtainSemaphore(SELF(base->exec) &base->lock);
#endif
        sense_data(out, n, base->sense_key, base->sense_asc);
        base->sense_key = 0;
        base->sense_asc = 0;
#ifndef SD_LOOPBACK
        if (base->async) base->exec->ReleaseSemaphore(SELF(base->exec) &base->lock);
#endif
        c->scsi_Actual = n;
        return 0;
    case 0x12: /* inquiry */
        reply[2] = 2;
        reply[3] = 2;
        reply[4] = 31;
        for (int i = 0; i < 28; ++i)
            reply[8 + i] = "AmigaPPC" "microSD card    " "1.4 "[i];
        n = cmd[4] && cmd[4] < 36 ? cmd[4] : 36; /* the same */
        break;
    case 0x1a: /* mode sense (6): Media Toolbox asks for the geometry pages and gives up on the disk without them */
    {
        /* 16 heads of 63 sectors, the cylinders follow from the size (24 bits: disks up to 8 TB) */
        const uint32_t page = cmd[2] & 0x3f, cylinders = sectors / (16 * 63);
        volatile uint8_t *p;
        if (page != 3 && page != 4 && page != 0x3f)
            return scsi_error(base, c, 5, 0x24);
        n = 4;
        if (!(cmd[1] & 8)) { /* block descriptor: number of blocks (0 if it does not fit) and their size */
            reply[3] = 8;
            if (sectors < 0x1000000) { reply[5] = sectors >> 16; reply[6] = sectors >> 8; reply[7] = sectors; }
            reply[10] = SD_SECTOR >> 8;
            n = 12;
        }
        if (page != 4) { /* format device page */
            p = reply + n;
            p[0] = 3; p[1] = 22; p[11] = 63; p[12] = SD_SECTOR >> 8; p[20] = 0x40;
            n += 24;
        }
        if (page != 3) { /* rigid disk geometry page */
            p = reply + n;
            p[0] = 4; p[1] = 22; p[2] = cylinders >> 16; p[3] = cylinders >> 8; p[4] = cylinders; p[5] = 16;
            n += 24;
        }
        reply[0] = n - 1;
        if (cmd[4] && cmd[4] < n)
            n = cmd[4];
        break;
    }
    case 0x25: /* read capacity */
        reply[0] = (sectors - 1) >> 24;
        reply[1] = (sectors - 1) >> 16;
        reply[2] = (sectors - 1) >> 8;
        reply[3] = sectors - 1;
        reply[6] = SD_SECTOR >> 8;
        n = 8;
        break;
    case 0x28: case 0x2a: /* read, write */
        lba = (uint32_t)cmd[2] << 24 | (uint32_t)cmd[3] << 16 | cmd[4] << 8 | cmd[5];
        count = cmd[7] << 8 | cmd[8];
        if (lba > sectors || count > sectors - lba)
            return scsi_error(base, c, 5, 0x21);
        if (c->scsi_Length < count * SD_SECTOR || (count && !out))
            return scsi_error(base, c, 5, 0x24);
        result = media_io(base, unit_disk(base, (struct IORequest *)io), unit_first(base, (struct IORequest *)io) | lba, out, count, cmd[0] == 0x2a, &completed);
        c->scsi_Actual = completed * SD_SECTOR;
        if (cmd[0] == 0x28)
            hide_last_disk(base, (struct IORequest *)io, lba, out, completed);
        if (result == SD_ABSENT)
            return scsi_error(base, c, 2, 0x3a);
        if (result == SD_RANGE)
            return scsi_error(base, c, 5, 0x21);
        if (result != SD_OK)
            return scsi_error(base, c, 3, cmd[0] == 0x2a ? 0x0c : 0x11);
        return 0;
    }
    if (n > c->scsi_Length)
        n = c->scsi_Length;
    if (!out)
        n = 0;
    for (uint32_t i = 0; i < n; ++i)
        out[i] = reply[i];
    c->scsi_Actual = n;
    return 0;
}

static int dispatch(struct sd_base *base, struct IOStdReq *io, int prepare)
{
    uint32_t sectors;
    enum sd_result result;
    int write = 0, wide = 0;
#if !defined(SD_LOOPBACK) && !SD_TRACE_REQUESTS && !SD_TRACE_WAKE
    SD_PORT_WRITE(PORT_TRACE, io->io_Command); /* shown on the console of the emulator, the first ones */
#endif
    switch (io->io_Command) {
    case HD_SCSICMD:
#if !defined(SD_LOOPBACK) && SD_TRACE_REQUESTS == 2 && !SD_TRACE_WAKE
    {
        /* On the console as a number: 0x10000 | opcode << 8 | SCSI status of the answer */
        const int error = scsi(base, io, prepare);
        const struct SCSICmd *c = io->io_Data;
        if (c && c->scsi_Command) {
            SD_PORT_WRITE(PORT_TRACE, 0x10000 | c->scsi_Command[0] << 8 | c->scsi_Status);
            if (c->scsi_Command[0] == 0x1a)     /* which page, how many bytes */
                SD_PORT_WRITE(PORT_TRACE, 0x20000 | c->scsi_Command[2] << 8 | c->scsi_Command[4]);
        }
        return error;
    }
#else
        return scsi(base, io, prepare);
#endif
    case CMD_UPDATE: case CMD_CLEAR: case TD_MOTOR: case TD_SEEK: case TD_SEEK64:
    case NSCMD_TD_SEEK64: case TD_CHANGENUM: case TD_REMCHANGEINT:
        io->io_Actual = 0;
        return 0;
    case TD_PROTSTATUS:
#ifdef SD_LOOPBACK
        io->io_Actual = 1;
#else
        io->io_Actual = 0;
#endif
        return 0;
    case TD_CHANGESTATE:
        io->io_Actual = unit_capacity(base, (struct IORequest *)io, &sectors) == SD_OK ? 0 : 1;
        return 0;
    case NSCMD_DEVICEQUERY: {
        struct NSDeviceQueryResult *q = io->io_Data;
        io->io_Actual = 0;
        if (!q || io->io_Length < sizeof(*q))
            return IOERR_BADLENGTH;
        q->DevQueryFormat = 0;
        q->SizeAvailable = sizeof(*q);
        q->DeviceType = NSDEVTYPE_TRACKDISK;
        q->DeviceSubType = 0;
        q->SupportedCommands = (uint16 *)commands;
        io->io_Actual = sizeof(*q);
        return 0;
    }
    case TD_GETGEOMETRY: {
        struct DriveGeometry *geometry = io->io_Data;
        io->io_Actual = 0;
        if (!geometry)
            return IOERR_BADADDRESS;
        if (io->io_Length < sizeof(*geometry))
            return IOERR_BADLENGTH;
        result = unit_capacity(base, (struct IORequest *)io, &sectors);
        if (result != SD_OK)
            return exec_error(result);
        geometry->dg_SectorSize = SD_SECTOR;
        geometry->dg_TotalSectors = sectors;
        geometry->dg_Cylinders = sectors;
        geometry->dg_CylSectors = 1;
        geometry->dg_Heads = 1;
        geometry->dg_TrackSectors = 1;
        geometry->dg_BufMemType = MEMF_PUBLIC;
        geometry->dg_DeviceType = DG_DIRECT_ACCESS;
        geometry->dg_Flags = 0;
        geometry->dg_Reserved = 0;
        io->io_Actual = sizeof(*geometry);
        return 0;
    }
    case TD_WRITE64: case TD_FORMAT64: case NSCMD_TD_WRITE64: case NSCMD_TD_FORMAT64:
        write = 1; /* fall through */
    case TD_READ64: case NSCMD_TD_READ64:
        wide = 1;
        break;
    case CMD_WRITE: case TD_FORMAT:
        write = 1; /* fall through */
    case CMD_READ:
        break;
    default:
        io->io_Actual = 0;
        return IOERR_NOCMD;
    }

    /* The 64-bit commands carry the upper half of the offset in io_Actual */
    uint64_t offset = ((uint64_t)(wide ? io->io_Actual : 0) << 32) | io->io_Offset;
    uint32_t count = io->io_Length / SD_SECTOR;
    io->io_Actual = 0;
    if (offset % SD_SECTOR || io->io_Length % SD_SECTOR)
        return IOERR_BADLENGTH;
    if (io->io_Length && !io->io_Data)
        return IOERR_BADADDRESS;
    result = unit_capacity(base, (struct IORequest *)io, &sectors);
    if (result != SD_OK)
        return exec_error(result);
    if (offset / SD_SECTOR > sectors || count > sectors - offset / SD_SECTOR)
        return IOERR_BADLENGTH;
#ifdef SD_LOOPBACK
    if (write)
        return TDERR_WriteProt;
#endif
    if (prepare) return 0;
    uint32_t completed;
    result = media_io(base, unit_disk(base, (struct IORequest *)io), unit_first(base, (struct IORequest *)io) | (uint32_t)(offset / SD_SECTOR), io->io_Data, count, write, &completed);
    io->io_Actual = completed * SD_SECTOR;
    if (!write)
        hide_last_disk(base, (struct IORequest *)io, (uint32_t)(offset / SD_SECTOR), io->io_Data, completed);
    return exec_error(result);
}

#ifndef SD_LOOPBACK
static int deferred(uint16_t command)
{
    switch (command) {
    case CMD_READ: case CMD_WRITE: case TD_FORMAT:
    case TD_READ64: case TD_WRITE64: case TD_FORMAT64:
    case NSCMD_TD_READ64: case NSCMD_TD_WRITE64: case NSCMD_TD_FORMAT64:
    case CMD_UPDATE: case CMD_CLEAR: case TD_MOTOR: case TD_SEEK:
    case TD_SEEK64: case NSCMD_TD_SEEK64: case HD_SCSICMD:
        return 1;
    default: return 0;
    }
}

static int pin(struct sd_base *b, struct sd_work *w, APTR address, uint32_t size)
{
#if SD_NO_PIN        /* measurement only: what LockMem/UnlockMem cost per request */
    (void)b; (void)w; (void)address; (void)size; return 1;
#endif
    if (!size) return 1;
    if (!address || (uintptr_t)address > UINTPTR_MAX - (size - 1)) return 0;
    /* memory which LockMem refuses is used unpinned, as in 1.3 (bench: the SCSICmd of the very first
     * request of the mounter is refused). Ceiling: with a swap partition on this card such a page could be paged
     * out under the unit task; then refuse the request here or bounce it. */
#if SD_TRACE_WAKE
    const unsigned attempt = w->trace_attempts++;
#endif
    if (!b->exec->LockMem(SELF(b->exec) address, size)) {
#if SD_TRACE_WAKE
        w->trace_refused |= 1u << attempt;
#endif
        return 1;
    }
    w->pins[w->pin_count].address = address;
    w->pins[w->pin_count++].size = size;
    return 1;
}

static void finish_work(struct sd_base *b, struct sd_work *w)
{
    struct IOStdReq *io = w->request;
    io->io_Actual = w->io.io_Actual;
    io->io_Error = w->io.io_Error;
    if (io->io_Command == HD_SCSICMD && w->io.io_Data == &w->scsi) {
        struct SCSICmd *c = io->io_Data;
        c->scsi_Actual = w->scsi.scsi_Actual;
        c->scsi_CmdActual = w->scsi.scsi_CmdActual;
        c->scsi_Status = w->scsi.scsi_Status;
        c->scsi_SenseActual = w->scsi.scsi_SenseActual;
    }
    /* Unlock and reply only in task context, and never under the queue lock. */
    while (w->pin_count) {
        --w->pin_count;
#if SD_TRACE_WAKE
        if (b->trace_active && b->trace_work == w)
            wake_trace(5, wake_sp(), (uint32_t)(uintptr_t)w->pins[w->pin_count].address, w->pins[w->pin_count].size);
#endif
        b->exec->UnlockMem(SELF(b->exec) w->pins[w->pin_count].address, w->pins[w->pin_count].size);
#if SD_TRACE_WAKE
        if (b->trace_active && b->trace_work == w) wake_trace(6, wake_sp(), w->pin_count, 0);
#endif
    }
    b->exec->ObtainSemaphore(SELF(b->exec) &b->lock);
    w->state = 0;
    b->exec->ReleaseSemaphore(SELF(b->exec) &b->lock);
}

static int enqueue(struct sd_base *b, struct IOStdReq *io)
{
    struct ExecIFace *exec = b->exec;
    struct sd_work *w = 0;
    exec->ObtainSemaphore(SELF(exec) &b->lock);
    for (unsigned i = 0; i < SD_REQUESTS; ++i)
        if (!b->work[i].state) { w = &b->work[i]; w->state = 1; break; }
    exec->ReleaseSemaphore(SELF(exec) &b->lock);
    if (!w) { io->io_Actual = 0; io->io_Error = TDERR_NotSpecified; return 0; }
    w->request = io;
    w->pin_count = 0;
#if SD_TRACE_WAKE
    w->trace_attempts = w->trace_refused = 0;
#endif
    exec->CopyMem(SELF(exec) io, &w->io, sizeof(w->io));
    uint32_t high = io->io_Actual;
    int error = IOERR_BADADDRESS;
    if (!pin(b, w, io, sizeof(*io))) goto failed;
    if (io->io_Command == HD_SCSICMD && io->io_Data) {
        struct SCSICmd *c = io->io_Data;
        if (!pin(b, w, c, sizeof(*c))) goto failed;
        exec->CopyMem(SELF(exec) c, &w->scsi, sizeof(w->scsi));
        w->io.io_Data = &w->scsi;
        w->scsi.scsi_Actual = w->scsi.scsi_CmdActual = w->scsi.scsi_Status = w->scsi.scsi_SenseActual = 0;
        if (c->scsi_Command && c->scsi_CmdLength) {
            if (!pin(b, w, c->scsi_Command, c->scsi_CmdLength)) goto failed;
            unsigned n = c->scsi_CmdLength < sizeof(w->cdb) ? c->scsi_CmdLength : sizeof(w->cdb);
            exec->CopyMem(SELF(exec) c->scsi_Command, w->cdb, n);
            w->scsi.scsi_Command = w->cdb;
        }
        if ((c->scsi_Flags & SCSIF_AUTOSENSE) && c->scsi_SenseData &&
            !pin(b, w, c->scsi_SenseData, c->scsi_SenseLength < 18 ? c->scsi_SenseLength : 18)) goto failed;
    }
    error = dispatch(b, &w->io, 1);
    if (error) goto failed;
    error = IOERR_BADADDRESS;
    if (io->io_Command == HD_SCSICMD) {
        if (w->scsi.scsi_Data && !pin(b, w, w->scsi.scsi_Data, w->scsi.scsi_Length)) goto failed;
    } else if (io->io_Command == CMD_READ || io->io_Command == CMD_WRITE || io->io_Command == TD_FORMAT ||
               io->io_Command == TD_READ64 || io->io_Command == TD_WRITE64 || io->io_Command == TD_FORMAT64 ||
               io->io_Command == NSCMD_TD_READ64 || io->io_Command == NSCMD_TD_WRITE64 || io->io_Command == NSCMD_TD_FORMAT64) {
        if (!pin(b, w, io->io_Data, io->io_Length)) goto failed;
    }
    w->io.io_Actual = high; /* TD64 input survives validation and queueing. */
    io->io_Error = 0;
    io->io_Flags &= ~IOF_QUICK;
    io->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    w->message.mn_Node.ln_Type = NT_MESSAGE;
    exec->ObtainSemaphore(SELF(exec) &b->lock);
    w->state = 2;
    exec->AddTail(SELF(exec) &b->port.mp_MsgList, &w->message.mn_Node);
    exec->ReleaseSemaphore(SELF(exec) &b->lock);
    exec->Signal(SELF(exec) b->worker, b->wake_mask);
    return 1;
failed:
    w->io.io_Actual = 0;
    w->io.io_Error = error;
    finish_work(b, w);
    return 0;
}

/* One dequeue/active transition arbitrates AbortIO; the active request keeps
 * ownership through every batch. Cancellation has its own task-cleanup queue. */
static int service_one(struct sd_base *b)
{
    struct ExecIFace *exec = b->exec;
    exec->ObtainSemaphore(SELF(exec) &b->lock);
    struct sd_work *w = (struct sd_work *)exec->RemHead(SELF(exec) &b->cancelled);
    int cancelled = w != 0;
    if (!w) w = (struct sd_work *)exec->RemHead(SELF(exec) &b->port.mp_MsgList);
    if (w) w->state = 3;
    exec->ReleaseSemaphore(SELF(exec) &b->lock);
    if (!w) return 0;
    struct IOStdReq *io = w->request;
    SD_MARK(2);
#if SD_TRACE_WAKE
    b->trace_work = w;
#endif
    if (cancelled) {
        w->io.io_Actual = 0;
        w->io.io_Error = IOERR_ABORTED;
        if (w->io.io_Command == HD_SCSICMD) w->scsi.scsi_Actual = 0;
    } else w->io.io_Error = dispatch(b, &w->io, 0);
#if SD_TRACE_WAKE
    if (b->trace_active) wake_trace(4, wake_sp(), (uint32_t)(uintptr_t)w, (uint32_t)w->io.io_Error);
#endif
    finish_work(b, w);
#if SD_TRACE_WAKE
    if (b->trace_active) wake_trace(7, wake_sp(), (uint32_t)(uintptr_t)w, w->pin_count);
    b->trace_active = 0;
    b->trace_work = 0;
#endif
    SD_MARK(3);
    exec->ReplyMsg(SELF(exec) &io->io_Message);
    SD_MARK(4);
    return 1;
}

static void unit_task(struct sd_base *b)
{
    struct ExecIFace *exec = b->exec;
    int bit = exec->AllocSignal(SELF(exec) -1);
    if (bit >= 0) {
        b->worker = exec->FindTask(SELF(exec) 0);
#if SD_TRACE_WAKE
        wake_trace(9, wake_sp(), sizeof(*b), sizeof(b->work));
#endif
        b->wake_mask = 1u << bit;
        b->next_id = 1;
        for (unsigned i = 0; i < SD_REQUESTS; ++i) b->work[i].state = 0;
        /* Embedded port, manually signalled under the same queue protocol as Wi-Fi.
         * No PutMsg/GetMsg or additional Exec allocation APIs are needed. */
        b->port.mp_Node.ln_Type = NT_MSGPORT;
        b->port.mp_Flags = PA_SIGNAL;
        b->port.mp_SigBit = bit;
        b->port.mp_SigTask = b->worker;
        exec->NewList(SELF(exec) &b->port.mp_MsgList);
        exec->NewList(SELF(exec) &b->cancelled);
        b->ports.is_Node.ln_Type = b->vblank.is_Node.ln_Type = NT_INTERRUPT;
        b->ports.is_Node.ln_Pri = b->vblank.is_Node.ln_Pri = 0;
        b->ports.is_Node.ln_Name = b->vblank.is_Node.ln_Name = (STRPTR)DEVICE_NAME;
        b->ports.is_Data = b->vblank.is_Data = b;
        b->ports.is_Code = (VOID (*)())(APTR)ports_interrupt;
        b->vblank.is_Code = (VOID (*)())(APTR)vblank_interrupt;
        SD_PORT_WRITE(PORT_IRQ, 0);
        /* AddIntServer has no failure result (same SDK API as Wi-Fi). All fallible
         * setup precedes registration; after it, task/servers stay resident. */
        exec->AddIntServer(SELF(exec) INTB_PORTS, &b->ports);
        exec->AddIntServer(SELF(exec) INTB_VERTB, &b->vblank);
        b->async = 1;
    }
    int ready = b->async;
    exec->Signal(SELF(exec) b->opener, b->startup_signal);
    if (!ready) return; /* No base access after publishing failed startup. */
    for (;;) {
        while (service_one(b)) ;
        exec->Wait(SELF(exec) b->wake_mask);
    }
}
#endif

/* Puts `with` in place of the registered request `req` (0 forgets it); with == req registers it once.
 * Says whether req was registered before. */
static int change_slot(struct sd_base *base, struct IORequest *req, struct IORequest *with)
{
    int found = 0, spare = -1;
    base->exec->ObtainSemaphore(SELF(base->exec) &base->lock);
    for (int i = 0; i < 4; ++i) {
        if (base->change[i] == req) {
            base->change[i] = with;
            found = 1;
        } else if (!base->change[i] && spare < 0)
            spare = i;
    }
    if (!found && with && spare >= 0)
        base->change[spare] = with;
    base->exec->ReleaseSemaphore(SELF(base->exec) &base->lock);
    return found;
}

static void begin_io(struct DeviceManagerInterface *self, struct IORequest *req)
{
    struct sd_base *base = (struct sd_base *)self->Data.LibBase;
    struct IOStdReq *io = (struct IOStdReq *)req;
#if !defined(SD_LOOPBACK) && SD_TRACE_REQUESTS && !SD_TRACE_WAKE
    /* Four words without a port, five with one. See tests/sd-driver/README.md. */
    struct MsgPort *port = req->io_Message.mn_ReplyPort;
    /* SD_TRACE_REQUESTS=2: without the everyday requests, which would use up the lines of the console */
    if (SD_TRACE_REQUESTS == 2 && (req->io_Command == CMD_READ || req->io_Command == CMD_WRITE ||
        req->io_Command == CMD_UPDATE || req->io_Command == TD_MOTOR ||   /* the file system: after every write */
        req->io_Command == TD_READ64 || req->io_Command == TD_WRITE64 ||
        req->io_Command == NSCMD_TD_READ64 || req->io_Command == NSCMD_TD_WRITE64))
        goto traced;
    SD_PORT_WRITE(PORT_TRACE, 0x53445200 | (port ? port->mp_Flags : 0)); /* SDR + flags */
    SD_PORT_WRITE(PORT_TRACE, (uint32_t)(uintptr_t)req);
    SD_PORT_WRITE(PORT_TRACE, (uint32_t)req->io_Command << 16 |
                  (uint32_t)req->io_Flags << 8 | req->io_Message.mn_Node.ln_Type);
    SD_PORT_WRITE(PORT_TRACE, (uint32_t)(uintptr_t)port);
    if (port)
        SD_PORT_WRITE(PORT_TRACE, (uint32_t)(uintptr_t)port->mp_SigTask);
traced:;
#endif
    if (req->io_Unit != &base->unit && req->io_Unit != &base->boot_unit && unit_slice(base, req) < 0) {
        io->io_Actual = 0;
        req->io_Error = IOERR_OPENFAIL;
    } else if (req->io_Command == TD_ADDCHANGEINT) {
        /* Stays with the device, unanswered, until TD_REMCHANGEINT or AbortIO. */
        change_slot(base, req, req);
        req->io_Flags &= ~IOF_QUICK;
        req->io_Error = 0;
        return;
    } else {
        if (req->io_Command == TD_REMCHANGEINT)     /* the same request as the one registered */
            change_slot(base, req, 0);
#ifndef SD_LOOPBACK
        if (base->async) {
            if (deferred(io->io_Command)) {
                SD_MARK(1);
                if (enqueue(base, io)) { SD_MARK(5); return; }
            } else req->io_Error = dispatch(base, io, 0);
        } else
#endif
        {
            /* One request at a time in the unchanged synchronous path. */
            base->exec->ObtainSemaphore(SELF(base->exec) &base->lock);
            req->io_Error = dispatch(base, io, 0);
            base->exec->ReleaseSemaphore(SELF(base->exec) &base->lock);
        }
    }
    if (!(req->io_Flags & IOF_QUICK))
        base->exec->ReplyMsg(SELF(base->exec) &req->io_Message);
}

/* Active transfers cannot be aborted; queued requests are cleaned up by the unit task. */
static void abort_io(struct DeviceManagerInterface *self, struct IORequest *io)
{
    struct sd_base *base = (struct sd_base *)self->Data.LibBase;
#ifndef SD_LOOPBACK
    if (base->async) {
        base->exec->ObtainSemaphore(SELF(base->exec) &base->lock);
        for (unsigned i = 0; i < SD_REQUESTS; ++i) {
            struct sd_work *w = &base->work[i];
            if (w->state == 2 && w->request == (struct IOStdReq *)io) {
                base->exec->Remove(SELF(base->exec) &w->message.mn_Node);
                w->state = 4;
                base->exec->AddTail(SELF(base->exec) &base->cancelled, &w->message.mn_Node);
                break;
            }
        }
        base->exec->ReleaseSemaphore(SELF(base->exec) &base->lock);
        base->exec->Signal(SELF(base->exec) base->worker, base->wake_mask);
    }
#endif
    if (!change_slot(base, io, 0))
        return;
    io->io_Error = IOERR_ABORTED;
    base->exec->ReplyMsg(SELF(base->exec) &io->io_Message);
}

static const APTR vectors[] = {
    (APTR)obtain, (APTR)release, 0, 0, (APTR)open_unit, (APTR)close_unit,
    (APTR)expunge, 0, (APTR)begin_io, (APTR)abort_io, (APTR)-1
};
static const struct TagItem manager[] = {
    { MIT_Name, (uintptr_t)"__device" }, { MIT_VectorTable, (uintptr_t)vectors },
    { MIT_Version, 1 }, { TAG_END, 0 }
};
static const struct TagItem * const interfaces[] = { manager, 0 };
static const struct TagItem create[] = {
    { CLT_DataSize, sizeof(struct sd_base) }, { CLT_Interfaces, (uintptr_t)interfaces },
    { CLT_InitFunc, (uintptr_t)init }, { TAG_END, 0 }
};
const struct Resident resident = {
    RTC_MATCHWORD, (struct Resident *)&resident, (APTR)(&resident + 1),
    /* RTF_COLDSTART, priority 10: as a module of the OS4 Kickstart the device
     * has to be there before diskboot looks for partitions. */
    RTF_NATIVE | RTF_AUTOINIT | RTF_COLDSTART, 1, NT_DEVICE, 10, (STRPTR)DEVICE_NAME,
    (STRPTR)DEVICE_NAME " 1.7", (APTR)create
};

int _start(void) { return 20; } /* Accidental execution from Shell. */
