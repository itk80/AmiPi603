/* SPDX-License-Identifier: MPL-2.0 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>

static uint32_t port_read(unsigned reg);
static void port_write(unsigned reg, uint32_t value);
#define SD_PORT_READ(reg) port_read(reg)
#define SD_PORT_WRITE(reg, value) port_write(reg, value)
#define _start sd_device_start
#ifndef DRIVER_C
#define DRIVER_C "../../drivers/sd/os4_device.c"
#endif
#include DRIVER_C
#undef _start

_Static_assert(PORT_CAPS * 4 == 0x24 && PORT_REQUEST_ID * 4 == 0x28 && PORT_STATE * 4 == 0x2c &&
    PORT_DONE_ID * 4 == 0x30 && PORT_RESULT * 4 == 0x34 && PORT_IRQ * 4 == 0x38 &&
    PORT_RETIRE * 4 == 0x3c && PORT_EPOCH * 4 == 0x40 && PORT_WAIT * 4 == 0x44, "fixed async register ABI");
_Static_assert(STATE_IDLE == 0 && STATE_PREPARING == 1 && STATE_QUEUED == 2 && STATE_RUNNING == 3 &&
    STATE_DONE == 4 && STATE_COLLECTED == 5 && STATE_CLOSED == 6 && ASYNC_READ == 0x101 &&
    ASYNC_WRITE == 0x102 && ASYNC_COLLECT == 0x103 && PORT_ACCEPTED == 8 && PORT_BUSY == 9, "fixed async values");

static struct sd_base base;
static struct DeviceManagerInterface manager_if;
static uint32_t regs[19], trace_words[512];
static uint32_t boot_capacity;                  /* PORT_BOOT */
static uint32_t further, further_sectors[SD_SLICES]; /* PORT_SLICES, PORT_SLICE0.. */
static const uint8_t *media;                    /* what a read returns, NULL: the pattern */
static uint32_t expected_disk;                  /* bits 16-31 of the read and write commands */
static uint32_t port_max, retry_at, touched;     /* PORT_MAX; one PORT_RETRY at buffer + retry_at */
static unsigned trace_count, batches, fail_batch, replies, obtains, releases;
static uint32_t failure, capacity, first_lba, expected_command;
static uint8_t *transfer_data;
static size_t transfer_bytes, transfer_done;
static struct Message *expected_reply;
static unsigned checks;
static struct Message *reply_order[SD_REQUESTS + 2];
static unsigned reply_count;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); \
} } while (0)

static int capability, timing, drop_irq, submit_retries, collect_retries, reject_status;
static unsigned wait_reads;
static unsigned waits, retires, submits, collects, pins, unpins, locks_attempted;
static int fail_lock, setup_failure, signal_allocations, servers, deleted;
static struct Task caller_task, worker_task, *current_task = &caller_task;
static jmp_buf startup_jump;
static int starting, completion_delay;
static unsigned fail_lock_mask;
static void (*lock_hook)(void);
static void (*wait_hook)(void);
static void complete_batch(void);
static void irq(void);
static void pump(void);
static int suite_async;
static uint8_t bounce[256 * SD_SECTOR];
static uint32_t frozen_id, frozen_count;
static struct { APTR address; ULONG size; } pinned[SD_REQUESTS * 5];

static uintptr_t refused_begin, refused_end;
static int known_chip, refuse_on_collect, fail_alloc;
static unsigned bounce_copies, bounce_bytes, refusal_count, allocations, frees;

static uint8_t *port_buffer(void)
{
    if (regs[PORT_BUFFER] == (uint32_t)(uintptr_t)base.bounce) return base.bounce;
    CHECK(regs[PORT_BUFFER] == (uint32_t)(uintptr_t)(transfer_data + transfer_done));
    return transfer_data + transfer_done;
}
static int refused(uint8_t *buffer, size_t bytes, int collecting)
{
    uintptr_t first=(uintptr_t)buffer, last=first+bytes;
    if (buffer==base.bounce || (refuse_on_collect && !collecting)) return 0;
    if (first < refused_end && last > refused_begin) {
        uintptr_t fault=first>refused_begin ? first : refused_begin;
        regs[PORT_FAULT]=(uint32_t)fault;
        regs[PORT_COMMAND]=PORT_RETRY; refusal_count++;
        return 1;
    }
    return 0;
}

static uint32_t port_read(unsigned reg)
{
    if (reg == PORT_SLICES) return further;
    if (reg >= PORT_SLICE0 && reg < PORT_SLICE0 + SD_SLICES) return further_sectors[reg - PORT_SLICE0];
    CHECK(reg < 19);
    if (reg == PORT_BOOT) return boot_capacity;
    if (reg == PORT_WAIT) {
        CHECK(base.waiting && (SD_WAIT_ALL || (expected_command == 1 && regs[PORT_COUNT] <= 8)));
        wait_reads++; reg = PORT_STATE;
    }   /* only for an accepted request, then as STATE */
    if (reg == PORT_CAPS) return capability;
    if (reg == PORT_CAPACITY) return capacity;
    if (reg == PORT_MAX) return port_max;
    if (reg == PORT_ID) return PORT_MAGIC;
    if (reg == PORT_STATE && (timing == 2 || timing == 3) && regs[reg] == STATE_RUNNING) {
        uint32_t previous = regs[reg]; complete_batch();
        if (timing == 3) return previous; /* completion after the final state sample */
    }
    return regs[reg];
}

static void port_write(unsigned reg, uint32_t value)
{
    CHECK(reg < 17);
    if (reg == PORT_IRQ) {
        regs[reg] = (regs[reg] & 2) | (value & 1);
        if ((regs[reg] & 3) == 3 && !drop_irq) irq();
        return;
    }
    if (reg == PORT_RETIRE) {
        CHECK((value & 0x7fffffffu) == regs[PORT_DONE_ID]);
        CHECK(regs[PORT_STATE] == STATE_DONE || regs[PORT_STATE] == STATE_COLLECTED);
        if (expected_command == 1 && regs[PORT_RESULT] == PORT_OK)
            CHECK(regs[PORT_STATE] == STATE_COLLECTED || (value & 0x80000000u));
        regs[PORT_STATE] = STATE_IDLE; regs[PORT_IRQ] &= 1;
        ++retires;
        return;
    }
    if (reg == PORT_TRACE) {
        CHECK(trace_count < sizeof(trace_words) / sizeof(*trace_words));
        trace_words[trace_count++] = value;
        return;
    }
    regs[reg] = value;
    if (reg != PORT_COMMAND) return;
    CHECK(base.lock.held == !base.async);
    if (value == ASYNC_COLLECT) {
        ++collects;
        CHECK(regs[PORT_STATE] == STATE_DONE && regs[PORT_RESULT] == PORT_OK);
        if (collect_retries) {
            --collect_retries; regs[PORT_COMMAND] = PORT_RETRY;
            regs[PORT_FAULT] = regs[PORT_BUFFER] + 17;
            return;
        }
        size_t bytes = regs[PORT_COUNT] * SD_SECTOR;
        uint8_t *buffer = port_buffer();
        if (refused(buffer, bytes, 1)) return;
        for (size_t i = 0; i < bytes; ++i)
            buffer[i] = bounce[i];
        transfer_done += bytes;
        regs[PORT_STATE] = STATE_COLLECTED; regs[PORT_COMMAND] = PORT_OK;
        return;
    }
    CHECK(value == (expected_disk << 16 | (expected_command + (base.async ? 0x100u : 0u))));
    if (base.async) {
        CHECK(regs[PORT_STATE] == STATE_IDLE);
        CHECK(regs[PORT_REQUEST_ID] != 0 && regs[PORT_REQUEST_ID] <= 0x7fffffffu);
        ++submits;
        if (reject_status >= 0) { regs[PORT_COMMAND] = reject_status; return; }
        if (submit_retries) {
            --submit_retries; regs[PORT_COMMAND] = PORT_RETRY;
            regs[PORT_FAULT] = regs[PORT_BUFFER] + 17;
            return;
        }
    }
    CHECK(regs[PORT_LBA] == first_lba + transfer_done / SD_SECTOR);
    CHECK(regs[PORT_COUNT] > 0 && regs[PORT_COUNT] <= (port_max >= PORT_BATCH && port_max <= 256 ? port_max : PORT_BATCH));
    if (retry_at) {     /* missing page translation: the driver must touch it and retry */
        regs[PORT_FAULT] = regs[PORT_BUFFER] + retry_at; touched = retry_at; retry_at = 0;
        regs[PORT_COMMAND] = PORT_RETRY;
        return;
    }
    size_t bytes = regs[PORT_COUNT] * SD_SECTOR;
    CHECK(transfer_done + bytes <= transfer_bytes);
    uint8_t *buffer = port_buffer();
    if (refused(buffer, bytes, 0)) return;
    ++batches;
    if (base.async) {
        frozen_id = regs[PORT_REQUEST_ID]; frozen_count = regs[PORT_COUNT];
        if (expected_command == 2) memcpy(bounce, buffer, bytes);
        regs[PORT_STATE] = STATE_RUNNING;
        regs[PORT_COMMAND] = PORT_ACCEPTED;
        if (timing == 0) complete_batch();
        return;
    }
    if (batches == fail_batch) {
        regs[PORT_COMMAND] = failure;
        return;
    }
    for (size_t i = 0; i < bytes; ++i) {
        uint8_t pattern = (uint8_t)(first_lba + transfer_done + i);
        if (expected_command == 1) buffer[i] = media ? media[transfer_done + i] : pattern;
        else CHECK(buffer[i] == pattern);
    }
    transfer_done += bytes;
    regs[PORT_COMMAND] = PORT_OK;
}

static void irq(void)
{
    CHECK(ports_interrupt(NULL, NULL, &base) == 0);
}

static void complete_batch(void)
{
    CHECK(regs[PORT_STATE] == STATE_RUNNING);
    size_t bytes = frozen_count * SD_SECTOR;
    regs[PORT_RESULT] = batches == fail_batch ? failure : PORT_OK;
    if (regs[PORT_RESULT] == PORT_OK && expected_command == 2) {
        for (size_t i = 0; i < bytes; ++i)
            CHECK(bounce[i] == (uint8_t)(first_lba + transfer_done + i));
        transfer_done += bytes;
    } else if (regs[PORT_RESULT] == PORT_OK) {
        for (size_t i = 0; i < bytes; ++i) bounce[i] = media ? media[transfer_done + i] : (uint8_t)(first_lba + transfer_done + i);
    }
    regs[PORT_DONE_ID] = frozen_id;
    regs[PORT_STATE] = STATE_DONE;
    regs[PORT_IRQ] |= 2;
    if (!drop_irq) irq();
}

static void sem_init(struct ExecIFace *self, struct SignalSemaphore *sem)
{ (void)self; sem->held = 0; }
static void sem_obtain(struct ExecIFace *self, struct SignalSemaphore *sem)
{ (void)self; CHECK(!sem->held); sem->held = 1; ++obtains; }
static void sem_release(struct ExecIFace *self, struct SignalSemaphore *sem)
{ (void)self; CHECK(sem->held == 1); sem->held = 0; ++releases; }
static void reply_msg(struct ExecIFace *self, struct Message *msg)
{
    (void)self;
    if (reply_count) { CHECK(replies < reply_count); CHECK(msg == reply_order[replies]); }
    else { CHECK(msg == expected_reply); CHECK(replies == 0); }
    CHECK(!base.lock.held);
    CHECK(msg->mn_Node.ln_Type != NT_REPLYMSG);
    for (unsigned i = 0; i < pins; ++i) CHECK(pinned[i].address != msg);
    ++replies;
    msg->mn_Node.ln_Type = NT_REPLYMSG;
}
static void remove_node(struct ExecIFace *self, struct Node *node)
{
    (void)self;
    if (node->ln_Pred) node->ln_Pred->ln_Succ = node->ln_Succ;
    if (node->ln_Succ) node->ln_Succ->ln_Pred = node->ln_Pred;
}
static void delete_library(struct ExecIFace *self, struct Library *lib)
{ (void)self; (void)lib; ++deleted; }
static int alloc_signal(struct ExecIFace *self, int bit)
{
    (void)self; CHECK(bit == -1);
    ++signal_allocations;
    return setup_failure == signal_allocations ? -1 : 7;
}
static void free_signal(struct ExecIFace *self, int bit)
{ (void)self; CHECK(bit == 7); }
static struct Task *find_task(struct ExecIFace *self, STRPTR name)
{ (void)self; CHECK(!name); return current_task; }
static void signal_task(struct ExecIFace *self, struct Task *task, ULONG mask)
{ (void)self; CHECK(task); task->signals |= mask; }
static ULONG wait_signal(struct ExecIFace *self, ULONG mask)
{
    (void)self;
    CHECK(!base.lock.held);
    if (starting && current_task == &worker_task && !(current_task->signals & mask)) longjmp(startup_jump, 1);
    if (!(current_task->signals & mask)) {
        ++waits;
        if (wait_hook) { void (*hook)(void) = wait_hook; wait_hook = NULL; hook(); }
        if (regs[PORT_STATE] == STATE_RUNNING) {
            if (completion_delay) --completion_delay;
            else complete_batch();
        }
        if (!(current_task->signals & mask)) CHECK(vblank_interrupt(NULL, NULL, &base) == 0);
    }
    CHECK(current_task->signals & mask);
    ULONG result = current_task->signals & mask;
    current_task->signals &= ~mask;
    return result;
}
static struct Task *create_task(struct ExecIFace *self, STRPTR name, int priority,
                                void (*entry)(struct sd_base *), ULONG stack, struct TagItem *tags)
{
    (void)self; CHECK(!strcmp(name, DEVICE_NAME)); CHECK(priority == 5 && stack == 16384);
    CHECK(tags[0].ti_Tag == AT_Param1 && tags[0].ti_Data == (uintptr_t)&base);
    if (setup_failure == 3) return NULL;
    current_task = &worker_task;
    starting = 1;
    if (!setjmp(startup_jump)) entry(&base);
    starting = 0;
    current_task = &caller_task;
    return &worker_task;
}
static void add_server(struct ExecIFace *self, int number, struct Interrupt *server)
{
    (void)self; CHECK(number == INTB_PORTS || number == INTB_VERTB);
    CHECK(server->is_Node.ln_Type == NT_INTERRUPT && server->is_Data == &base);
    ++servers;
}
static void new_list(struct ExecIFace *self, struct List *list)
{
    (void)self;
    list->lh_Head = (struct Node *)&list->lh_Tail;
    list->lh_Tail = NULL;
    list->lh_TailPred = (struct Node *)&list->lh_Head;
}
static void add_tail(struct ExecIFace *self, struct List *list, struct Node *node)
{
    (void)self; CHECK(base.lock.held);
    node->ln_Succ = (struct Node *)&list->lh_Tail; node->ln_Pred = list->lh_TailPred;
    list->lh_TailPred->ln_Succ = node; list->lh_TailPred = node;
}
static struct Node *rem_head(struct ExecIFace *self, struct List *list)
{
    struct Node *node = list->lh_Head;
    if (!node->ln_Succ) return NULL;
    remove_node(self, node);
    return node;
}
static void copy_mem(struct ExecIFace *self, const void *from, void *to, ULONG size)
{
    (void)self;
    if (from==base.bounce || to==base.bounce) {
        CHECK(size<=base.bounce_sectors*SD_SECTOR);
        CHECK(base.async ? current_task==&worker_task : base.lock.held);
        bounce_copies++; bounce_bytes+=size;
    }
    memcpy(to, from, size);
}
static ULONG type_of_mem(struct ExecIFace *self, const void *address)
{
    (void)self;
    uintptr_t a=(uintptr_t)address;
    return known_chip && a>=refused_begin && a<refused_end ? MEMF_CHIP : MEMF_SHARED;
}
static APTR alloc_vec(struct ExecIFace *self, uint32 size, const struct TagItem *tags)
{
    (void)self;
    CHECK(tags[0].ti_Tag==AVT_Type && tags[0].ti_Data==MEMF_SHARED);
    CHECK(tags[1].ti_Tag==AVT_Alignment && tags[1].ti_Data==4096);
    CHECK(tags[2].ti_Tag==AVT_Lock && tags[2].ti_Data==1);
    CHECK(size>=PORT_BATCH*SD_SECTOR && size<=256*SD_SECTOR);
    if (fail_alloc) return NULL;
    void *p=NULL; CHECK(!posix_memalign(&p,4096,size)); allocations++;
    return p;
}
static void free_vec(struct ExecIFace *self, APTR p)
{ (void)self; CHECK(p); frees++; free(p); }
static BOOL lock_mem(struct ExecIFace *self, APTR address, ULONG size)
{
    (void)self; CHECK(current_task == &caller_task && !base.lock.held);
    if (lock_hook) { void (*hook)(void) = lock_hook; lock_hook = NULL; hook(); }
    ++locks_attempted;
    if ((fail_lock && locks_attempted == (unsigned)fail_lock) || (fail_lock_mask & (1u << (locks_attempted - 1)))) return 0;
    CHECK(pins < sizeof(pinned) / sizeof(*pinned));
    pinned[pins].address = address; pinned[pins].size = size; ++pins;
    return 1;
}
static void unlock_mem(struct ExecIFace *self, APTR address, ULONG size)
{
    (void)self; CHECK(!base.lock.held);
    unsigned i;
    for (i = 0; i < pins; ++i) if (pinned[i].address == address && pinned[i].size == size) break;
    CHECK(i < pins); pinned[i].address = NULL; ++unpins;
}
static struct ExecIFace exec_if = {
    .InitSemaphore = sem_init, .ObtainSemaphore = sem_obtain, .ReleaseSemaphore = sem_release,
    .ReplyMsg = reply_msg, .Remove = remove_node, .DeleteLibrary = delete_library,
    .AllocSignal = alloc_signal, .FreeSignal = free_signal, .FindTask = find_task,
    .CreateTask = create_task, .Wait = wait_signal, .Signal = signal_task, .AddIntServer = add_server,
    .NewList = new_list, .AddTail = add_tail, .RemHead = rem_head, .CopyMem = copy_mem,
    .LockMem = lock_mem, .UnlockMem = unlock_mem,
    .TypeOfMem = type_of_mem, .AllocVecTagList = alloc_vec, .FreeVec = free_vec
};

static void pump(void)
{
    current_task = &worker_task;
    while (service_one(&base)) ;
    current_task = &caller_task;
}

static void reset(void)
{
    CHECK(!base.lock.held);
    CHECK(pins == unpins);
    pins = unpins = locks_attempted = 0; fail_lock = 0; fail_lock_mask = 0; reply_count = 0;
    wait_reads = waits = retires = submits = collects = 0;
    reject_status = -1;
    timing = 1; drop_irq = submit_retries = collect_retries = 0;
    wait_hook = lock_hook = NULL; completion_delay = 0;
    caller_task.signals = worker_task.signals = 0;
    memset(regs, 0, sizeof(regs));
    trace_count = batches = fail_batch = replies = obtains = releases = 0;
    refused_begin = refused_end = 0; known_chip = refuse_on_collect = 0;
    bounce_copies = bounce_bytes = refusal_count = 0;
    port_max = retry_at = touched = 0; regs[PORT_FAULT] = 0;
    capacity = 0x01000000; /* 8 GiB; no disk-sized host allocation */
    failure = PORT_IO;
    transfer_data = NULL;
    transfer_bytes = transfer_done = 0;
}

static void request(struct IOStdReq *io, uint16_t command, int quick)
{
    memset(io, 0, sizeof(*io));
    io->io_Unit = &base.unit;
    io->io_Command = command;
    io->io_Flags = quick ? IOF_QUICK : 0;
    io->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    io->io_Actual = 0xdeadbeef;
}

static void run(struct IOStdReq *io, int error)
{
    replies = 0;
    expected_reply = &io->io_Message;
    unsigned quick = io->io_Flags & IOF_QUICK;
#if SD_TRACE_REQUESTS
    unsigned start = trace_count;
    uint32_t packed = (uint32_t)io->io_Command << 16 | (uint32_t)io->io_Flags << 8 |
                      io->io_Message.mn_Node.ln_Type;
    struct MsgPort *port = io->io_Message.mn_ReplyPort;
#endif
    begin_io(&manager_if, (struct IORequest *)io);
#if SD_TRACE_REQUESTS
    CHECK(trace_count == start + (port ? 5u : 4u));
    CHECK(trace_words[start] == (0x53445200u | (port ? port->mp_Flags : 0u)));
    CHECK(trace_words[start + 1] == (uint32_t)(uintptr_t)io);
    CHECK(trace_words[start + 2] == packed);
    CHECK(trace_words[start + 3] == (uint32_t)(uintptr_t)port);
    if (port) CHECK(trace_words[start + 4] == (uint32_t)(uintptr_t)port->mp_SigTask);
#endif
    if (base.async && base.port.mp_MsgList.lh_Head->ln_Succ) pump();
    CHECK(io->io_Error == error);
    CHECK(replies == ((io->io_Flags & IOF_QUICK) ? 0u : 1u));
    if (!base.async) CHECK((io->io_Flags & IOF_QUICK) == quick);
    CHECK(pins == unpins);
    CHECK(obtains == releases);
    CHECK(!base.lock.held);
}

static void transfer(uint8_t *data, size_t bytes, uint32_t lba, int write)
{
    transfer_data = data;
    transfer_bytes = bytes;
    transfer_done = 0;
    first_lba = lba;
    expected_command = write ? 2 : 1;
    expected_disk = 0;
    memset(data, 0xa5, bytes);
    if (write)
        for (size_t i = 0; i < bytes; ++i) data[i] = (uint8_t)(lba + i);
}

static void check_read(size_t completed)
{
    for (size_t i = 0; i < transfer_bytes; ++i)
        CHECK(transfer_data[i] == (i < completed ? (uint8_t)(first_lba + i) : 0xa5));
}

static void test_bounce(void)
{
    const unsigned sectors[]={1,128,385};
    const unsigned offsets[]={0,17,4095};
    const unsigned room=400*SD_SECTOR+8192;
    uint8_t *allocation=NULL; CHECK(!posix_memalign((void **)&allocation,4096,room));
    struct IOStdReq io;
    for (unsigned mode=0;mode<5;mode++) {
        if (mode==3 && !base.async) continue;
        for (unsigned write=0;write<2;write++) {
            if (mode==3 && write) continue;
            for (unsigned sz=0;sz<3;sz++) for (unsigned off=0;off<3;off++) {
                reset(); port_max=128;
                uint8_t *data=allocation+4096+offsets[off];
                unsigned bytes=sectors[sz]*SD_SECTOR, nb=(sectors[sz]+127)/128;
                memset(allocation,0x5a,room);
                transfer(data,bytes,23,write);
                if (mode) {
                    refused_begin=(uintptr_t)data+(mode==4 ? bytes/2 : 0);
                    refused_end=(uintptr_t)data+bytes;
                    known_chip=mode==1 || mode==4; refuse_on_collect=mode==3;
                }
                request(&io,write ? CMD_WRITE : CMD_READ,0);
                io.io_Data=data; io.io_Length=bytes; io.io_Offset=23*SD_SECTOR;
                run(&io,0);
                CHECK(io.io_Actual==bytes && batches==nb);
                if (!write) check_read(bytes);
                for (uint8_t *q=allocation;q<data;q++) CHECK(*q==0x5a);
                for (uint8_t *q=data+bytes;q<allocation+room;q++) CHECK(*q==0x5a);
                if (!mode) {
                    CHECK(!bounce_copies && !bounce_bytes && !refusal_count);
                    if (base.async) CHECK(submits==nb && retires==nb && collects==(write ? 0u : nb));
                } else {
                    CHECK(bounce_copies && bounce_bytes<=bytes);
                    if (mode!=4) CHECK(bounce_copies==nb && bounce_bytes==bytes);
                    if (mode==1) CHECK(!refusal_count);
                    if (mode==2 || mode==3) CHECK(refusal_count==nb*2);
                    if (mode==4 && sz==2) CHECK(bounce_bytes<bytes); /* fast prefix stays direct */
                    if (base.async) {
                        CHECK(retires==nb);
                        CHECK(submits==nb+(mode==3 ? 0 : refusal_count));
                        CHECK(collects==(write ? 0u : nb+(mode==3 ? refusal_count : 0)));
                    }
                }
            }
        }
    }
    for (int write=0;write<2;write++) {
        reset(); port_max=8; transfer(allocation,24*SD_SECTOR,0,write);
        known_chip=1; refused_begin=(uintptr_t)allocation; refused_end=refused_begin+24*SD_SECTOR;
        fail_batch=3;
        request(&io,write ? CMD_WRITE : CMD_READ,0); io.io_Data=allocation; io.io_Length=24*SD_SECTOR;
        run(&io,TDERR_NotSpecified); CHECK(io.io_Actual==16*SD_SECTOR);
        CHECK(bounce_copies==(write ? 3u : 2u)); if (!write) check_read(io.io_Actual);
        if (base.async) {
            reset(); transfer(allocation,SD_SECTOR,0,write);
            known_chip=1; refused_begin=(uintptr_t)allocation; refused_end=refused_begin+SD_SECTOR;
            request(&io,write ? CMD_WRITE : CMD_READ,1); io.io_Data=allocation; io.io_Length=SD_SECTOR;
            expected_reply=&io.io_Message;
            begin_io(&manager_if,(struct IORequest *)&io);
            CHECK(!replies && !bounce_copies && !submits);
            abort_io(&manager_if,(struct IORequest *)&io); pump();
            CHECK(io.io_Error==IOERR_ABORTED && !io.io_Actual && replies==1);
            CHECK(!bounce_copies && !submits && !batches && pins==unpins);
        }
    }
    free(allocation);
    puts("PASS: bounce read/write 1/128/385 sectors, page offsets 0/17/4095, known CHIP/repeated bus fault/mixed memory, guards and partial errors");
    puts("PASS: fast buffers stay direct (zero copies, unchanged request counts); queued bounce AbortIO; COLLECT fallback never replays card READ");
}

static void test_completion(void)
{
    struct IOStdReq io;
    struct MsgPort port = {0};
    for (int quick = 0; quick <= 1; ++quick) {
        reset(); request(&io, CMD_CLEAR, quick); run(&io, 0);
        CHECK(io.io_Actual == 0 && (base.async || obtains == 1));
        reset(); request(&io, 0xffff, quick); run(&io, IOERR_NOCMD);
        CHECK(io.io_Actual == 0);
        reset(); request(&io, CMD_READ, quick); io.io_Unit = NULL;
        run(&io, IOERR_OPENFAIL);
        CHECK(io.io_Actual == 0 && obtains == 0);
    }
    /* Preserve the pending ADD / no-op Abort / ordinary REM behaviour. */
    for (int with_port = 0; with_port <= 1; ++with_port) {
        for (int quick = 0; quick <= 1; ++quick) {
            reset(); request(&io, TD_ADDCHANGEINT, quick);
            port.mp_Flags = 1; /* PA_SOFTINT: same pointer slot as mp_SigTask */
            port.mp_SigTask = (struct Task *)(uintptr_t)0x12345678;
            io.io_Message.mn_ReplyPort = with_port ? &port : NULL;
            begin_io(&manager_if, (struct IORequest *)&io);
            CHECK(io.io_Error == 0 && !(io.io_Flags & IOF_QUICK));
            CHECK(replies == 0 && obtains == 1 && io.io_Actual == 0xdeadbeef);
#if SD_TRACE_REQUESTS
            CHECK(trace_count == (with_port ? 5u : 4u));
            CHECK(trace_words[0] == (0x53445200u | (with_port ? 1u : 0u)));
            CHECK(trace_words[1] == (uint32_t)(uintptr_t)&io);
            CHECK(trace_words[2] == ((uint32_t)TD_ADDCHANGEINT << 16 |
                                    (uint32_t)quick << 8 | NT_MESSAGE));
            CHECK(trace_words[3] == (uint32_t)(uintptr_t)io.io_Message.mn_ReplyPort);
            if (with_port) {
                CHECK(trace_words[4] == 0x12345678);
            }
#else
            CHECK(trace_count == 0);
#endif
            /* registered once: a second ADD of the same request takes no second slot */
            begin_io(&manager_if, (struct IORequest *)&io);
            CHECK(replies == 0 && base.change[0] == (struct IORequest *)&io && !base.change[1]);
            /* AbortIO answers it once with IOERR_ABORTED and forgets it; a second AbortIO does nothing */
            expected_reply = &io.io_Message;
            abort_io(&manager_if, (struct IORequest *)&io);
            CHECK(replies == 1 && io.io_Error == IOERR_ABORTED && !base.change[0]);
            abort_io(&manager_if, (struct IORequest *)&io);
            CHECK(replies == 1);
            /* ADD again, then REM with the same request: forgotten, answered as any other command */
            reset(); request(&io, TD_ADDCHANGEINT, quick);
            begin_io(&manager_if, (struct IORequest *)&io);
            CHECK(base.change[0] == (struct IORequest *)&io);
            trace_count = 0; obtains = releases = 0;
            io.io_Command = TD_REMCHANGEINT;
            io.io_Flags = quick ? IOF_QUICK : 0;
            expected_reply = &io.io_Message;
            begin_io(&manager_if, (struct IORequest *)&io);
            CHECK(io.io_Error == 0 && io.io_Actual == 0 && !base.change[0]);
            CHECK(replies == (quick ? 0u : 1u));
            abort_io(&manager_if, (struct IORequest *)&io);
            CHECK(replies == (quick ? 0u : 1u));
        }
    }
    puts("PASS: QUICK/non-QUICK, single ReplyMsg, unknown command, registered ADD, REM, AbortIO, trace");
}

static const uint16_t rw_commands[] = {
    CMD_READ, CMD_WRITE, TD_FORMAT, TD_READ64, TD_WRITE64, TD_FORMAT64,
    NSCMD_TD_READ64, NSCMD_TD_WRITE64, NSCMD_TD_FORMAT64
};
static int is_write(uint16_t command)
{ return command != CMD_READ && command != TD_READ64 && command != NSCMD_TD_READ64; }
/* Unit 1: the FAT boot partition, port sectors with bit 31, only when the firmware reports one */
static void test_boot_unit(void)
{
    struct IORequest opener = {0};
    struct IOStdReq io;
    struct DriveGeometry geometry;
    uint8_t data[2 * SD_SECTOR];
    const unsigned opened = base.device.dd_Library.lib_OpenCnt;
    boot_capacity = 0;
    open_unit(&manager_if, &opener, 1, 0);
    CHECK(opener.io_Error == IOERR_OPENFAIL && base.device.dd_Library.lib_OpenCnt == opened);
    open_unit(&manager_if, &opener, 2, 0);
    CHECK(opener.io_Error == IOERR_OPENFAIL);
    boot_capacity = 64;
    open_unit(&manager_if, &opener, 1, 0);
    CHECK(!opener.io_Error && opener.io_Unit == &base.boot_unit && base.device.dd_Library.lib_OpenCnt == opened + 1);
    for (int write = 0; write <= 1; ++write) {
        reset(); request(&io, write ? CMD_WRITE : CMD_READ, 0); io.io_Unit = &base.boot_unit;
        io.io_Offset = 62 * SD_SECTOR; io.io_Length = sizeof(data); io.io_Data = data;
        transfer(data, sizeof(data), BOOT_SECTOR | 62, write);
        run(&io, 0);
        CHECK(io.io_Actual == sizeof(data) && batches == 1);
        reset(); request(&io, write ? CMD_WRITE : CMD_READ, 0); io.io_Unit = &base.boot_unit;
        io.io_Offset = 63 * SD_SECTOR; io.io_Length = sizeof(data); io.io_Data = data;
        run(&io, IOERR_BADLENGTH);
        CHECK(batches == 0);
    }
    reset(); request(&io, TD_GETGEOMETRY, 0); io.io_Unit = &base.boot_unit;
    io.io_Data = &geometry; io.io_Length = sizeof(geometry);
    run(&io, 0);
    CHECK(geometry.dg_TotalSectors == 64);
    reset(); request(&io, TD_GETGEOMETRY, 0);
    io.io_Data = &geometry; io.io_Length = sizeof(geometry);
    run(&io, 0);
    CHECK(geometry.dg_TotalSectors == capacity);
    close_unit(&manager_if, &opener);
    CHECK(base.device.dd_Library.lib_OpenCnt == opened);
    boot_capacity = 0;
    puts("PASS: unit 1 is the boot partition: opens only when reported, bit 31 on the port, own size");
}

static void test_rw(void)
{
    struct IOStdReq io;
    uint8_t data[5 * PORT_BATCH * SD_SECTOR + 1];
    const uint64_t offsets[] = {0xfffffe00ULL, 0x100000000ULL, 0x100000200ULL};
    for (size_t k = 0; k < sizeof(rw_commands) / sizeof(*rw_commands); ++k) {
        uint16_t command = rw_commands[k];
        int wide = k >= 3, write = is_write(command);
        for (int quick = 0; quick <= 1; ++quick) {
            for (size_t j = 0; j < sizeof(offsets) / sizeof(*offsets); ++j) {
                reset(); request(&io, command, quick);
                io.io_Offset = offsets[j];
                io.io_Actual = wide ? offsets[j] >> 32 : 0xfeedface;
                uint64_t offset = wide ? offsets[j] : (uint32_t)offsets[j];
                io.io_Length = 2 * SD_SECTOR; io.io_Data = data + 1;
                transfer(io.io_Data, io.io_Length, offset / SD_SECTOR, write);
                run(&io, 0);
                CHECK(io.io_Actual == 2 * SD_SECTOR && batches == 1);
                if (!write) check_read(io.io_Length);
            }
        }
        /* Zero length at end, null data, with an incoming TD64 high word. */
        reset(); request(&io, command, 0);
        uint64_t end = wide ? (uint64_t)capacity * SD_SECTOR : 0xfffffe00ULL;
        if (!wide) capacity = end / SD_SECTOR;
        io.io_Offset = end; io.io_Actual = wide ? end >> 32 : 99;
        run(&io, 0); CHECK(io.io_Actual == 0 && batches == 0);
        /* Last sector succeeds; starting at end or crossing it fails. */
        for (int position = 0; position < 3; ++position) {
            reset(); capacity = 64; request(&io, command, 0);
            io.io_Actual = 0; io.io_Offset = (position == 1 ? 64 : 63) * SD_SECTOR;
            io.io_Length = (position == 2 ? 2 : 1) * SD_SECTOR; io.io_Data = data;
            transfer(data, io.io_Length, io.io_Offset / SD_SECTOR, write);
            run(&io, position ? IOERR_BADLENGTH : 0);
            CHECK(io.io_Actual == (position ? 0u : SD_SECTOR));
            CHECK(batches == (position ? 0u : 1u));
        }
        for (int bad = 0; bad < 4; ++bad) {
            reset(); request(&io, command, 0);
            io.io_Actual = wide ? 1 : 99;
            io.io_Data = bad == 2 ? NULL : data;
            io.io_Offset = bad == 0 ? 1 : 0;
            io.io_Length = bad == 1 ? 513 : 512;
            if (bad == 3) capacity = 0;
            run(&io, bad == 2 ? IOERR_BADADDRESS : bad == 3 ? TDERR_DiskChanged : IOERR_BADLENGTH);
            CHECK(io.io_Actual == 0 && batches == 0);
        }
        for (int fail = 0; fail <= 1; ++fail) {
            reset(); request(&io, command, 0);
            io.io_Actual = wide ? 1 : 0;
            io.io_Data = data; io.io_Length = 5 * PORT_BATCH * SD_SECTOR;
            transfer(data, io.io_Length, wide ? 0x800000 : 0, write);
            fail_batch = fail ? 3 : 0;
            run(&io, fail ? TDERR_NotSpecified : 0);
            CHECK(io.io_Actual == (fail ? 2u : 5u) * PORT_BATCH * SD_SECTOR);
            CHECK(batches == (fail ? 3u : 5u));
            CHECK(transfer_done == io.io_Actual);
            if (!write) check_read(io.io_Actual);
        }
    }
    /* High word must not be discarded even when it makes the offset invalid. */
    reset(); request(&io, NSCMD_TD_READ64, 0);
    io.io_Actual = 0x80000000; io.io_Data = data; io.io_Length = 512;
    run(&io, IOERR_BADLENGTH); CHECK(!io.io_Actual && !batches);
    puts("PASS: read/write/format, all TD64/NSD variants, 4 GiB, zero/alignment/end, third-batch prefix");
}

static void test_query(void)
{
    struct IOStdReq io;
    struct DriveGeometry geometry;
    struct NSDeviceQueryResult query;
    uint16_t commands_to_test[] = {TD_GETGEOMETRY, NSCMD_DEVICEQUERY};
    for (int k = 0; k < 2; ++k) {
        size_t size = k ? sizeof(query) : sizeof(geometry);
        for (int mode = 0; mode < 4; ++mode) {
            reset(); request(&io, commands_to_test[k], 0);
            io.io_Data = mode == 0 ? NULL : k ? (void *)&query : (void *)&geometry;
            io.io_Length = mode == 1 ? size - 1 : size;
            if (mode == 2) capacity = 0;
            int error = mode == 0 ? (k ? IOERR_BADLENGTH : IOERR_BADADDRESS) :
                        mode == 1 ? IOERR_BADLENGTH : mode == 2 && !k ? TDERR_DiskChanged : 0;
            run(&io, error);
            CHECK(io.io_Actual == (error ? 0 : size));
            if (!error && !k) {
                CHECK(geometry.dg_SectorSize == 512 && geometry.dg_TotalSectors == capacity);
                CHECK(geometry.dg_Reserved == 0 && geometry.dg_BufMemType == MEMF_PUBLIC);
            }
            if (!error && k) {
                CHECK(query.SizeAvailable == sizeof(query));
                CHECK(query.DeviceType == NSDEVTYPE_TRACKDISK && query.SupportedCommands == commands);
            }
        }
    }
    puts("PASS: query/geometry success and error outputs");
}

static const uint8_t opcodes[] = {0x00, 0x03, 0x12, 0x1b, 0x1e, 0x25, 0x28, 0x2a, 0x35};
static unsigned cdb_length(uint8_t op) { return op >= 0x25 ? 10 : 6; }
static void scsi_request(struct IOStdReq *io, struct SCSICmd *c, uint8_t *cmd, unsigned length)
{
    request(io, HD_SCSICMD, 0);
    memset(c, 0, sizeof(*c));
    io->io_Data = c; io->io_Length = sizeof(*c);
    c->scsi_Command = cmd; c->scsi_CmdLength = length;
    c->scsi_Actual = 0xdeadbeef; c->scsi_Status = 0xff;
    c->scsi_SenseActual = c->scsi_CmdActual = 0xffff;
}
static void sense_expected(uint8_t *data, size_t length, uint8_t key, uint8_t asc)
{
    for (size_t i = 0; i < length; ++i)
        CHECK(data[i] == (i == 0 ? 0x70 : i == 2 ? key : i == 7 ? 10 : i == 12 ? asc : 0));
}
static void request_sense(uint8_t key, uint8_t asc)
{
    struct IOStdReq io;
    struct SCSICmd c;
    uint8_t cmd[6] = {0x03, 0, 0, 0, 18, 0}, data[20];
    for (int pass = 0; pass < 2; ++pass) {
        reset(); memset(data, 0xa5, sizeof(data));
        scsi_request(&io, &c, cmd, sizeof(cmd));
        c.scsi_Data = data + 1; c.scsi_Length = 18;
        run(&io, 0);
        CHECK(c.scsi_Actual == 18 && c.scsi_Status == 0 && c.scsi_SenseActual == 0);
        CHECK(data[0] == 0xa5 && data[19] == 0xa5);
        sense_expected(data + 1, 18, pass ? 0 : key, pass ? 0 : asc);
    }
}
static void failed_scsi(struct IOStdReq *io, struct SCSICmd *c, uint8_t key, uint8_t asc)
{
    run(io, HFERR_BadStatus);
    CHECK(c->scsi_Status == 2 && c->scsi_SenseActual == 0);
    CHECK(io->io_Actual == 0);
    request_sense(key, asc);
}

/* MODE SENSE(6): geometry pages 3 and 4 requested by Media Toolbox; absence causes "Faulty RDB" */
static void test_mode_sense(void)
{
    struct IOStdReq io;
    struct SCSICmd c;
    uint8_t cmd[6], data[80];
    static const struct { uint8_t page, dbd, alloc; unsigned n; } t[] = {
        {0x3f, 0, 255, 60}, {3, 0, 255, 36}, {4, 0, 255, 36}, {4, 8, 255, 28}, {0x3f, 0, 20, 20}, {0x3f, 0, 0, 60}, {0x04 | 0x40, 0, 255, 36},
    };
    for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); ++k) {
        reset(); capacity = 16 * 63 * 1000 + 5; memset(cmd, 0, sizeof(cmd)); memset(data, 0xa5, sizeof(data));
        cmd[0] = 0x1a; cmd[1] = t[k].dbd; cmd[2] = t[k].page; cmd[4] = t[k].alloc;
        scsi_request(&io, &c, cmd, 6); c.scsi_Data = data; c.scsi_Length = 70;
        run(&io, 0);
        CHECK(c.scsi_Status == 0 && c.scsi_Actual == t[k].n && data[t[k].n] == 0xa5);
        CHECK(data[0] == (t[k].page == 0x3f ? 59 : t[k].dbd ? 27 : 35) && data[3] == (t[k].dbd ? 0 : 8));
        if (t[k].n == 36 && (t[k].page & 0x3f) == 4)     /* 1000 cylindrow, 16 glowic */
            CHECK(data[12] == 4 && data[13] == 22 && data[14] == 0 && data[15] == 3 && data[16] == 0xe8 && data[17] == 16);
        if (t[k].n == 36 && t[k].page == 3)              /* 63 sectors of 512 bytes */
            CHECK(data[12] == 3 && data[23] == 63 && data[24] == 2 && data[25] == 0);
        if (!t[k].dbd && t[k].n >= 12)                   /* descriptor: block count and block size */
            CHECK(data[5] == 0x0f && data[6] == 0x61 && data[7] == 0x85 && data[10] == 2);
    }
    reset(); memset(cmd, 0, sizeof(cmd)); cmd[0] = 0x1a; cmd[2] = 8; cmd[4] = 255;   /* inna strona: odmowa */
    scsi_request(&io, &c, cmd, 6); c.scsi_Data = data; c.scsi_Length = 70;
    failed_scsi(&io, &c, 5, 0x24);
    reset(); capacity = 0; cmd[2] = 0x3f;                                              /* no card */
    scsi_request(&io, &c, cmd, 6); c.scsi_Data = data; c.scsi_Length = 70;
    failed_scsi(&io, &c, 2, 0x3a);
    puts("PASS: MODE SENSE(6) pages 3, 4, all; DBD, allocation length, refusal");
}

/* Larger batches: ARM reports PORT_MAX; the driver retries the same command after PORT_RETRY */
static void test_port_max(void)
{
    struct IOStdReq io;
    static uint8_t data[300 * SD_SECTOR];
    static const struct { uint32_t max; unsigned sectors, batches; } t[] = {
        {0, 40, 5}, {7, 40, 5}, {128, 40, 1}, {128, 128, 1}, {128, 129, 2}, {128, 300, 3}, {256, 300, 2}, {257, 40, 5},
    };
    for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); ++k)
        for (int write = 0; write <= 1; ++write) {
            reset(); port_max = t[k].max; request(&io, write ? CMD_WRITE : CMD_READ, 0);
            io.io_Data = data; io.io_Length = t[k].sectors * SD_SECTOR;
            transfer(data, io.io_Length, 0, write);
            run(&io, 0);
            CHECK(batches == t[k].batches && io.io_Actual == io.io_Length);
            if (!write) check_read(io.io_Actual);
        }
    reset(); port_max = 128; retry_at = 5 * 4096 + 17; request(&io, CMD_READ, 0);
    io.io_Data = data; io.io_Length = 128 * SD_SECTOR;
    transfer(data, io.io_Length, 0, 0);
    run(&io, 0);
    CHECK(touched == 5 * 4096 + 17 && batches == 1 && io.io_Actual == io.io_Length);
    CHECK(!bounce_copies); /* one missing fast page is fixed by touch, not copied */
    check_read(io.io_Actual);
    puts("PASS: PORT_MAX 0/7/128/256/257, batches of up to 256 sectors, retry after a missing translation");
}

static void test_short_cdb(void)
{
    struct IOStdReq io;
    struct SCSICmd c;
    for (size_t k = 0; k < sizeof(opcodes); ++k) {
        unsigned length = cdb_length(opcodes[k]);
        for (unsigned n = 0; n < length; ++n) {    /* longer CDBs padded to 10 or 12 bytes are accepted; see below */
            uint8_t *cmd = n ? malloc(n) : NULL; /* exact ASan redzone after each short CDB */
            if (n) { CHECK(cmd != NULL); memset(cmd, 0, n); cmd[0] = opcodes[k]; }
            reset(); scsi_request(&io, &c, cmd, n);
            failed_scsi(&io, &c, 5, 0x24);
            CHECK(c.scsi_Actual == 0 && c.scsi_CmdActual == 0);
            free(cmd);
        }
    }
    reset(); scsi_request(&io, &c, NULL, 6);
    failed_scsi(&io, &c, 5, 0x24);
    {
        uint8_t padded[12] = {0};   /* TEST UNIT READY in 12 bytes: accepted, counted as six */
        reset(); scsi_request(&io, &c, padded, 12);
        run(&io, 0); CHECK(c.scsi_Status == 0 && c.scsi_CmdActual == 6);
    }
    uint8_t cmd[6] = {0};
    reset(); scsi_request(&io, &c, cmd, 6); io.io_Length = sizeof(c) - 1;
    failed_scsi(&io, &c, 5, 0x24); CHECK(c.scsi_Actual == 0);
    reset(); request(&io, HD_SCSICMD, 0); io.io_Data = NULL;
    run(&io, IOERR_BADLENGTH); CHECK(io.io_Actual == 0);
    puts("PASS: every short/oversized CDB, exact heap allocations, null/invalid SCSI envelope");
}

static void test_scsi_buffers(void)
{
    struct IOStdReq io;
    struct SCSICmd c;
    uint8_t cmd[10], data[40];
    /* Exhaust small caller lengths, allocation lengths and null data. */
    const uint8_t ops[] = {0x03, 0x12, 0x25};
    for (size_t op = 0; op < sizeof(ops); ++op) {
        for (unsigned allocation = 0; allocation <= 40; ++allocation) {
            for (unsigned length = 0; length <= 38; ++length) {
                for (int null_data = 0; null_data <= 1; ++null_data) {
                    reset(); memset(cmd, 0, sizeof(cmd)); memset(data, 0xa5, sizeof(data));
                    cmd[0] = ops[op]; cmd[4] = allocation;
                    scsi_request(&io, &c, cmd, cdb_length(cmd[0]));
                    c.scsi_Data = null_data ? NULL : data + 1; c.scsi_Length = length;
                    if (cmd[0] == 0x03) { base.sense_key = 5; base.sense_asc = 0x21; }
                    run(&io, 0);
                    unsigned n = cmd[0] == 0x03 ? 18 : cmd[0] == 0x12 ? 36 : 8;
                    if (cmd[0] != 0x25 && allocation && n > allocation) n = allocation;   /* 0: as much as the buffer holds */
                    if (n > length) n = length;
                    if (null_data) n = 0;
                    CHECK(c.scsi_Actual == n && c.scsi_Status == 0 && c.scsi_SenseActual == 0);
                    CHECK(data[0] == 0xa5);
                    for (size_t i = n + 1; i < sizeof(data); ++i) CHECK(data[i] == 0xa5);
                    if (cmd[0] == 0x03) {
                        sense_expected(data + 1, n, 5, 0x21);
                        CHECK(base.sense_key == 0 && base.sense_asc == 0);
                    }
                    if (cmd[0] == 0x12 && n == 36)
                        CHECK(memcmp(data + 9, "AmigaPPCmicroSD card    1.4 ", 28) == 0);
                    if (cmd[0] == 0x25 && n == 8) {
                        CHECK(data[1] == 0 && data[2] == 0xff && data[3] == 0xff && data[4] == 0xff);
                        CHECK(data[7] == 2 && data[8] == 0);
                    }
                }
            }
        }
    }
    /* Autosense: all sizes 0..20, with canaries, null pointer and flag disabled. */
    for (unsigned length = 0; length <= 20; ++length) {
        for (int mode = 0; mode < 3; ++mode) {
            uint8_t *illegal = malloc(1);
            CHECK(illegal != NULL); *illegal = 0xff;
            reset(); memset(data, 0xa5, sizeof(data));
            scsi_request(&io, &c, illegal, 1);
            c.scsi_Flags = mode == 2 ? 0 : SCSIF_AUTOSENSE;
            c.scsi_SenseData = mode == 1 ? NULL : data + 1;
            c.scsi_SenseLength = length;
            run(&io, HFERR_BadStatus);
            unsigned n = mode ? 0 : length < 18 ? length : 18;
            CHECK(c.scsi_Actual == 0 && c.scsi_Status == 2 && c.scsi_SenseActual == n);
            sense_expected(data + 1, n, 5, 0x20);
            CHECK(data[0] == 0xa5);
            for (size_t i = n + 1; i < sizeof(data); ++i) CHECK(data[i] == 0xa5);
            free(illegal);
            request_sense(5, 0x20); /* autosense must not consume stored sense */
        }
    }
    puts("PASS: INQUIRY/CAPACITY/SENSE buffers, allocation limits, canaries, autosense 0..20, sense clearing");
}

static void test_scsi_commands(void)
{
    struct IOStdReq io;
    struct SCSICmd c;
    uint8_t cmd[10], data[5 * PORT_BATCH * SD_SECTOR];
    for (size_t k = 0; k < sizeof(opcodes); ++k) {
        reset(); memset(cmd, 0, sizeof(cmd)); cmd[0] = opcodes[k];
        if (cmd[0] == 0x03 || cmd[0] == 0x12) cmd[4] = 36;
        if (cmd[0] == 0x28 || cmd[0] == 0x2a) cmd[8] = 1;
        scsi_request(&io, &c, cmd, cdb_length(cmd[0]));
        c.scsi_Data = data; c.scsi_Length = sizeof(data);
        transfer(data, sizeof(data), 0, cmd[0] == 0x2a);
        run(&io, 0);
        CHECK(c.scsi_CmdActual == cdb_length(cmd[0]) && c.scsi_Status == 0);
        if (cmd[0] == 0x28 || cmd[0] == 0x2a) CHECK(c.scsi_Actual == 512);
        if (cmd[0] == 0 || cmd[0] == 0x1b || cmd[0] == 0x1e || cmd[0] == 0x35)
            CHECK(c.scsi_Actual == 0);
        /* INQUIRY and REQUEST SENSE must also work without media. */
        reset(); capacity = 0;
        scsi_request(&io, &c, cmd, cdb_length(cmd[0]));
        c.scsi_Data = data; c.scsi_Length = sizeof(data);
        if (cmd[0] == 0x03 || cmd[0] == 0x12) run(&io, 0);
        else failed_scsi(&io, &c, 2, 0x3a);
    }
    for (int write = 0; write <= 1; ++write) {
        /* All error causes, with REQUEST SENSE immediately afterwards. */
        for (int mode = 0; mode < 7; ++mode) {
            reset(); memset(cmd, 0, sizeof(cmd)); cmd[0] = write ? 0x2a : 0x28;
            cmd[8] = 5 * PORT_BATCH;
            scsi_request(&io, &c, cmd, 10); c.scsi_Data = data; c.scsi_Length = sizeof(data);
            transfer(data, sizeof(data), 0, write);
            uint8_t key = 5, asc = 0x24;
            if (mode == 0) { cmd[2] = 0xff; key = 5; asc = 0x21; }
            if (mode == 1) c.scsi_Length = sizeof(data) - 1;
            if (mode == 2) c.scsi_Data = NULL;
            if (mode >= 3) {
                fail_batch = 3;
                failure = mode == 4 ? PORT_ABSENT : mode == 5 ? PORT_RANGE : PORT_IO;
                key = mode == 4 ? 2 : mode == 5 ? 5 : 3;
                asc = mode == 4 ? 0x3a : mode == 5 ? 0x21 : write ? 0x0c : 0x11;
                if (mode == 6) fail_batch = 1;
            }
            /* Check prefix before request_sense resets the fake port counters. */
            run(&io, HFERR_BadStatus);
            size_t prefix = mode >= 3 && mode != 6 ? 2 * PORT_BATCH * SD_SECTOR : 0;
            CHECK(c.scsi_Actual == prefix && c.scsi_Status == 2 && c.scsi_SenseActual == 0);
            CHECK(batches == (mode >= 3 ? mode == 6 ? 1u : 3u : 0u));
            if (!write && mode >= 3) check_read(prefix);
            request_sense(key, asc);
        }
        /* Zero length at end, last sector, crossing end, beyond end. */
        for (int mode = 0; mode < 5; ++mode) {
            reset(); capacity = 64; memset(cmd, 0, sizeof(cmd)); cmd[0] = write ? 0x2a : 0x28;
            cmd[5] = mode == 1 || mode == 3 ? 63 : mode == 4 ? 65 : 64;
            cmd[8] = mode == 0 ? 0 : mode == 3 ? 2 : 1;
            scsi_request(&io, &c, cmd, 10);
            c.scsi_Data = mode == 0 ? NULL : data; c.scsi_Length = sizeof(data);
            transfer(data, sizeof(data), cmd[5], write);
            if (mode <= 1) {
                run(&io, 0); CHECK(c.scsi_Actual == (mode ? 512u : 0u));
                CHECK(batches == (unsigned)mode);
            } else failed_scsi(&io, &c, 5, 0x21);
        }
    }
    reset(); memset(cmd, 0, sizeof(cmd)); cmd[0] = 0xff;
    scsi_request(&io, &c, cmd, 1); run(&io, HFERR_BadStatus);
    reset(); cmd[0] = 0;
    scsi_request(&io, &c, cmd, 6); run(&io, 0);
    request_sense(5, 0x20);
    puts("PASS: every supported SCSI opcode, absent/range/field/read/write sense, failed-batch prefix");
}

static struct IOStdReq *active_request;
static void abort_active(void)
{
    CHECK(current_task == &worker_task);
    abort_io(&manager_if, (struct IORequest *)active_request);
    CHECK(!replies); /* Dequeue already won; never complete an active request here. */
}
static void invalidate_epoch(void)
{
    ++regs[PORT_EPOCH]; regs[PORT_STATE] = STATE_IDLE; regs[PORT_IRQ] = 0;
}
static void close_session(void)
{ regs[PORT_STATE] = STATE_CLOSED; }
static void correct_id(void)
{
    regs[PORT_DONE_ID] = regs[PORT_REQUEST_ID];
    irq();
}
static void stale_id(void)
{
    complete_batch(); ++regs[PORT_DONE_ID];
    wait_hook = correct_id;
}

static void test_async_transport(void)
{
    struct IOStdReq io;
    uint8_t data[2 * PORT_BATCH * SD_SECTOR];
    for (int time = 0; time < 4; ++time)
        for (int lost = 0; lost < 2; ++lost)
            for (int write = 0; write < 2; ++write) {
                reset(); timing = time; drop_irq = lost;
                request(&io, write ? CMD_WRITE : CMD_READ, 1);
                io.io_Data = data; io.io_Length = sizeof(data);
                transfer(data, sizeof(data), 0, write);
                worker_task.signals = base.wake_mask; /* stale/coalesced wake before admission */
                run(&io, 0);
                CHECK(replies == 1 && !(io.io_Flags & IOF_QUICK));
                CHECK(submits == 2 && retires == 2 && collects == (write ? 0u : 2u));
                CHECK(regs[PORT_STATE] == STATE_IDLE && !(regs[PORT_IRQ] & 3));
                if (!write) check_read(sizeof(data));
            }
    reset(); request(&io, CMD_READ, 0); io.io_Data = data; io.io_Length = SD_SECTOR;
    transfer(data, SD_SECTOR, 0, 0); completion_delay = 4; drop_irq = 1;
    run(&io, 0); CHECK(waits == 5 && submits == 1); /* VBlank polls sleep; never resubmit. */
    for (int collect = 0; collect < 2; ++collect)
        for (int exhausted = 0; exhausted < 2; ++exhausted) {
            reset(); request(&io, CMD_READ, 1);
            io.io_Data = data; io.io_Length = SD_SECTOR;
            transfer(data, SD_SECTOR, 0, 0);
            if (collect) collect_retries = exhausted ? 1001 : 2;
            else submit_retries = exhausted ? 1001 : 2;
            run(&io, exhausted ? TDERR_NotSpecified : 0);
            CHECK(io.io_Actual == (exhausted ? 0u : SD_SECTOR));
            CHECK(batches == (exhausted && !collect ? 0u : 1u));
            CHECK(retires == batches);
            CHECK((collect ? collects : submits) == (exhausted ? 1000u : 3u));
            check_read(io.io_Actual);
        }
    reset(); request(&io, CMD_READ, 0);
    io.io_Data = data; io.io_Length = sizeof(data);
    transfer(data, sizeof(data), 0, 0); base.next_id = 0x7fffffffu;
    run(&io, 0); CHECK(base.next_id == 2 && retires == 2);
    for (int event = 0; event < 4; ++event) {
        reset(); request(&io, CMD_WRITE, 0);
        io.io_Data = data; io.io_Length = SD_SECTOR;
        transfer(data, SD_SECTOR, 0, 1);
        active_request = &io;
        wait_hook = event == 0 ? abort_active : event == 1 ? invalidate_epoch : event == 2 ? close_session : stale_id;
        run(&io, event == 1 || event == 2 ? TDERR_NotSpecified : 0);
        CHECK(submits == 1 && retires == (event == 1 || event == 2 ? 0u : 1u));
        CHECK(io.io_Actual == (event == 1 || event == 2 ? 0u : SD_SECTOR));
        abort_io(&manager_if, (struct IORequest *)&io); CHECK(replies == 1);
    }
    for (int status = 0; status <= PORT_BUSY; ++status) {
        if (status == PORT_ACCEPTED || status == PORT_RETRY) continue;
        reset(); request(&io, CMD_WRITE, 0); io.io_Data = data; io.io_Length = SD_SECTOR;
        transfer(data, SD_SECTOR, 0, 1); reject_status = status;
        run(&io, status == PORT_ABSENT ? TDERR_DiskChanged : status == PORT_RANGE ? IOERR_BADLENGTH : TDERR_NotSpecified);
        CHECK(!io.io_Actual && submits == 1 && !batches && !retires);
    }
    /* Masking leaves the independent SD cause retained; shared chain always continues. */
    reset(); regs[PORT_IRQ] = 2;
    worker_task.signals = 0; irq(); CHECK(worker_task.signals == 0 && regs[PORT_IRQ] == 2);
    port_write(PORT_IRQ, 1); CHECK(regs[PORT_IRQ] == 2 && worker_task.signals == base.wake_mask);
    worker_task.signals = 0; irq(); CHECK(worker_task.signals == 0);
    puts("PASS: async early/check-to-Wait/late/lost IRQ, shared ISR, stale ID/epoch, closed session, retry ceilings, discard, ID wrap");
}

static void test_wait_policy(void)
{
    const unsigned sizes[] = {1, 8, 9, 128};
    uint8_t data[128 * SD_SECTOR];
    struct IOStdReq io;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++)
        for (int write = 0; write < 2; write++)
            for (int time = 0; time < 4; time++) {
                reset(); port_max = 128; timing = time;
                request(&io, write ? CMD_WRITE : CMD_READ, 1);
                io.io_Data = data; io.io_Length = sizes[i] * SD_SECTOR;
                transfer(data, io.io_Length, 0, write);
                run(&io, 0);
                CHECK(wait_reads == (SD_WAIT_ALL || (!write && sizes[i] <= 8) ? 1u : 0u));
                CHECK(submits == 1 && retires == 1 && replies == 1);
                CHECK(waits == (time == 1 ? 1u : 0u));
                if (!write) check_read(io.io_Length);
            }
    puts("PASS: configured WAIT policy and completion in every arm window");
}

static void test_async_queue(void)
{
    struct IOStdReq io[SD_REQUESTS + 1];
    /* Abort each FIFO position, repeated abort, then dequeue the survivors. */
    for (unsigned cancelled = 0; cancelled < 3; ++cancelled) {
        reset();
        for (unsigned i = 0; i < 3; ++i) {
            request(&io[i], CMD_UPDATE, i & 1);
            begin_io(&manager_if, (struct IORequest *)&io[i]);
            CHECK(!(io[i].io_Flags & IOF_QUICK) && !replies);
        }
        abort_io(&manager_if, (struct IORequest *)&io[cancelled]);
        abort_io(&manager_if, (struct IORequest *)&io[cancelled]);
        CHECK(!replies && !unpins);
        reply_count = 3; reply_order[0] = &io[cancelled].io_Message;
        unsigned at = 1;
        for (unsigned i = 0; i < 3; ++i) if (i != cancelled) reply_order[at++] = &io[i].io_Message;
        pump(); CHECK(replies == 3 && pins == unpins);
        for (unsigned i = 0; i < 3; ++i) CHECK(io[i].io_Error == (i == cancelled ? IOERR_ABORTED : 0) && !io[i].io_Actual);
    }
    reset(); request(&io[0], CMD_READ, 1);
    uint8_t cancelled_data[SD_SECTOR]; io[0].io_Data = cancelled_data; io[0].io_Length = sizeof(cancelled_data);
    begin_io(&manager_if, (struct IORequest *)&io[0]);
    abort_io(&manager_if, (struct IORequest *)&io[0]);
    CHECK(pins == 2 && !unpins && !submits);
    expected_reply = &io[0].io_Message; pump();
    CHECK(replies == 1 && io[0].io_Error == IOERR_ABORTED && !io[0].io_Actual && pins == unpins && !submits);
    /* Bounded pool refuses before publication, preserving all admitted requests. */
    reset();
    for (unsigned i = 0; i <= SD_REQUESTS; ++i) {
        request(&io[i], CMD_CLEAR, 1);
        begin_io(&manager_if, (struct IORequest *)&io[i]);
        if (i < SD_REQUESTS) { CHECK(!io[i].io_Error); reply_order[i] = &io[i].io_Message; }
        else CHECK(io[i].io_Error == TDERR_NotSpecified && (io[i].io_Flags & IOF_QUICK));
    }
    reply_count = SD_REQUESTS; pump(); CHECK(replies == SD_REQUESTS && pins == unpins);
    /* Two opens, write failure, FIFO barriers/sense, and close/expunge while pending. */
    reset();
    struct IORequest opener[2] = {0};
    open_unit(&manager_if, &opener[0], 0, 0); open_unit(&manager_if, &opener[1], 0, 0);
    CHECK(base.device.dd_Library.lib_OpenCnt == 2);
    struct SCSICmd write, barrier, sense;
    uint8_t cmd[10] = {0x2a, 0, 0, 0, 0, 0, 0, 0, 1, 0}, sync[10] = {0x35}, sensecmd[6] = {3, 0, 0, 0, 18, 0};
    uint8_t data[SD_SECTOR], sensed[18];
    scsi_request(&io[0], &write, cmd, 10); write.scsi_Data = data; write.scsi_Length = sizeof(data);
    request(&io[1], CMD_UPDATE, 1);
    scsi_request(&io[2], &barrier, sync, 10);
    scsi_request(&io[3], &sense, sensecmd, 6); sense.scsi_Data = sensed; sense.scsi_Length = sizeof(sensed);
    transfer(data, sizeof(data), 0, 1); fail_batch = 1;
    for (unsigned i = 0; i < 4; ++i) {
        begin_io(&manager_if, (struct IORequest *)&io[i]); reply_order[i] = &io[i].io_Message;
    }
    reply_count = 4;
    close_unit(&manager_if, &opener[0]); close_unit(&manager_if, &opener[1]);
    CHECK(base.device.dd_Library.lib_OpenCnt == 0 && !expunge(&manager_if) && !deleted);
    pump();
    CHECK(replies == 4 && io[0].io_Error == HFERR_BadStatus);
    CHECK(!io[1].io_Error && !io[2].io_Error && !io[3].io_Error);
    CHECK(sensed[2] == 3 && sensed[12] == 0x0c && pins == unpins);
    puts("PASS: async FIFO, abort head/middle/tail versus active dequeue, pool exhaustion, ordered sense/barriers, two opens, resident close/expunge");
}

static void pager_reentry(void)
{
    struct IOStdReq pager;
    CHECK(current_task == &caller_task && !base.lock.held);
    request(&pager, CMD_CLEAR, 0);
    begin_io(&manager_if, (struct IORequest *)&pager);
    expected_reply = &pager.io_Message;
    pump();
    CHECK(replies == 1 && !pager.io_Error);
    replies = 0;
}

static void test_async_memory(void)
{
    struct IOStdReq io;
    struct SCSICmd c;
    uint8_t data[SD_SECTOR], sense[18], cmd[10] = {0x2a, 0, 0, 0, 0, 0, 0, 0, 1, 0};
    for (int fail = 1; fail <= 5; ++fail) {
        reset(); scsi_request(&io, &c, cmd, 10); io.io_Flags = IOF_QUICK;
        c.scsi_Data = data; c.scsi_Length = sizeof(data);
        c.scsi_Flags = SCSIF_AUTOSENSE; c.scsi_SenseData = sense; c.scsi_SenseLength = sizeof(sense);
        /* A lock refused at any of the five points is not an error: the request runs unpinned there. */
        fail_lock = fail;
        transfer(data, sizeof(data), 0, 1);
        begin_io(&manager_if, (struct IORequest *)&io);
        CHECK(!replies && locks_attempted == 5 && pins == 4);
        expected_reply = &io.io_Message; pump();
        CHECK(replies == 1 && !io.io_Error && c.scsi_Actual == SD_SECTOR && pins == 4 && unpins == 4);
    }
    for (unsigned mask = 1; mask < 32; ++mask) {
        reset(); scsi_request(&io, &c, cmd, 10);
        c.scsi_Data = data; c.scsi_Length = sizeof(data);
        /* Overlap a pinned sense range with the data page; keep exact range accounting. */
        c.scsi_Flags = SCSIF_AUTOSENSE; c.scsi_SenseData = data; c.scsi_SenseLength = 18;
        fail_lock_mask = mask;
        transfer(data, sizeof(data), 0, 1);
        begin_io(&manager_if, (struct IORequest *)&io);
        CHECK(locks_attempted == 5 && base.work[0].pin_count == pins);
        expected_reply = &io.io_Message; pump();
        CHECK(!io.io_Error && pins == unpins);
    }
    reset(); request(&io, CMD_READ, 1);
    io.io_Data = (void *)(UINTPTR_MAX - 100); io.io_Length = SD_SECTOR;
    run(&io, IOERR_BADADDRESS); CHECK(!submits && pins == unpins);
    reset(); request(&io, CMD_CLEAR, 0); lock_hook = pager_reentry;
    begin_io(&manager_if, (struct IORequest *)&io);
    expected_reply = &io.io_Message; pump(); CHECK(replies == 1 && pins == unpins);
    /* The queued CDB is a snapshot, including an incoming TD64 high word in the regular suite. */
    reset(); scsi_request(&io, &c, cmd, 10); c.scsi_Data = data; c.scsi_Length = sizeof(data);
    transfer(data, sizeof(data), 0, 1);
    begin_io(&manager_if, (struct IORequest *)&io);
    CHECK(!replies && pins > unpins);
    cmd[0] = 0x28; cmd[5] = 100;
    expected_reply = &io.io_Message; pump(); CHECK(!io.io_Error && c.scsi_Actual == SD_SECTOR && replies == 1);
    CHECK(pins == unpins);
    puts("PASS: async caller-context pins, a refused LockMem at each of five points, overflow, balanced cleanup, CDB snapshot");
}

#if SD_TRACE_WAKE
static void test_wake_trace(void)
{
    struct IOStdReq io; uint8_t data[SD_SECTOR];
    reset(); base.trace_started = base.trace_active = 0;
    worker_task.tc_SPLower = (APTR)(uintptr_t)0x3fedc000;
    worker_task.tc_SPUpper = (APTR)(uintptr_t)0x3fee0000;
    request(&io, CMD_READ, 0); io.io_Data = data; io.io_Length = sizeof(data);
    transfer(data, sizeof(data), 0, 0); timing = 1;
    run(&io, 0);
    unsigned stages[16] = {0}, bounds = 0, count = 0;
    uint32_t before_sp = 0, after_sp = 0, before_completed = 0, after_completed = 0;
    for (unsigned i = 0; i < trace_count; ++i) {
        if ((trace_words[i] & 0xffff0000u) != 0x53570000u) continue;
        unsigned stage = trace_words[i] & 0xffffu;
        CHECK(i + 3 < trace_count); count++;
        if (stage < 16) stages[stage]++;
        if (stage == 14 || stage == 15) CHECK(trace_words[i+1] == (uint32_t)(uintptr_t)data && trace_words[i+2] == 1 && trace_words[i+3] == 0);
        if (stage == 10) { bounds++; CHECK(trace_words[i+2] == 0x3fedc000 && trace_words[i+3] == 0x3fee0000); }
        if (stage == 1) { before_sp = trace_words[i+1]; before_completed = trace_words[i+3]; }
        if (stage == 2) { after_sp = trace_words[i+1]; after_completed = trace_words[i+3]; }
        i += 3;
    }
    CHECK(bounds == 1 && count < 64 && before_sp == after_sp && before_completed == after_completed);
    CHECK(stages[1] == 1 && stages[2] == 1 && stages[3] == 1 && stages[4] == 1
          && stages[5] == 2 && stages[6] == 2 && stages[7] == 1 && stages[14] == 1 && stages[15] == 1);
    CHECK(base.trace_started && !base.trace_active && !base.trace_work);
    puts("PASS: first-sleep trace bounds, Wait pair, epilogue and balanced cleanup stages");
}
#endif

static void test_setup(void)
{
    /* The model resets an instance only after all of its requests have completed. */
    for (int failure_case = 0; failure_case < 8; ++failure_case) {
        reset();
        if (base.bounce) free_vec(&exec_if,base.bounce); /* fixture stops the fake worker */
        memset(&base, 0, sizeof(base));
        signal_allocations = servers = deleted = 0;
        setup_failure = failure_case <= 3 ? failure_case : 0;
        capability = failure_case == 4 ? 0x53440203 : failure_case == 5 ? 0x53440102 : failure_case == 7 ? 0x42440103 : 0x53440101;
        CHECK(init(&base, 123, &exec_if) == &base);
        int async = !SD_FORCE_SYNC && (failure_case == 0 || failure_case == 6);
        CHECK(base.async == async && servers == (async ? 2 : 0));
        if (async) { CHECK(!expunge(&manager_if) && !deleted); }
        else {
            struct IOStdReq io; uint8_t data[SD_SECTOR];
            request(&io, CMD_READ, 1); io.io_Data = data; io.io_Length = sizeof(data);
            transfer(data, sizeof(data), 0, 0); trace_count = 0;
            run(&io, 0); CHECK(!submits && batches == 1);
            CHECK(expunge(&manager_if) == (APTR)123 && deleted == 1);
        }
    }
    puts("PASS: CAPS version/features, init signal/task/worker-signal failure fallback, force-sync, legacy expunge");
}

/* A RigidDiskBlock of 64 longs with the given flags and a valid checksum */
static void rigid_disk_block(uint8_t *b, uint8_t flags)
{
    uint32_t sum = 0;
    memset(b, 0, SD_SECTOR);
    memcpy(b, "RDSK", 4);
    b[7] = 64; b[23] = flags;
    for (unsigned i = 0; i < 64; ++i) sum += be32_at(b + 4 * i);
    sum = 0u - sum;
    b[8] = sum >> 24; b[9] = sum >> 16; b[10] = sum >> 8; b[11] = sum;
}

static int block_ok(const uint8_t *b)
{
    uint32_t sum = 0;
    for (unsigned i = 0; i < 64; ++i) sum += be32_at(b + 4 * i);
    return !sum;
}

static void test_last_disk(void)
{
    static uint8_t disk[2 * SD_SECTOR], data[2 * SD_SECTOR];
    const int old_capability = capability;
    struct IOStdReq io;
    struct SCSICmd c;
    uint8_t read10[10] = {0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0};
    capability = (capability ? capability : 0x53440101) | 16;
    further = 2; further_sectors[0] = further_sectors[1] = 1000;
    rigid_disk_block(disk, 0x07);
    rigid_disk_block(disk + SD_SECTOR, 0x07);
    CHECK(block_ok(disk));
    /* unit 0 and unit 2 have another disk after them, unit 3 is the last one */
    struct Unit *units[] = {&base.unit, &base.slice_unit[0], &base.slice_unit[1]};
    for (unsigned u = 0; u < 3; ++u) {
        reset(); request(&io, CMD_READ, 0); io.io_Unit = units[u];
        io.io_Length = sizeof(data); io.io_Data = data;
        transfer(data, sizeof(data), 0, 0); media = disk; expected_disk = u;
        run(&io, 0);
        for (unsigned n = 0; n < 2; ++n) {
            CHECK(data[n * SD_SECTOR + 23] == (u < 2 ? 0x02 : 0x07));
            CHECK(block_ok(data + n * SD_SECTOR));
        }
        reset(); scsi_request(&io, &c, read10, sizeof(read10)); io.io_Unit = units[u];
        c.scsi_Data = (void *)data; c.scsi_Length = SD_SECTOR;
        transfer(data, SD_SECTOR, 0, 0); media = disk; expected_disk = u;
        run(&io, 0);
        CHECK(data[23] == (u < 2 ? 0x02 : 0x07) && block_ok(data));
    }
    /* a disk of 1 TiB and more: sectors above 2^28 and with bit 31 go to the port as they are, with the disk number */
    further_sectors[0] = 0xf0000000u;
    for (unsigned n = 0; n < 2; ++n) {
        const uint32_t lba = n ? 0x90000000u : 0x20000000u;
        const uint64_t offset = (uint64_t)lba * SD_SECTOR;
        reset(); request(&io, TD_READ64, 0); io.io_Unit = &base.slice_unit[0];
        io.io_Actual = offset >> 32; io.io_Offset = (uint32_t)offset; io.io_Length = SD_SECTOR; io.io_Data = data;
        transfer(data, SD_SECTOR, lba, 0); expected_disk = 1; media = NULL;
        run(&io, 0);
        CHECK(io.io_Actual == SD_SECTOR && batches == 1);
    }
    further_sectors[0] = 1000;
    /* left alone: past the sixteen blocks an RDB can be in, a damaged block, no further disk */
    reset(); request(&io, CMD_READ, 0);
    io.io_Offset = 16 * SD_SECTOR; io.io_Length = SD_SECTOR; io.io_Data = data;
    transfer(data, SD_SECTOR, 16, 0); media = disk;
    run(&io, 0);
    CHECK(!memcmp(data, disk, SD_SECTOR));
    disk[100] ^= 1;
    reset(); request(&io, CMD_READ, 0); io.io_Length = SD_SECTOR; io.io_Data = data;
    transfer(data, SD_SECTOR, 0, 0); media = disk;
    run(&io, 0);
    CHECK(!memcmp(data, disk, SD_SECTOR));
    disk[100] ^= 1; further = 0;
    reset(); request(&io, CMD_READ, 0); io.io_Length = SD_SECTOR; io.io_Data = data;
    transfer(data, SD_SECTOR, 0, 0); media = disk;
    run(&io, 0);
    CHECK(!memcmp(data, disk, SD_SECTOR));
    media = NULL; capability = old_capability;
    puts("PASS: an RDB no longer says 'last disk' where another 0x76 unit follows");
}

int main(int argc, char **argv)
{
    suite_async = argc > 1 && atoi(argv[1]);
    capability = suite_async ? 0x53440103 : 0;
    fail_alloc=1; CHECK(!init(&base,0,&exec_if)); CHECK(!base.task && !servers);
    fail_alloc=0;
    port_max=256; /* maximum-sized resident allocation; cases vary the port limit afterwards */
    CHECK(init(&base, 0, &exec_if) == &base);
    manager_if.Data.LibBase = &base.device.dd_Library;
    CHECK(base.device.dd_Library.lib_Version == 1 && base.device.dd_Library.lib_Revision == 7);
    CHECK(strstr(base.device.dd_Library.lib_IdString, " 1.7") != NULL);
    CHECK(strstr(resident.rt_IdString, " 1.7") != NULL);
    CHECK(base.async == (suite_async && !SD_FORCE_SYNC));
    test_completion(); test_rw(); test_query(); test_boot_unit(); test_last_disk();
    test_mode_sense();
    test_port_max(); test_bounce();
    test_short_cdb(); test_scsi_buffers(); test_scsi_commands();
    if (base.async) { test_async_transport(); test_wait_policy(); test_async_queue(); test_async_memory(); }
#if SD_TRACE_WAKE
    if (base.async) test_wake_trace();
#endif
    test_setup();
    if (base.bounce) free_vec(&exec_if,base.bounce);
    CHECK(allocations==frees);
    printf("PASS: sd-driver (trace=%d, CAPS=%d, force-sync=%d, %u checks)\n", SD_TRACE_REQUESTS, suite_async, SD_FORCE_SYNC, checks);
    return 0;
}
