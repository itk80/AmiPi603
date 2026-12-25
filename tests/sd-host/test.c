/* SPDX-License-Identifier: MPL-2.0 */
/*
Production SD port against a scripted SDHCI model. The model implements the
operations used by the driver and supports fault injection at selected points.
*/
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static _Thread_local int on_sd_worker;
static void async_hook(int point);
static void monitor_tick(void);
#define SD_TEST_POINT(point) async_hook(point)
#define wait sd_wait  /* Darwin stdlib.h also declares POSIX wait(). */
#ifdef SD_HOST_DRIVER
#include SD_HOST_DRIVER
#else
#include "../../firmware/src/boards/sdcard.c"
#endif
#undef wait
#include "../../firmware/include/ppc_bridge.h"
void ModelBoardFresh(void);
void ModelHostFaultLocked(void);
int ModelSDIRQ(void);
uint32_t ModelBoardWord(int word);
void ModelBoardCause(int cia);
void ModelBoardMask(int which, int on);
void ModelPPCReset(int release);
int ModelService(int held);
void ModelAmigaReset(void);
int ModelWakeDeferred(void);
void BPPCNetIRQ(int on);
uint32_t BPPCBus(uint32_t addr, int size, int write, uint32_t value);
#define model_sd_irq ModelSDIRQ()

/* --- test time: each query advances the clock so deadline loops finish quickly --- */
static uint64_t clock_us;
static int reset_enabled;
static void reset_tick(void);
uint64_t now_us(void)
{
    if (reset_enabled) reset_tick();
    monitor_tick();
    if (clock_us > 120000000) { fprintf(stderr, "model: unbounded wait\n"); abort(); }
    return clock_us += 50;
}

static int diagnostics, diagnostic_mismatch, selftest_pass, selftest_fail, restore_fail;
static unsigned guest_trace_count, guest_trace_values[300];
static int capture_guest_trace;
static void check_diagnostic(const char *line);
static void put32(uint8_t *p, uint32_t v);
static char last_diagnostic[256], perf_lines[2][512];
static int perf_line_count, hs_mode_lines, unsupported_lines, disabled_lines, fallback_lines;
static uint32_t model_base_clock;
static int forced_reads, forced_writes, mmio_accesses, closed_commands;
#if PPC_PERF
static int capture_irq, irq_lines;
static unsigned irq_snapshot[13];
void ModelIRQDumpBusy(void);
#endif
void kprintf(const char *f, ...)
{
    char line[512];
    va_list a;
    va_start(a, f); vsnprintf(line, sizeof(line), f, a); va_end(a);
#if PPC_PERF
    if (capture_irq && !strncmp(line, "[IRQ] ", 6)) {
        irq_lines++;
        if (sscanf(line, "[IRQ] board_valid=%u port_irq_causes=%x sd_irq=%x slot=%u gate=%x sd_lock=%u BR_EXT_IRQ=%u amiga_ipl=%u inten=%u regs=%x/%x/%x event=%u",
                   &irq_snapshot[0], &irq_snapshot[1], &irq_snapshot[2], &irq_snapshot[3],
                   &irq_snapshot[4], &irq_snapshot[5], &irq_snapshot[6], &irq_snapshot[7],
                   &irq_snapshot[8], &irq_snapshot[9], &irq_snapshot[10], &irq_snapshot[11],
                   &irq_snapshot[12]) != 13) abort();
    }
#endif
    if (capture_guest_trace && sscanf(line, "[SD] guest: command %u", &guest_trace_values[guest_trace_count]) == 1) {
        if (++guest_trace_count >= 300) abort();
    }
    if (!strcmp(line, "[SD] reset: forced, read\n")) forced_reads++;
    if (!strcmp(line, "[SD] reset: forced, write of unknown outcome\n")) forced_writes++;
    if (!strncmp(line, "[SD] fail ", 10)) {
        diagnostics++;
        check_diagnostic(line);
        snprintf(last_diagnostic, sizeof(last_diagnostic), "%.*s", (int)sizeof(last_diagnostic) - 1, line);
    }
    if (!strncmp(line, "[SD] time:", 10)) {
        if (perf_line_count < 2)
            snprintf(perf_lines[perf_line_count], sizeof(perf_lines[0]), "%.*s", (int)sizeof(perf_lines[0]) - 1, line);
        perf_line_count++;
    }
    if (strstr(line, "[SD] high speed: ")) {
        if (strstr(line, "not supported")) unsupported_lines++;
        else if (strstr(line, "fell back")) fallback_lines++;
        else if (strstr(line, "disabled")) disabled_lines++;
        else hs_mode_lines++;
    }
    if (strstr(line, "selftest PASS")) selftest_pass++;
    if (strstr(line, "selftest FAIL")) selftest_fail++;
    if (strstr(line, "restoration failed")) restore_fail++;
    if (getenv("SD_TEST_LOG")) fputs(line, stdout);
}
static int model_mailbox_busy;                 /* the property mailbox gives no answer */
uint32_t get_clock_rate(uint32_t id) { (void)id; return model_mailbox_busy ? 0 : model_base_clock; }

/* --- guest memory: room for 256 sectors plus padding; missing and scattered pages --- */
enum { GUEST_BASE = 0x10000, GUEST_SIZE = 0x24000 };
static uint8_t guest[GUEST_SIZE];
static uint32_t missing_page = 0xffffffff, missing_page2 = 0xffffffff;
static uint8_t scattered[GUEST_SIZE / 4096][8192]; /* non-contiguous host pages, with guards */
static int scatter_pages, translate_calls, translation_write, translation_wrong, high_page;
static uint32_t translated_ea[64];
static int check_preflight, expected_pages;
static uint32_t unpublished_offset, unpublished_bytes;

void *PPCMMUHostAddress(uint32_t ea, int write)
{
    if (on_sd_worker) { fprintf(stderr, "worker resolved guest address\n"); abort(); }
    if (translation_write >= 0 && write != translation_write) translation_wrong++;
    if (translate_calls < 64) translated_ea[translate_calls] = ea;
    translate_calls++;
    if ((ea & ~4095u) == missing_page || (ea & ~4095u) == missing_page2)
        return NULL;
    if (high_page && ea >= 0xfffff000u) return &guest[ea & 4095];
    if (ea < GUEST_BASE || ea >= GUEST_BASE + GUEST_SIZE) return NULL;
    if (scatter_pages) return &scattered[(ea - GUEST_BASE) / 4096][ea & 4095];
    return &guest[ea - GUEST_BASE];
}

/* --- card: 4096 sectors; MBR partition type 0x76 at sector 64, length 2048 --- */
enum { CARD_SECTORS = 4096, PART_START = 64, PART_SIZE = 2048 };
static uint8_t card[CARD_SECTORS * 512];

/* --- controller: scripted behavior, not a general SD emulator --- */
static uint32_t reg_blk, reg_arg, reg_int, reg_c0, reg_c1, reg_status, resp[4];
static uint32_t data_lba, data_left, data_word;
static int data_write, card_multiblock;
#if SD_READ_RECOVERY
static int auto_stop_idle;
#endif
static int data_commands, card_commands, write_commands, cmd_count[64];
static uint32_t card_status, model_cid[4], csd_version, csd_size, r6_status, r7_echo, model_ocr;
static int fail_at, fail_at2, fail_block, fail_silent, fail_done, corrupt_at;
static int r1_index, r1_skip, r1_times;
static uint32_t r1_error, r1_arg;
static int silent_index, controller_index, busy_silent_index, write_protected, busy_polls, never_ready;
static uint32_t controller_error, polled_status;
static int clock_fail, reset_fail, line_resets, stops_busy, cleanup_without_log;
static int needs_log, status_polls, swap_after;
static uint32_t allowed_start, allowed_size;
static int last_index, before_last_index, reject_app;
static uint32_t last_arg, pre_erase_count;
static uint64_t block_delay_us, done_delay_us, ready_at, done_at;
static int delay_at;
static uint32_t data_bytes, data_error_bits;
static int short_data, switch_commands, switch_checks, switch_sets, no_cmd6, illegal_set, card_high_speed;
static uint16_t switch_support;
static uint8_t switch_selected, switch_status[64];
static uint64_t confirmed_at, hs_enabled_at, hs_clock_at;
static int hs_enables, hs_clocks, switch_fault_at, switch_fault_word, switch_fault_silent, short_fault;
static int host_default_seen;
static int model_mmc, mmc_width;                 /* eMMC of a Compute Module: no CMD8/ACMD41 answer, CMD1 */
static uint8_t ext_csd[512];

static void check_diagnostic(const char *line)
{
    unsigned cmd, response, host_status, interrupt, error;
    char where[32];
    if (sscanf(line, "[SD] fail cmd %u %31s resp %x status %x interrupt %x error %u",
               &cmd, where, &response, &host_status, &interrupt, &error) != 6
        || response != resp[0] || host_status != reg_status || interrupt != reg_int)
        diagnostic_mismatch++;
}

static uint32_t clock_hz(uint32_t control)
{
    const uint32_t div = ((control >> 8) & 0xff) | (((control >> 6) & 3) << 8);
    return div ? model_base_clock / (2 * div) : model_base_clock;
}

static void check_speed(void)
{
    if (!(reg_c1 & 4) || (!!(reg_c0 & 4) != card_high_speed)
        || (clock_hz(reg_c1) > 25000000 && !card_high_speed)) {
        fprintf(stderr, "model: card/host speed mismatch at data transfer\n"); abort();
    }
}

static int data_fault(void) { return fail_at == data_commands || fail_at2 == data_commands; }

static void block_ready(void)
{
    const int block = (int)((reg_blk >> 16) - data_left);
    if (data_fault() && fail_block == block + 1) {
        if (!fail_silent) reg_int |= INT_ERROR | data_error_bits;
        needs_log = 1;
        return;
    }
    if (data_commands == delay_at && block_delay_us) ready_at = clock_us + block_delay_us;
    else reg_int |= data_write ? INT_WRITE_RDY : INT_READ_RDY;
}

static void card_command(uint32_t cmd)
{
    const int index = cmd >> 24;
    if ((gate() & SD_CLOSED) && index != 12 && index != 13) closed_commands++;

    if (check_preflight && translate_calls != expected_pages) {
        fprintf(stderr, "model: card command before every guest page was resolved\n"); abort();
    }
    for (uint32_t i = 0; i < unpublished_bytes; i++)
        if (guest[unpublished_offset + i] != 0xee) {
            fprintf(stderr, "model: partial read published before completion/replay\n"); abort();
        }
    if (index == 23) {
        if (last_index != 55 || last_arg != 0x12340000 || reg_arg < 2 || reg_arg > SD_MAX_SECTORS) {
            fprintf(stderr, "model: CMD23 must be ACMD23 with the write count\n"); abort();
        }
        pre_erase_count = reg_arg;
    }
    if (index == 25) {
        if ((cmd & 0x36) != 0x26 || (SD_PRE_ERASE && !model_mmc
            && (last_index != 23 || before_last_index != 55 || pre_erase_count != (reg_blk >> 16)))) {
            fprintf(stderr, "model: CMD25 without pre-erase or automatic CMD12\n"); abort();
        }
    }
    if ((index == 17 || index == 18 || index == 24) && last_index == 23) abort();
    if (!SD_PRE_ERASE && index == 23) abort();
    if (index == 6 && (cmd & 0x00200000)) {
        if (!SD_HIGH_SPEED || last_index == 55 || !(reg_c0 & 2) || (reg_c0 & 4)
            || clock_hz(reg_c1) > 25000000 || clock_hz(reg_c1) <= 12500000 || reg_blk != ((1u << 16) | 64)
            || (reg_arg != 0x00fffff1 && reg_arg != 0x80fffff1)) {
            fprintf(stderr, "model: invalid CMD6 status transfer/order\n"); abort();
        }
        switch_commands++;
        if (reg_arg & 0x80000000) switch_sets++; else switch_checks++;
    }
    before_last_index = last_index; last_index = index; last_arg = reg_arg;
    card_commands++;
    cmd_count[index]++;
    if (index == 24 || index == 25) write_commands++;
    if (index == 12 && (reg_status & 2)) {
        if ((cmd & 0x00c00000) != 0x00c00000) abort();
        stops_busy++;
    }
    if (reg_status & (index == 12 || index == 13 ? 1 : 3)) {
        fprintf(stderr, "model: CMD%d with inhibit\n", index); abort();
    }
    memset(resp, 0, sizeof(resp));
    resp[0] = card_status;
    if (index == silent_index || index == controller_index) {
        if (index == controller_index) reg_int |= INT_ERROR | controller_error;
        needs_log = 1;
        return;
    }
    if (index == r1_index && (r1_arg == 0xffffffffu || reg_arg == r1_arg) && r1_times && !r1_skip) {
        resp[0] |= r1_error;
        r1_times--;
        reg_int |= INT_CMD_DONE;
        needs_log = 1;
        return;
    }
    if (index == r1_index && r1_skip) r1_skip--;
    if (model_mmc) {
        if (index == 55 || index == 41 || index == 23 || (index == 6 && (cmd & 0x00200000))) {
            fprintf(stderr, "model: SD-only CMD%d sent to eMMC\n", index); abort();
        }
        if (index == 8 && !(cmd & 0x00200000)) {         /* SEND_IF_COND: an eMMC stays silent */
            reg_int |= INT_ERROR | (1u << 16);
            return;
        }
        if (index == 8) {                                 /* SEND_EXT_CSD */
            if (!mmc_width || !(reg_c0 & 2) || reg_blk != ((1u << 16) | 512)) abort();
            check_speed();
            short_data = 2; data_write = 0; data_bytes = 512;
            data_word = 0; data_left = 1; data_lba = 0; reg_status |= 2;
            reg_int |= INT_CMD_DONE | INT_READ_RDY;
            return;
        }
        if (index == 6) { if (reg_arg != 0x03b70100) abort(); mmc_width = 1; }
        if (index == 3 && reg_arg != 0x00010000) abort();
    }
    else if (index == 1) {                                /* an SD card does not answer SEND_OP_COND */
        reg_int |= INT_ERROR | (1u << 16);
        needs_log = 1;
        return;
    }
    switch (index) {
        case 1: resp[0] = model_ocr; break;
        case 0:
            mmc_width = 0;
            if (reg_c0 & 4) abort();
            card_status = 0; resp[0] = 0; card_high_speed = 0; card_multiblock = 0;
            confirmed_at = hs_enabled_at = hs_clock_at = 0;
            host_default_seen++;
            break;
        case 6:
            if (!(cmd & 0x00200000)) break;    /* ACMD6 bus width, no data */
            check_speed();
            if (no_cmd6 || (illegal_set && (reg_arg & 0x80000000))) {
                resp[0] |= 1u << 22;
                reg_int |= INT_CMD_DONE;
                reg_status |= 2;              /* host still expects data until line reset */
                return;
            }
            memset(switch_status, 0, sizeof(switch_status));
            switch_status[12] = switch_support >> 8; switch_status[13] = switch_support;
            switch_status[16] = reg_arg & 0x80000000 ? switch_selected : 0;
            short_data = 1; data_write = 0; data_bytes = 64;
            data_word = 0; data_left = 1; data_lba = 0; reg_status |= 2;
            short_fault = switch_commands == switch_fault_at;
            reg_int |= INT_CMD_DONE;
            if (short_fault && !switch_fault_word) {
                if (!switch_fault_silent) reg_int |= INT_ERROR | (1u << 21);
                needs_log = 1;
            }
            else reg_int |= INT_READ_RDY;
            return;
        case 55: if (!reject_app) resp[0] |= 1u << 5; break;
        case 2: memcpy(resp, model_cid, sizeof(resp)); break;
        case 8: resp[0] = r7_echo; break;
        case 41: resp[0] = model_ocr; break;
        case 3: resp[0] = model_mmc ? 0x500u : 0x12340000 | r6_status; break;
        case 9:
            resp[0] = 0xffffffff;              /* R2 must not be interpreted as R1 */
            resp[1] = csd_size << 8; resp[3] = csd_version << 22;
            if (!csd_version) {                /* CSD v1: 4096 sectors, 512-byte blocks */
                resp[1] = 1023u << 22; resp[2] = 9 << 8;
            }
            break;
        case 7: card_status = resp[0] = 0x900u; break;
        case 12:
            card_multiblock = 0;
            data_left = 0; ready_at = done_at = 0; reg_status &= ~2u;
            card_status = resp[0] = 0x900u;
            break;
        case 13:
            if (reg_arg != (model_mmc ? 0x00010000u : 0x12340000u)) abort();
            status_polls++;
            if (never_ready || busy_polls > 0) {
                if (busy_polls > 0) busy_polls--;
                card_status = polled_status;
            }
            else card_status = card_multiblock ? (data_write ? 6u : 5u) << 9 : 0x900u;
            resp[0] = card_status;
            break;
        case 17: case 18: case 24: case 25:
            check_speed();
            short_data = 0; data_bytes = 512;
            data_commands++;
            data_write = index >= 24;
            if (data_write && write_protected) {
                resp[0] |= 1u << 26;
                reg_int |= INT_CMD_DONE;
                needs_log = 1;
                return;
            }
            data_lba = model_ocr & 0x40000000 ? reg_arg : reg_arg / 512;
            data_left = reg_blk >> 16;
            card_multiblock = data_left > 1;
            data_word = 0;
            reg_status |= 2;
            card_status = (data_write ? 6u : 5u) << 9;
            if (data_fault() && !fail_block && !fail_done) {
                if (!fail_silent) reg_int |= INT_ERROR | (1u << 17);
                needs_log = 1;
                return;
            }
            reg_int |= INT_CMD_DONE;
            block_ready();
            return;
    }
    reg_int |= INT_CMD_DONE;
    if ((cmd & 0x00230000) == 0x00030000) {
        if (index == busy_silent_index) { reg_status |= 2; needs_log = 1; }
        else reg_int |= INT_DATA_DONE;
    }
}

static uint32_t data_access(int write, uint32_t value)
{
    uint8_t *p;

    if (!data_left || data_write != write || data_lba >= CARD_SECTORS) {
        fprintf(stderr, "model: DATA access without a transfer\n"); abort();
    }
    /* Independent guard: never derive the writable range from production drive_start/size. */
    if (write && (data_lba < allowed_start || data_lba - allowed_start >= allowed_size)) {
        fprintf(stderr, "model: write outside the 0x76 slice\n"); abort();
    }
    p = short_data == 2 ? &ext_csd[data_word * 4] : short_data ? &switch_status[data_word * 4] : &card[data_lba * 512 + data_word * 4];
    if (write) { p[0] = value; p[1] = value >> 8; p[2] = value >> 16; p[3] = value >> 24; }
    else {
        value = p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
        if (!short_data && corrupt_at == data_commands) value ^= 1;
        if (short_data && short_fault && data_word >= (uint32_t)switch_fault_word) {
            value = 0;                        /* truncated payload: error or no DATA_DONE */
            if (!switch_fault_silent) reg_int |= INT_ERROR | (1u << 21);
            needs_log = 1;
        }
    }
    if (++data_word == data_bytes / 4) {
        if (short_data) {
            data_left = 0; reg_status &= ~2u;
            if (short_fault) {
                if (!switch_fault_silent) reg_int |= INT_ERROR | (1u << 21);
                needs_log = 1;
            }
            else reg_int |= INT_DATA_DONE;
            if (reg_arg == 0x80fffff1 && (switch_selected & 15) == 1) {
                card_high_speed = 1;
                confirmed_at = clock_us;
            }
            return value;
        }
        data_word = 0; data_lba++;
        if (--data_left) block_ready();
        else {
            if (data_fault() && fail_done) {
                if (!fail_silent) reg_int |= INT_ERROR | (1u << 24); /* auto-CMD12 error */
#if SD_READ_RECOVERY
                if (auto_stop_idle) card_multiblock = 0;
#endif
                needs_log = 1;
            }
            else {
                if (data_commands == delay_at && done_delay_us) done_at = clock_us + done_delay_us;
                else reg_int |= INT_DATA_DONE;
                reg_status &= ~2u;
                card_status = data_write ? 7u << 9 : 0x900u;
                card_multiblock = 0;          /* automatic CMD12 completed; host line reset alone cannot do this */
            }
            if (swap_after == data_commands) model_cid[0] ^= 0x12345678;
        }
    }
    return value;
}

uint32_t rd32le(uintptr_t address)
{
    mmio_accesses++;
    switch (address - EMMC) {
        case BLKSIZECNT: return reg_blk;
        case RESP0: case RESP0 + 4: case RESP0 + 8: case RESP0 + 12: return resp[(address - EMMC - RESP0) / 4];
        case DATA: return data_access(0, 0);
        case STATUS: return reg_status;
        case CONTROL0: return reg_c0;
        case CONTROL1: return reg_c1;
        case INTERRUPT:
            if (ready_at && clock_us >= ready_at) {
                reg_int |= data_write ? INT_WRITE_RDY : INT_READ_RDY; ready_at = 0;
            }
            if (done_at && clock_us >= done_at) { reg_int |= INT_DATA_DONE; done_at = 0; }
            return reg_int;
        case CAPS: return (model_base_clock / 1000000) << 8;
    }
    return 0;
}

void wr32le(uintptr_t address, uint32_t value)
{
    mmio_accesses++;
    if (needs_log && (address - EMMC == CONTROL1 || (address - EMMC == INTERRUPT
        && (value != INT_CMD_DONE || (reg_int & INT_ERROR))))) {
        unsigned cmd, response, host_status, interrupt, error;
        char where[32];
        if (sscanf(last_diagnostic, "[SD] fail cmd %u %31s resp %x status %x interrupt %x error %u",
                   &cmd, where, &response, &host_status, &interrupt, &error) != 6
            || response != resp[0] || host_status != reg_status || interrupt != reg_int)
            cleanup_without_log++;
        needs_log = 0;
    }
    switch (address - EMMC) {
        case BLKSIZECNT: reg_blk = value; break;
        case ARG1: reg_arg = value; break;
        case CMDTM: card_command(value); break;
        case DATA: data_access(1, value); break;
        case CONTROL0:
            if ((value & 4) && !(reg_c0 & 4)) {
                if (!card_high_speed || !confirmed_at || clock_us - confirmed_at < 10000) {
                    fprintf(stderr, "model: host HS enabled before card confirmation/settling\n"); abort();
                }
                hs_enables++; hs_enabled_at = clock_us;
            }
            reg_c0 = value;
            break;
        case CONTROL1:
            if ((value & 1) && clock_hz(value) > 25000000) {
                if (!card_high_speed || !(reg_c0 & 4) || !hs_enabled_at) {
                    fprintf(stderr, "model: fast clock before card and host HS selection\n"); abort();
                }
                if (value & 4) { hs_clocks++; hs_clock_at = clock_us; }
            }
            reg_c1 = value;
            if (value & (1u << 24)) {
                reg_status = 0; data_left = 0; reg_int = 0; ready_at = done_at = 0;
                if (reset_fail != 1) reg_c1 &= ~(1u << 24);
            }
            if (value & 0x06000000u) {
                line_resets++;
                if (reset_fail != 2) {
                    reg_c1 &= ~0x06000000u;
                    reg_status = 0; data_left = 0; reg_int = 0; ready_at = done_at = 0;
                }
            }
            reg_c1 &= ~2u;
            if ((value & 1) && !(clock_fail == 1 || (clock_fail == 2 && clock_hz(value) == 25000000)
                || (clock_fail == 3 && clock_hz(value) == SD_HS_HZ)))
                reg_c1 |= 2;
            break;
        case INTERRUPT: reg_int &= ~value; break;
    }
}

/* --- testy --- */
static int failed, checks;
#define CHECK(what, cond) do { checks++; if (!(cond)) { printf("FAIL: %s (linia %d)\n", what, __LINE__); failed = 1; } } while (0)

static void fresh(int with_partition)
{
    for (int i = 0; i < CARD_SECTORS * 512; i++) card[i] = (uint8_t)(i * 31 + (i >> 9) * 7);
    memset(card, 0, 512);
    if (with_partition) {
        uint8_t *p = card + 0x1be;
        p[4] = 0x76; p[8] = PART_START; p[13] = PART_SIZE >> 8;
    }
    card[510] = 0x55; card[511] = 0xaa;
    memset(guest, 0xee, sizeof(guest));
    memset(scattered, 0xee, sizeof(scattered));
    scatter_pages = translate_calls = translation_wrong = high_page = 0;
    translation_write = -1; missing_page2 = 0xffffffff;
    check_preflight = expected_pages = perf_line_count = 0;
    unpublished_offset = unpublished_bytes = 0;
    last_index = before_last_index = -1; last_arg = pre_erase_count = 0; reject_app = 0;
    delay_at = 0; block_delay_us = done_delay_us = ready_at = done_at = 0;
#if PPC_PERF
    memset(perf_us, 0, sizeof(perf_us)); memset(perf_hist, 0, sizeof(perf_hist));
    memset(perf_n, 0, sizeof(perf_n)); memset(perf_max, 0, sizeof(perf_max));
    memset(perf_sectors, 0, sizeof(perf_sectors));
#endif
    sd_gate = 0; sd_mmio_lock = sd_copy_lock = 0;
    sd_state = IDLE; worker_ready = init_ready = async_used = sd_irq = 0;
    request_id = done_id = last_id = result = 0; epoch = 1;
    ModelBoardFresh();
    forced_reads = forced_writes = mmio_accesses = closed_commands = 0;
    SDReset(); SDWholeCard(0); commands = 0; base_clock = 0;
#if SD_READ_RECOVERY
    auto_stop_idle = 0;
#endif
    clock_us = 0;
    model_base_clock = 100000000;
    data_bytes = 512; data_error_bits = 1u << 21;
    short_data = switch_commands = switch_checks = switch_sets = no_cmd6 = illegal_set = card_high_speed = 0;
    switch_support = 2; switch_selected = 1;
    confirmed_at = hs_enabled_at = hs_clock_at = 0;
    hs_enables = hs_clocks = switch_fault_at = switch_fault_word = switch_fault_silent = short_fault = 0;
    hs_mode_lines = unsupported_lines = disabled_lines = fallback_lines = host_default_seen = 0;
    reg_c0 = reg_c1 = reg_status = reg_blk = reg_arg = 0;
    card_status = 0x900u; card_multiblock = 0;
    model_cid[0] = 0xffffffff; model_cid[1] = 0x12345678; model_cid[2] = 0x98765432; model_cid[3] = 0x102030;
    csd_version = 1; csd_size = CARD_SECTORS / 1024 - 1;
    r6_status = 0; r7_echo = 0x1aa; model_ocr = 0xc0ff8000;
    model_mmc = mmc_width = 0; memset(ext_csd, 0, sizeof(ext_csd)); put32(ext_csd + 212, CARD_SECTORS);
    r1_index = silent_index = controller_index = busy_silent_index = -1;
    controller_error = 1u << 17; polled_status = 7u << 9;
    r1_skip = r1_times = 0; r1_error = 1u << 19; r1_arg = 0xffffffffu;
    write_protected = busy_polls = never_ready = clock_fail = reset_fail = 0;
    line_resets = stops_busy = needs_log = cleanup_without_log = status_polls = 0;
    fail_at2 = fail_done = corrupt_at = swap_after = 0;
    diagnostics = diagnostic_mismatch = selftest_pass = selftest_fail = restore_fail = 0;
    last_diagnostic[0] = 0;
    write_commands = 0;
    memset(cmd_count, 0, sizeof(cmd_count));
    allowed_start = PART_START; allowed_size = PART_SIZE;
    reg_int = 0; data_left = 0; data_commands = card_commands = 0;
    fail_at = fail_block = fail_silent = 0; missing_page = 0xffffffff;
}

static void init(void) { SDPort(0x04, 4, 1, 0); }

static uint32_t port(uint32_t lba, uint32_t count, uint32_t buffer, int write)
{
    translate_calls = 0;
    expected_pages = (int)(((uint64_t)count * 512 + (buffer & 4095) + 4095) / 4096);
    SDPort(0x04, 4, 1, lba); SDPort(0x08, 4, 1, count); SDPort(0x0c, 4, 1, buffer);
    const uint32_t result = SDPort(0x00, 4, 1, write ? 2 : 1);
    const int n = card_commands;
    const uint32_t reported = SDPort(0x00, 4, 0, 0);
    CHECK("status read is passive and preserves the command result", card_commands == n && reported == result);
    if (result != ST_RETRY) CHECK("retry address zero after non-retry result", SDPort(0x20, 4, 0, 0) == 0);
    return reported;
}

#if PPC_SD_SLICES
/* The same on a further disk: its number goes into bits 16-31 of the command */
static uint32_t port_disk(uint32_t disk, uint32_t lba, uint32_t count, uint32_t buffer, int write)
{
    translate_calls = 0;
    expected_pages = (int)(((uint64_t)count * 512 + (buffer & 4095) + 4095) / 4096);
    SDPort(0x04, 4, 1, lba); SDPort(0x08, 4, 1, count); SDPort(0x0c, 4, 1, buffer);
    SDPort(0x00, 4, 1, disk << 16 | (write ? 2 : 1));
    return SDPort(0x00, 4, 0, 0);
}
#endif

static void reads_are_passive(void)
{
    const int n = card_commands;
    for (unsigned offset = 0; offset < 0x100; offset += 4) {
        SDPort(offset, 4, 0, 0);
        SDPort(offset, 1, 0, 0);
    }
    CHECK("all port reads issue zero card commands", card_commands == n);
}

static void snapshot(int index, const char *where, int records)
{
    unsigned cmd = 0, response = 0, host_status = 0, interrupt = 0, error = 0;
    char name[32] = "";
    CHECK("one compact diagnostic", diagnostics == records
          && sscanf(last_diagnostic, "[SD] fail cmd %u %31s resp %x status %x interrupt %x error %u",
                    &cmd, name, &response, &host_status, &interrupt, &error) == 6);
    CHECK("diagnostic command and phase", cmd == (unsigned)index && (!where || !strcmp(name, where)));
    CHECK("diagnostic before cleanup", !diagnostic_mismatch && !cleanup_without_log);
}

static void stays_latched(void)
{
    const int n = card_commands;
    CHECK("failure latched", latched);
    for (int i = 0; i < 3; i++) {
        CHECK("latched read fails", port(0, 8, GUEST_BASE, 0) != ST_OK);
        CHECK("latched write fails", port(0, 8, GUEST_BASE, 1) != ST_OK);
    }
    reads_are_passive();
    CHECK("latched failure issues zero further commands", card_commands == n);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

/* The eMMC of a Compute Module: same port, same sectors, another bring-up. */
static void mmc_tests(void)
{
    fresh(1); model_mmc = 1; init();
    CHECK("eMMC: drive found, no SD-only command", drive_size == PART_SIZE && mmc && cmd_count[1] >= 1
          && !cmd_count[55] && !cmd_count[41] && cmd_count[8] == 2 && !diagnostics && line_resets == 1);
    CHECK("eMMC: 25 MHz, four lines, host high speed off", clock_hz(reg_c1) == 25000000 && (reg_c0 & 6) == 2);
    CHECK("eMMC: read", port(5, 8, GUEST_BASE, 0) == ST_OK && !memcmp(guest, &card[(PART_START + 5) * 512], 8 * 512));
    memset(guest, 0x5a, 3 * 512);
    CHECK("eMMC: write", port(9, 3, GUEST_BASE, 1) == ST_OK && !memcmp(&card[(PART_START + 9) * 512], guest, 3 * 512));
    fresh(1); model_mmc = 1; put32(ext_csd + 212, 0); init();
    CHECK("eMMC: no size in EXT_CSD refused", !drive_size && io_error == ST_CARD);
    fresh(1); model_mmc = 1; model_ocr = 0x40ff8000; init();
    CHECK("eMMC: OCR never ready bounded", !drive_size && io_error == ST_TIMEOUT && clock_us < 4200000);
    fresh(1); model_mmc = 1; model_ocr = 0x80ff8000; csd_version = 0; init();
    CHECK("eMMC: byte addressed, size from CSD", drive_size == PART_SIZE && !block_addressed && cmd_count[8] == 1
          && port(5, 2, GUEST_BASE, 0) == ST_OK && !memcmp(guest, &card[(PART_START + 5) * 512], 2 * 512));
    fresh(1); model_mmc = 1; init(); fail_at = data_commands + 1; fail_block = 2;
    CHECK("eMMC: failed read recovers through the eMMC bring-up again", port(0, 8, GUEST_BASE, 0) == ST_OK && mmc
          && !memcmp(guest, &card[PART_START * 512], 8 * 512) && !cmd_count[55]);
    fresh(1); init();
    CHECK("SD card after eMMC model: unchanged path", drive_size == PART_SIZE && !mmc && !cmd_count[1] && !line_resets);
    puts("group M: eMMC bring-up (CMD1, EXT_CSD), SD path unchanged");
}

static void extra_tests(void)
{
    /* 9. R1/R1b initialization, R6, R7, R2/R3, ACMD6 and both clocks. */
    const int init_commands[] = {7, 55, 6, 16};
    const int data_indices[] = {17, 18, 24, 25, 13};
    const int error_bits[] = {31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 16, 15, 13, 3};
    CHECK("port status ABI unchanged and new codes appended", ST_OK == 0 && ST_ABSENT == 1 && ST_RANGE == 2
          && ST_IO == 3 && ST_RETRY == 4 && ST_TIMEOUT == 5 && ST_CARD == 6 && ST_PROTECTED == 7);
    fresh(1); reads_are_passive(); init();
    CHECK("batch ceiling and selected clock", SD_MAX_SECTORS >= 8 && SD_MAX_SECTORS <= 256
          && clock_hz(reg_c1) == (SD_HIGH_SPEED ? SD_HS_HZ : 25000000));
    for (unsigned i = 0; i < sizeof(init_commands) / sizeof(init_commands[0]); i++) {
        fresh(1);
        if (init_commands[i] == 16) { model_ocr &= ~0x40000000u; csd_version = 0; }
        r1_index = init_commands[i]; r1_times = 1;
        init();
        CHECK("R1 init error gives no drive", drive_size == 0 && io_error == ST_CARD);
        snapshot(init_commands[i], "response", 1);
        CHECK("ACMD6 failure never enables four lines", init_commands[i] == 16 || !(reg_c0 & 2));
        reads_are_passive();
    }
    fresh(1); r1_index = 55; r1_skip = 1; r1_times = 1; init();
    CHECK("second CMD55 checked before ACMD6", !drive_size && !cmd_count[6] && !(reg_c0 & 2));
    for (int bit = 13; bit <= 15; bit++) {
        fresh(1); r6_status = 1u << bit; init();
        CHECK("R6 status error", !drive_size && io_error == ST_CARD);
        snapshot(3, "response", 1);
    }
    fresh(1); r6_status = 0x900; init();
    CHECK("R6 RCA not treated as R1 errors; R2 and R3 unmasked", drive_size == PART_SIZE && rca == 0x12340000);
    fresh(1); r7_echo ^= 1; init();
    CHECK("R7 echo rejected", !drive_size && io_error == ST_CARD);
    snapshot(8, "response", 1);
    for (int which = 1; which <= 2; which++) {
        fresh(1); clock_fail = which; init();
        CHECK("unstable clock rejected", !drive_size && io_error == ST_TIMEOUT && !(reg_c1 & 4));
        snapshot(which == 1 ? 0 : 6, "clock", 1);
        CHECK("clock bounded", clock_us < 130000);
    }
    fresh(1); model_ocr &= ~0x40000000u; csd_version = 0; init();
    CHECK("CSD v1 and CMD16 accepted", drive_size == PART_SIZE && cmd_count[16] == 1);
    CHECK("byte addressed read", port(7, 2, GUEST_BASE, 0) == ST_OK
          && !memcmp(guest, &card[(PART_START + 7) * 512], 1024));
    fresh(1); busy_silent_index = 7; init();
    CHECK("R1b busy deadline", !drive_size && io_error == ST_TIMEOUT && clock_us < 2100000);
    snapshot(7, "busy", 1);
    puts("group 9: response types, bus width, clocks, CSD v1");

    /* 10. Every defined R1 error bit, all data commands and final CMD13; WP has code 7. */
    for (unsigned i = 0; i < sizeof(data_indices) / sizeof(data_indices[0]); i++) {
        for (unsigned b = 0; b < sizeof(error_bits) / sizeof(error_bits[0]); b++) {
            const int bit = error_bits[b];
            const int index = data_indices[i], write = index >= 24 || index == 13;
            const int count = index == 18 || index == 25 ? 8 : 1;
            fresh(1); init();
            r1_index = index; r1_times = write ? 1 : 2; r1_error = 1u << bit;
            if (!write) r1_arg = PART_START;    /* fail both attempts, not the recovery MBR */
            CHECK("R1 error reported", port(0, count, GUEST_BASE, write)
                  == ((bit == 26 || bit == 15) ? ST_PROTECTED : ST_CARD));
            snapshot(index, "response", write ? 1 : 2);
            CHECK("no write replay for R1 errors", write_commands == write);
            reads_are_passive();
            CHECK("capacity retained after R1 error", SDPort(0x10, 4, 0, 0) == PART_SIZE);
        }
    }
    for (int count = 1; count <= 8; count += 7) {
        fresh(1); init(); r1_index = count == 1 ? 17 : 18; r1_arg = PART_START; r1_times = 1;
        CHECK("transient R1 read error recovered within one port command", port(0, count, GUEST_BASE, 0) == ST_OK
              && commands == 1 && diagnostics == 1 && line_resets == 1 && !write_commands);
        CHECK("R1 read replay has exact data", !memcmp(guest, &card[PART_START * 512], count * 512));
    }
    fresh(1); init(); write_protected = 1;
    CHECK("write protection", port(0, 8, GUEST_BASE, 1) == ST_PROTECTED && write_commands == 1);
    snapshot(25, "response", 1);
    puts("group 10: R1-only errors and write protection");

    /* 11. Every block position: transient reads replay in-call; persistent reads and all writes fail. */
    for (int count = 1; count <= 8; count++) {
        for (int block = 0; block <= count; block++) {
            for (int silent = 0; silent <= 1; silent++) {
                for (int mode = 0; mode < 3; mode++) {
                    const int write = mode == 1, persistent = mode == 2;
                    fresh(1); init();
                    const uint64_t t = clock_us;
                    const int data_n = data_commands;
                    fail_at = data_n + 1; fail_block = block; fail_silent = silent;
                    if (persistent) fail_at2 = fail_at + 2; /* MBR between the two attempts */
                    CHECK("only a successfully replayed read returns success",
                          port(10, count, GUEST_BASE, write) == ((!write && !persistent) ? ST_OK
                                                               : silent ? ST_TIMEOUT : ST_IO));
                    CHECK("transfer waits and in-call recovery bounded", clock_us - t
                          <= (uint64_t)(persistent ? 2 : 1) * (block ? 2000000u : 1000000u) + 50000);
                    snapshot(write ? (count > 1 ? 25 : 24) : (count > 1 ? 18 : 17), NULL, persistent ? 2 : 1);
                    CHECK("capacity retained", SDPort(0x10, 4, 0, 0) == PART_SIZE);
                    reads_are_passive();
                    if (write) {
                        CHECK("write returns before recovery", pending && !line_resets && write_commands == 1
                              && data_commands == data_n + 1);
                        const int cmds = card_commands;
                        SDPort(0x04, 4, 1, 10); SDPort(0x08, 4, 1, count); SDPort(0x18, 4, 1, 0);
                        CHECK("parameter/trace writes do not recover", card_commands == cmds);
                        CHECK("next read recovers failed write", port(10, count, GUEST_BASE, 0) == ST_OK);
                    }
                    if (persistent) {
                        int clean = 1;
                        for (int i = 0; i < count * 512; i++) clean &= guest[i] == 0xee;
                        CHECK("failed replay publishes no partial data", clean);
                        stays_latched();
                    }
                    else {
                        CHECK("exact card data before original read returns",
                              !memcmp(guest, &card[(PART_START + 10) * 512], count * 512));
                        CHECK("successful recovery clears pending state", !pending && !latched);
                    }
                    CHECK("two user transfers plus recovery MBR, no bisection", data_commands == data_n + 3);
                    CHECK("zero write replays", write_commands == write);
                    CHECK("CMD12 while DAT inhibited then line reset", line_resets == 1
                          && stops_busy == (count > 1) && cmd_count[12] == (count > 1));
                    CHECK("one record per failure before cleanup", diagnostics == (persistent ? 2 : 1)
                          && !cleanup_without_log && !diagnostic_mismatch);
                }
            }
        }
    }
    puts("group 11: all 1..8 block positions, errors/silence, in-call read replay, deferred writes");

    /* 12. Replay is in the same port command, never a third attempt. New writes remain new requests. */
    fresh(1); init();
    fail_at = data_commands + 1; fail_at2 = fail_at + 2; fail_block = 3;
    CHECK("read and its replay fail in one port command", port(0, 8, GUEST_BASE, 0) == ST_IO && commands == 1);
    CHECK("exactly two user read commands", cmd_count[18] == 2 && !write_commands && line_resets == 1);
    stays_latched();
    CHECK("two failures two records", diagnostics == 2 && !cleanup_without_log);
    fresh(1); init(); fail_at = data_commands + 1; fail_block = 2;
    CHECK("write fails before new write", port(0, 8, GUEST_BASE, 1) == ST_IO && !line_resets);
    CHECK("new write after recovery succeeds once", port(10, 8, GUEST_BASE, 1) == ST_OK && write_commands == 2);
    CHECK("recovery MBR did not overwrite write payload", !memcmp(guest, &card[(PART_START + 10) * 512], 4096));
    fresh(1); init(); fail_at = data_commands + 1; fail_block = 2;
    CHECK("pending write before read failure", port(0, 8, GUEST_BASE, 1) == ST_IO);
    fail_at = data_commands + 2;              /* recover write, then fail the new read */
    CHECK("new read still gets one in-call replay", port(10, 8, GUEST_BASE, 0) == ST_OK
          && cmd_count[18] == 2 && line_resets == 2 && write_commands == 1);
    CHECK("read after two distinct recoveries has exact data", !memcmp(guest, &card[(PART_START + 10) * 512], 4096));
    fresh(1); init(); fail_at = data_commands + 1; fail_block = 2;
    CHECK("first uncertain write returns immediately", port(0, 8, GUEST_BASE, 1) == ST_IO);
    const int cmds = card_commands;
    missing_page = GUEST_BASE;
    CHECK("unmapped next request leaves recovery pending", port(0, 8, GUEST_BASE, 0) == ST_RETRY
          && card_commands == cmds && pending);
    missing_page = 0xffffffff;
    CHECK("invalid next request leaves recovery pending", port(PART_SIZE, 1, GUEST_BASE, 0) == ST_RANGE
          && card_commands == cmds && pending);
    fail_at = data_commands + 2;
    CHECK("second independent write failure is deferred", port(10, 8, GUEST_BASE, 1) == ST_IO
          && pending && !latched && write_commands == 2 && line_resets == 1);
    CHECK("next read recovers second write without replaying it", port(10, 8, GUEST_BASE, 0) == ST_OK
          && write_commands == 2 && line_resets == 2);
    puts("group 12: single in-call replay, failed replay latches, new commands after write failure");

    /* 13. Final write completion: programming polls, late error, silence, wrong state/readiness. */
    fresh(1); init(); busy_polls = 3;
    CHECK("write waits for ready tran", port(0, 8, GUEST_BASE, 1) == ST_OK
          && status_polls == 4 && write_commands == 1);
    for (int kind = 0; kind < 5; kind++) {
        fresh(1); init();
        if (kind == 0) { r1_index = 13; r1_times = 1; r1_skip = 2; busy_polls = 2; }
        if (kind == 1) silent_index = 13;
        if (kind >= 2) never_ready = 1;
        if (kind == 3) polled_status = 4u << 9;  /* tran without READY_FOR_DATA */
        if (kind == 4) polled_status = (7u << 9) | 0x100; /* ready but not tran */
        const uint64_t t = clock_us;
        CHECK("bad or unknown final write status fails", port(0, 8, GUEST_BASE, 1) == (kind ? ST_TIMEOUT : ST_CARD));
        CHECK("CMD13 overall deadline", clock_us - t < CARD_READY_US + 10000);
        CHECK("final status never repeats write", write_commands == 1);
        snapshot(13, kind >= 2 ? "ready" : "response", 1);
        reads_are_passive();
    }
    for (int write = 0; write <= 1; write++) {
        for (int silent = 0; silent <= 1; silent++) {
            fresh(1); init(); fail_at = data_commands + 1; fail_done = 1; fail_silent = silent;
            const uint64_t t = clock_us;
            CHECK("missing/failed DATA_DONE", port(0, 8, GUEST_BASE, write) == (write ? (silent ? ST_TIMEOUT : ST_IO) : ST_OK));
            CHECK("DATA_DONE deadline", clock_us - t < 5050000);
            snapshot(write ? 25 : 18, "data-done", 1);
            if (write) CHECK("next read recovers DATA_DONE write failure", port(0, 8, GUEST_BASE, 0) == ST_OK);
            CHECK("recovery stops unfinished auto CMD12", stops_busy == 1 && !pending);
            CHECK("DATA_DONE read replay exact", !memcmp(guest, &card[PART_START * 512], 4096));
            CHECK("completion failure no write replay", write_commands == write);
        }
    }
    puts("group 13: write CMD13 deadline and final DATA_DONE failures");

    /* 14. Failed immediate/deferred recovery latches until explicit SDReset. */
    for (int deferred = 0; deferred <= 1; deferred++) {
        for (int kind = 0; kind < 7; kind++) {
            fresh(1); init(); fail_at = data_commands + 1; fail_block = 2;
            if (deferred) CHECK("prepare pending write recovery", port(0, 8, GUEST_BASE, 1) == ST_IO);
            if (kind == 0) silent_index = 12;
            if (kind == 1) { r1_index = 12; r1_times = 1; }
            if (kind == 2) reset_fail = 2;
            if (kind == 3) never_ready = 1;
            if (kind == 4) silent_index = 13;
            if (kind == 5) silent_index = 8;
            if (kind == 6) busy_silent_index = 12;
            const uint64_t t = clock_us;
            CHECK("recovery failure returned", port(0, 8, GUEST_BASE, 0) != ST_OK);
            CHECK("recovery deadline bounded", clock_us - t < (kind == 6 ? 2100000u : 1200000u));
            CHECK("reset lines even when CMD12 fails", line_resets == 1);
            CHECK("no replay after failed recovery", write_commands == deferred && cmd_count[18] == !deferred);
            CHECK("separate transfer and recovery diagnostics", diagnostics == 2 && !diagnostic_mismatch
                  && !cleanup_without_log);
            stays_latched();
            silent_index = busy_silent_index = -1; reset_fail = never_ready = r1_times = 0;
            const int n = card_commands;
            SDReset();
            CHECK("SDReset is state-only", card_commands == n && !drive_size && !tried && !latched);
            reads_are_passive(); init();
            CHECK("new PPC session works", port(0, 1, GUEST_BASE, 0) == ST_OK);
        }
    }
    puts("group 14: failed recovery latches; SDReset clears state without card commands");

    /* 15. Every CID word and both slice coordinates: immediate read / deferred write recovery. */
    for (int deferred = 0; deferred <= 1; deferred++) {
        for (int kind = 0; kind < 8; kind++) {
            fresh(1); init(); fail_at = data_commands + 1; fail_block = 2;
            if (deferred) CHECK("prepare media change", port(0, 8, GUEST_BASE, 1) == ST_IO);
            if (kind < 4) model_cid[kind] ^= 0x80;
            if (kind == 4) put32(card + 0x1be + 8, PART_START + 1);
            if (kind == 5) put32(card + 0x1be + 12, PART_SIZE - 1);
            if (kind == 6) card[510] = 0;
            if (kind == 7) card[0x1be + 4] = 0;
            CHECK("changed card or slice refused", port(0, 8, GUEST_BASE, deferred) == ST_CARD);
            CHECK("no user transfer after identity check fails", write_commands == deferred && cmd_count[18] == !deferred);
            CHECK("original capacity retained", drive_start == PART_START && drive_size == PART_SIZE);
            if (!deferred) {
                int clean = 1;
                for (int i = 0; i < 4096; i++) clean &= guest[i] == 0xee;
                CHECK("identity failure publishes no partial read", clean);
            }
            stays_latched();
        }
    }
    fresh(1); init(); fail_at = data_commands + 1; fail_done = 1; swap_after = fail_at;
    CHECK("in-call read recovery refuses swapped card", port(0, 8, GUEST_BASE, 0) == ST_CARD);
    CHECK("CID failure prevents read replay", cmd_count[18] == 1);
    { int clean = 1; for (int i = 0; i < 4096; i++) clean &= guest[i] == 0xee;
      CHECK("CID failure publishes no data", clean); }
    CHECK("swapped card not rebound", port(0, 8, GUEST_BASE, 1) == ST_CARD && !write_commands);
    stays_latched();
    puts("group 15: card swap and changed/missing 0x76 slice refused");

    /* 16. Export policy, invalid primary entries, unsupported CSD and bounded init waits. */
    for (int allow = 0; allow <= 1; allow++) {
        fresh(0); SDWholeCard(allow); init();
        CHECK("signed MBR without 0x76 is never whole card", !drive_size);
        fresh(1); card[510] = 0; SDWholeCard(allow); init();
        CHECK("unsigned MBR requires opt-in", drive_size == (allow ? CARD_SECTORS : 0));
        if (allow) {
            allowed_start = 0; allowed_size = CARD_SECTORS;
            CHECK("explicit whole-card last sector", port(CARD_SECTORS - 1, 1, GUEST_BASE, 1) == ST_OK);
        }
    }
    for (int kind = 0; kind < 3; kind++) {
        fresh(1);
        if (kind == 0) put32(card + 0x1be + 12, 0);
        if (kind == 1) put32(card + 0x1be + 8, CARD_SECTORS);
        if (kind == 2) put32(card + 0x1be + 12, 0xffffffff);
        init(); CHECK("invalid 0x76 entry gives no drive", !drive_size);
    }
    for (int version = 2; version <= 3; version++) {
        fresh(1); csd_version = version; init();
        CHECK("unsupported CSD rejected with console record", !drive_size && strstr(last_diagnostic, "csd-version"));
    }
    fresh(1); csd_size = 0x3fffff; init();
    CHECK("2 TiB capacity cleanly refused", !drive_size && strstr(last_diagnostic, "csd-capacity"));
    fresh(1); reset_fail = 1; init();
    CHECK("host reset deadline", io_error == ST_TIMEOUT && clock_us < 101000);
    fresh(1); model_ocr = 0x40ff8000; init();
    CHECK("OCR never ready bounded", io_error == ST_TIMEOUT && clock_us < 2200000);
    fresh(1); init(); reg_status = 1;
    { const uint64_t t = clock_us;
      CHECK("CMD inhibit bounded", port(0, 1, GUEST_BASE, 1) == ST_TIMEOUT && clock_us - t < 1010000); }
    snapshot(24, "inhibit", 1);
    for (int kind = 0; kind < 3; kind++) {
        fresh(1); init(); controller_index = 24;
        controller_error = 1u << (kind == 0 ? 17 : kind == 1 ? 16 : 20);
        CHECK("controller timeout versus CRC", port(0, 1, GUEST_BASE, 1) == (kind ? ST_TIMEOUT : ST_IO));
        snapshot(24, "response", 1);
    }
    puts("group 16: export policy, CSD limits and initialization deadlines");

    /* 17. Selftest restores an untouched backup after mismatch, read error or uncertain write. */
    for (int kind = 0; kind < 5; kind++) {
        uint8_t saved[512];
        fresh(1);
        if (kind == 4) { put32(card + 0x1be + 12, 1); allowed_size = 1; }
        const uint32_t last = PART_START + allowed_size - 1;
        memcpy(saved, &card[last * 512], sizeof(saved));
        if (kind == 1) corrupt_at = 5;          /* MBR, start, backup, write, verify */
        if (kind == 2) { fail_at = 5; fail_block = 1; }
        if (kind == 3) { fail_at = 4; fail_done = 1; }
        SDInit(1);
        CHECK("selftest restored original sector", !memcmp(saved, &card[last * 512], sizeof(saved)));
        CHECK("exactly pattern write and restoration", write_commands == 2 && !restore_fail);
        CHECK("selftest reports verification failure", kind > 0 && kind < 4 ? selftest_fail == 1 : selftest_pass == 1);
        CHECK("small drive never reads eight sectors", kind != 4 || !cmd_count[18]);
    }
    fresh(1); fail_at = 5; fail_block = 1; swap_after = 4;
    SDInit(1);
    CHECK("selftest refuses restoration onto replacement card", latched && restore_fail == 1 && write_commands == 1);
    puts("group 17: selftest restoration and drives smaller than eight sectors");
}

static uint8_t *guest_byte(uint32_t offset)
{
    return scatter_pages ? &scattered[offset / 4096][offset & 4095] : &guest[offset];
}

static int guest_equals(uint32_t offset, const uint8_t *data, uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes; i++)
        if (*guest_byte(offset + i) != data[i]) return 0;
    return 1;
}

static void stage3_tests(void)
{
    const uint32_t sizes[] = {1, 8, 9, 33, 128, SD_MAX_SECTORS};
    const uint32_t offsets[] = {4096, 5123, 8191};

    /* 18. Protocol, exact data and guards, including non-contiguous host pages. */
    fresh(1);
    CHECK("maximum register before initialization", SDPort(0x1c, 4, 0, 0) == SD_MAX_SECTORS);
    CHECK("retry register before initialization", SDPort(0x20, 4, 0, 0) == 0);
    SDPort(0x1c, 4, 1, 1); SDPort(0x20, 4, 1, 0x1234);
    CHECK("new registers read-only and passive", !card_commands && SDPort(0x1c, 4, 0, 0) == SD_MAX_SECTORS
          && SDPort(0x20, 4, 0, 0) == 0);
    for (unsigned c = 0; c < sizeof(sizes) / sizeof(sizes[0]); c++) {
        for (unsigned o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++) {
            for (int scatter = 0; scatter <= 1; scatter++) {
                for (int write = 0; write <= 1; write++) {
                    const uint32_t count = sizes[c], offset = offsets[o], bytes = count * 512;
                    uint8_t before[512], after[512];
                    fresh(1); init(); scatter_pages = scatter; check_preflight = 1; translation_write = !write;
                    const int n = card_commands;
                    if (count > SD_MAX_SECTORS) {
                        CHECK("unsupported requested size refused", port(17, count, GUEST_BASE + offset, write) == ST_RANGE
                              && card_commands == n && !translate_calls);
                        continue;
                    }
                    memcpy(before, &card[(PART_START + 16) * 512], 512);
                    memcpy(after, &card[(PART_START + 17 + count) * 512], 512);
                    if (write)
                        for (uint32_t i = 0; i < bytes; i++) *guest_byte(offset + i) = (uint8_t)(i * 13 + (i >> 9) * 3);
                    CHECK("large aligned/unaligned transfer", port(17, count, GUEST_BASE + offset, write) == ST_OK);
                    CHECK("every page resolved with correct direction", translate_calls == expected_pages && !translation_wrong);
                    CHECK("large data exact", guest_equals(offset, &card[(PART_START + 17) * 512], bytes));
                    CHECK("guest neighbours unchanged", *guest_byte(offset - 1) == 0xee && *guest_byte(offset + bytes) == 0xee);
                    CHECK("card neighbours unchanged", !memcmp(before, &card[(PART_START + 16) * 512], 512)
                          && !memcmp(after, &card[(PART_START + 17 + count) * 512], 512));
                    int guards = 1;
                    for (unsigned p = 0; p < GUEST_SIZE / 4096; p++)
                        for (unsigned i = 4096; i < 8192; i++) guards &= scattered[p][i] == 0xee;
                    CHECK("copies never cross host page guards", guards);
                    CHECK("one data command, no write replay", data_commands == 2 && write_commands == write);
                }
            }
        }
    }
    fresh(1); init();
    { const int n = card_commands;
      CHECK("maximum plus one refused", port(0, SD_MAX_SECTORS + 1, GUEST_BASE, 0) == ST_RANGE && card_commands == n); }
    puts("group 18: capability register, large aligned/unaligned transfers, discontiguous pages and guards");

    /* 19. Every page can be missing, even before pending recovery. No card command on ST_RETRY. */
    for (int unaligned = 0; unaligned <= 1; unaligned++) {
        const uint32_t offset = unaligned ? 8191 : 4096, address = GUEST_BASE + offset;
        const int pages = (SD_MAX_SECTORS * 512 + (address & 4095) + 4095) / 4096;
        for (int p = 0; p < pages; p++) {
            for (int write = 0; write <= 1; write++) {
                for (int recovering = 0; recovering <= 1; recovering++) {
                    fresh(1); init();
                    if (recovering) {
                        fail_at = data_commands + 1; fail_block = 2;
                        CHECK("prepare pending write for translation retry", port(0, 8, GUEST_BASE, 1) == ST_IO);
                    }
                    check_preflight = 1; translation_write = !write;
                    const uint32_t missing = p ? (address & ~4095u) + p * 4096 : address;
                    missing_page = missing & ~4095u;
                    const int n = card_commands, writes = write_commands;
                    CHECK("missing page returns retry", port(17, SD_MAX_SECTORS, address, write) == ST_RETRY);
                    CHECK("first missing address inside buffer", SDPort(0x20, 4, 0, 0) == missing);
                    CHECK("no card command including recovery/pre-erase", card_commands == n && pending == recovering);
                    CHECK("stop at first missing page, correct direction", translate_calls == p + 1 && !translation_wrong
                          && translated_ea[p] == missing);
                    SDPort(0x20, 4, 1, 0); SDPort(0x1c, 4, 1, 0);
                    CHECK("register writes cannot hide retry address", SDPort(0x20, 4, 0, 0) == missing && card_commands == n);
                    reads_are_passive();
                    missing_page = 0xffffffff;
                    scatter_pages = 1;          /* earlier translations must not survive the first call */
                    CHECK("all pages re-resolved after missing page appears", port(17, SD_MAX_SECTORS, address, write) == ST_OK
                          && translate_calls == pages && !translation_wrong);
                    CHECK("remapped pages contain exact data", guest_equals(offset, &card[(PART_START + 17) * 512], SD_MAX_SECTORS * 512));
                    CHECK("retry address cleared on success", SDPort(0x20, 4, 0, 0) == 0);
                    CHECK("only new write submitted", write_commands == writes + write);
                }
            }
        }
    }
    fresh(1); init(); missing_page = GUEST_BASE; missing_page2 = GUEST_BASE + 4096;
    CHECK("first of two missing pages", port(0, 8, GUEST_BASE + 1001, 0) == ST_RETRY
          && SDPort(0x20, 4, 0, 0) == GUEST_BASE + 1001);
    missing_page = 0xffffffff;
    CHECK("second missing page after first touch", port(0, 8, GUEST_BASE + 1001, 0) == ST_RETRY
          && SDPort(0x20, 4, 0, 0) == GUEST_BASE + 4096);
    CHECK("range error clears old retry address", port(0, 0, GUEST_BASE, 0) == ST_RANGE);
    missing_page2 = 0xffffffff;
    for (int kind = 0; kind < 3; kind++) {
        const uint32_t address = kind == 0 ? 0xfffffff0u : kind == 1 ? 0xfffff001u : 0xfffffe01u;
        const int n = card_commands;
        CHECK("wrapping guest range refused", port(0, kind == 1 ? 8 : 1, address, 0) == ST_RANGE
              && card_commands == n && !translate_calls);
    }
    high_page = 1;
    CHECK("range ending exactly at 4 GiB is valid", port(0, 1, 0xfffffe00u, 0) == ST_OK
          && !memcmp(guest + 3584, &card[PART_START * 512], 512) && guest[3583] == 0xee);
    fresh(1);                            /* exercise a command as the first port write */
    reg_lba = 0; reg_count = 8; reg_buffer = GUEST_BASE + 1001; missing_page = GUEST_BASE;
    CHECK("initial discovery waits for guest translations", SDPort(0x00, 4, 1, 1) == ST_RETRY && !card_commands
          && SDPort(0x20, 4, 0, 0) == GUEST_BASE + 1001);
    missing_page = 0xffffffff; translate_calls = 0; expected_pages = 2; check_preflight = 1;
    CHECK("first command initializes only after all pages", SDPort(0x00, 4, 1, 1) == ST_OK
          && !memcmp(guest + 1001, &card[PART_START * 512], 4096));
    puts("group 19: missing translation at every page, retry address, pointer lifetime and 4 GiB bounds");

    /* 20. Large errors at first/middle/last block, with no publication until successful replay. */
    const uint32_t fault_sizes[] = {128, SD_MAX_SECTORS};
    for (unsigned c = 0; c < sizeof(fault_sizes) / sizeof(fault_sizes[0]); c++) {
        const uint32_t count = fault_sizes[c];
        if (count > SD_MAX_SECTORS || (c && count == fault_sizes[0])) continue;
        const uint32_t positions[] = {1, (count + 1) / 2, count};
        for (unsigned p = 0; p < sizeof(positions) / sizeof(positions[0]); p++) {
            for (int silent = 0; silent <= 1; silent++) {
                for (int mode = 0; mode < 3; mode++) {
                    const int write = mode == 1, persistent = mode == 2;
                    const uint32_t offset = 8191, bytes = count * 512;
                    fresh(1); init(); check_preflight = 1; translation_write = !write;
                    fail_at = data_commands + 1; fail_block = positions[p]; fail_silent = silent;
                    if (persistent) fail_at2 = fail_at + 2;
                    if (!write) { unpublished_offset = offset; unpublished_bytes = bytes; }
                    const uint64_t t = clock_us;
                    CHECK("large injected error handled", port(17, count, GUEST_BASE + offset, write)
                          == (write || persistent ? (silent ? ST_TIMEOUT : ST_IO) : ST_OK));
                    unpublished_bytes = 0;
                    CHECK("large first/middle/last wait bounded", clock_us - t < (persistent ? 4000000u : 2000000u) + 200000);
                    CHECK("large failed command never replays write", write_commands == write);
                    CHECK("large read gets at most one replay", cmd_count[18] == (write ? 0 : 2));
                    CHECK("large guest pages resolved once before card commands", translate_calls == expected_pages && !translation_wrong);
                    if (write || persistent) {
                        int clean = 1;
                        for (uint32_t i = 0; i < bytes; i++) clean &= guest[offset + i] == 0xee;
                        CHECK("failed large transfer does not publish guest data", clean);
                    }
                    else CHECK("large replay exact data", !memcmp(guest + offset, &card[(PART_START + 17) * 512], bytes));
                    CHECK("large failure neighbours intact", guest[offset - 1] == 0xee && guest[offset + bytes] == 0xee);
                    if (persistent) stays_latched();
                    if (write) {
                        translation_write = 1;
                        CHECK("large failed write recovered by next read", port(17, count, GUEST_BASE + offset, 0) == ST_OK);
                        CHECK("large write not replayed during recovery", write_commands == 1
                              && !memcmp(guest + offset, &card[(PART_START + 17) * 512], bytes));
                    }
                }
            }
        }
    }
    puts("group 20: first/middle/last large-block errors and silence, read replay, zero write replay");

    /* 21. ACMD23 is one CMD55 + CMD23 pair immediately before CMD25, or completely disabled. */
    for (int write = 0; write <= 1; write++) {
        for (int multi = 0; multi <= 1; multi++) {
            fresh(1); init();
            const int prefixes = cmd_count[55], count = multi ? SD_MAX_SECTORS : 1;
            CHECK("pre-erase transfer", port(0, count, GUEST_BASE, write) == ST_OK);
            CHECK("exactly one application pre-erase per CMD25", cmd_count[23] == (SD_PRE_ERASE && write && multi)
                  && cmd_count[55] - prefixes == cmd_count[23]);
            CHECK("pre-erase argument is block count", !cmd_count[23] || pre_erase_count == (uint32_t)count);
        }
    }
    for (int kind = 0; kind < 6; kind++) {
        fresh(1); init();
        if (kind == 0 || kind == 1 || kind == 4) {
            r1_index = kind == 4 ? 55 : 23; r1_times = 1; r1_error = 1u << (kind == 1 ? 26 : 19);
        }
        if (kind == 2) silent_index = 23;
        if (kind == 3) controller_index = 23;
        if (kind == 5) reject_app = 1;
        const uint32_t error = kind == 1 ? ST_PROTECTED : kind == 2 ? ST_TIMEOUT : kind == 3 ? ST_IO : ST_CARD;
        const uint64_t t = clock_us;
        CHECK("ACMD23 failure is not a successful write", port(0, SD_MAX_SECTORS, GUEST_BASE, 1) == (SD_PRE_ERASE ? error : ST_OK));
        CHECK("pre-erase failure deadline", clock_us - t < 1100000);
        if (SD_PRE_ERASE) {
            snapshot(kind >= 4 ? 55 : 23, "response", 1);
            CHECK("pre-erase failure sends no data write", !write_commands && pending && !multi_active);
            CHECK("failed prefix suppresses ACMD23", cmd_count[23] == (kind < 4));
            silent_index = controller_index = -1; r1_times = reject_app = 0;
            CHECK("recovery after pre-erase error", port(0, SD_MAX_SECTORS, GUEST_BASE, 0) == ST_OK);
            CHECK("no CMD12 or replay for an unstarted write", !cmd_count[12] && !write_commands);
        }
        else CHECK("disabled pre-erase ignores unused injection", !cmd_count[23] && write_commands == 1 && !diagnostics);
    }
    puts("group 21: ACMD23 ordering/count, CMD55 and ACMD23 failures, disabled pre-erase");

    /* 22. Aggregate ready deadline prevents count * 2s; final completion allowance scales. */
    fresh(1); init(); delay_at = data_commands + 1;
    const uint64_t extra = SD_MAX_SECTORS > 8 ? (uint64_t)(SD_MAX_SECTORS - 8) * 10000 : 0;
    block_delay_us = (2000000 + extra) / SD_MAX_SECTORS + 10000;
    { const uint64_t t = clock_us;
      CHECK("aggregate block-ready deadline", port(0, SD_MAX_SECTORS, GUEST_BASE, 1) == ST_TIMEOUT);
      CHECK("aggregate ready wait bounded", clock_us - t < 2000000 + extra + 10000); }
    snapshot(25, "block", 1);
    fresh(1); init(); delay_at = data_commands + 1; block_delay_us = 2100000;
    { const uint64_t t = clock_us;
      CHECK("individual block still capped at two seconds", port(0, SD_MAX_SECTORS, GUEST_BASE, 1) == ST_TIMEOUT
            && clock_us - t < 2010000); }
    for (int late = 0; late <= 1; late++) {
        fresh(1); init(); delay_at = data_commands + 1; done_delay_us = (late ? 5010000 : 4990000) + extra;
        const uint64_t t = clock_us;
        CHECK("scaled final-completion deadline", port(0, SD_MAX_SECTORS, GUEST_BASE, 1) == (late ? ST_TIMEOUT : ST_OK));
        CHECK("completion wait bounded, no write replay", clock_us - t < 5000000 + extra + 100000 && write_commands == 1);
        if (late) snapshot(25, "data-done", 1);
    }
    puts("group 22: aggregate block-ready and scaled final-completion deadlines");

    /* 23. Histogram follows successful port commands, not card replay attempts or ST_RETRY. */
#if PPC_PERF
    fresh(1); init();
    fail_at = data_commands + 1; fail_block = 1; /* first successful read includes a replay */
    const uint32_t hist_sizes[] = {1, 2, 8, 9, 32, 33, 128, SD_MAX_SECTORS};
    uint32_t expected[5] = {0}, total = 0;
    for (unsigned c = 0; c < sizeof(hist_sizes) / sizeof(hist_sizes[0]); c++) {
        const uint32_t count = hist_sizes[c];
        if (count > SD_MAX_SECTORS) continue;
        expected[count == 1 ? 0 : count <= 8 ? 1 : count <= 32 ? 2 : count <= 128 ? 3 : 4]++;
        total++;
        CHECK("histogram read", port(0, count, GUEST_BASE, 0) == ST_OK);
        CHECK("histogram write", port(0, count, GUEST_BASE, 1) == ST_OK);
    }
    CHECK("range excluded from histogram", port(0, 0, GUEST_BASE, 1) == ST_RANGE);
    missing_page = GUEST_BASE;
    CHECK("retry excluded from histogram", port(0, 1, GUEST_BASE, 0) == ST_RETRY);
    CHECK("histogram denominator matches successful commands", perf_n[0] == total && perf_n[1] == total);
    CHECK("replayed read counted once", diagnostics == 1 && line_resets == 1);
    for (int w = 0; w < 2; w++)
        for (int b = 0; b < 5; b++) CHECK("histogram bucket", perf_hist[w][b] == expected[b]);
    SDPerf();
    char expected_line[128];
    snprintf(expected_line, sizeof(expected_line), "sectors 1/2-8/9-32/33-128/>128: %u/%u/%u/%u/%u",
             expected[0], expected[1], expected[2], expected[3], expected[4]);
    CHECK("histogram printed on both time lines", perf_line_count == 2 && strstr(perf_lines[0], expected_line)
          && strstr(perf_lines[1], expected_line));
    CHECK("time counts reset", !perf_n[0] && !perf_n[1]);
    for (int w = 0; w < 2; w++)
        for (int b = 0; b < 5; b++) CHECK("histogram reset", !perf_hist[w][b]);
    SDPerf();
    CHECK("no stale histogram output", perf_line_count == 2);
#endif
    puts("group 23: successful-command sector histogram and reset (when PPC_PERF=1)");
}

static void stage4_tests(void)
{
    /* 24. Support and selection are different fields; every data transfer checks host/card agreement. */
    for (int base = 100; base <= 200; base += 100) {
        for (int mode = 0; mode < 9; mode++) {
            fresh(1); model_base_clock = base * 1000000u;
            if (mode == 1) switch_support = 0;
            if (mode == 2) no_cmd6 = 1;
            if (mode == 3) switch_selected = 15;
            if (mode == 4) switch_support = 0x200; /* wrong byte must not advertise function 1 */
            if (mode == 5) switch_selected = 0x10; /* high nibble must not confirm group 1 */
            if (mode == 6) illegal_set = 1;
            if (mode == 7) switch_selected = 0xf1; /* only the low nibble belongs to group 1 */
            if (mode == 8) clock_fail = 3;
            init();
            const int selected = SD_HIGH_SPEED && (mode == 0 || mode == 7 || mode == 8);
            const int clock_failed = SD_HIGH_SPEED && mode == 8;
            CHECK("host/card mode selected together", !!(reg_c0 & 4) == selected && card_high_speed == selected);
            CHECK("clock divider from 100/200 MHz base", ((reg_c1 >> 8) & 0xff)
                  == (uint32_t)(base * 1000000u / (2 * (selected ? SD_HS_HZ : 25000000u))));
            CHECK("no SCR required", !cmd_count[51]);
            if (clock_failed) {
                CHECK("unstable fast clock fails initialization", !drive_size && io_error == ST_TIMEOUT && !(reg_c1 & 4)
                      && !data_commands && !high_speed && !hs_mode_lines);
                snapshot(6, "clock", 1);
                const int n = card_commands;
                CHECK("failed init never transfers sector data", port(0, 1, GUEST_BASE, 0) == ST_TIMEOUT && card_commands == n);
            }
            else {
                CHECK("usable drive for selected or default mode", drive_size == PART_SIZE && !io_error);
                CHECK("mode selection produces no failure record", diagnostics == 0);
                CHECK("mode selection console line", selected ? hs_mode_lines == 1 : SD_HIGH_SPEED
                      ? unsupported_lines == 1 : disabled_lines == 1);
                CHECK("data uses selected mode", port(0, 8, GUEST_BASE, 0) == ST_OK
                      && !memcmp(guest, &card[PART_START * 512], 4096));
            }
            if (selected) {
                CHECK("card confirmation then wait then host then clock", confirmed_at && hs_enabled_at >= confirmed_at + 10000
                      && (clock_failed || hs_clock_at >= hs_enabled_at));
                CHECK("one check and one switch", switch_checks == 1 && switch_sets == 1);
            }
            else if (!SD_HIGH_SPEED)
                CHECK("disabled mode never issues switch CMD6 (ACMD6 still sets width)", !switch_commands && cmd_count[6] == 1);
            else {
                CHECK("unsupported response never enables host HS", !hs_enables && !hs_clocks && !(reg_status & 2));
                CHECK("unsupported check avoids switch", switch_checks == 1
                      && switch_sets == (mode == 3 || mode == 5 || mode == 6));
            }
            reads_are_passive();
        }
    }
    puts("group 24: CMD6 fields, unsupported/refused/disabled modes, 100/200 MHz dividers and switch ordering");

    /* 25. Only a pure illegal-command R1 is optional; transport and mixed R1 errors fail initialization. */
    for (int which = 1; which <= 2; which++) {
        for (int word = 0; word <= 16; word += 8) {
            for (int silent = 0; silent <= 1; silent++) {
                fresh(1); switch_fault_at = which; switch_fault_word = word; switch_fault_silent = silent;
                const uint64_t t = clock_us;
                init();
                if (SD_HIGH_SPEED) {
                    CHECK("bad/short switch status never accepted", !drive_size && io_error == (silent ? ST_TIMEOUT : ST_IO)
                          && !hs_enables && !hs_mode_lines && !data_commands);
                    CHECK("short status deadlines bounded", clock_us - t < (word ? 5100000u : 2100000u));
                    CHECK("bad switch status diagnosed once", diagnostics == 1 && !diagnostic_mismatch);
                }
                else CHECK("disabled mode has no short transfers", drive_size == PART_SIZE && !switch_commands && !diagnostics);
            }
        }
        fresh(1); r1_index = 6; r1_arg = which == 1 ? 0x00fffff1 : 0x80fffff1;
        r1_times = 1; r1_error = (1u << 22) | (1u << 19);
        init();
        CHECK("illegal plus real R1 error is fatal", SD_HIGH_SPEED ? !drive_size && io_error == ST_CARD && diagnostics == 1
              : drive_size == PART_SIZE && !diagnostics);
    }
    fresh(1); no_cmd6 = 1; reset_fail = 2; init();
    CHECK("unsupported CMD6 with stuck host line fails cleanly", SD_HIGH_SPEED ? !drive_size && io_error == ST_TIMEOUT
          && diagnostics == 1 && !data_commands : drive_size == PART_SIZE);
    for (int refused = 0; refused <= 1; refused++) {
        fresh(1); reset_fail = 2;
        if (refused) switch_selected = 15; else switch_support = 0;
        init();
        CHECK("completed unsupported status needs no host reset", drive_size == PART_SIZE && !line_resets && !diagnostics);
    }
    puts("group 25: short CMD6 data errors/silence/truncation, mixed R1 errors and unsupported cleanup failure");

    /* 26. Controller data timeout/CRC/end-bit downgrades; read replay is at 25MHz, writes never replay. */
    for (int bit = 20; bit <= 22; bit++) {
        for (int count = 1; count <= 8; count += 7) {
            for (int write = 0; write <= 1; write++) {
                fresh(1); init();
                const int switched = switch_commands;
                data_error_bits = 1u << bit;
                fail_at = data_commands + 1; fail_block = count > 1 ? 3 : 1;
                CHECK("data error follows existing read/write rules", port(10, count, GUEST_BASE, write)
                      == (write ? (bit == 20 ? ST_TIMEOUT : ST_IO) : ST_OK));
                if (write) {
                    CHECK("failed write does not replay or recover early", write_commands == 1 && pending && !line_resets
                          && !fallback_lines && high_speed_failed == !!SD_HIGH_SPEED);
                    reads_are_passive();
                    CHECK("next read recovers failed write", port(10, count, GUEST_BASE, 0) == ST_OK);
                }
                CHECK("recovered read is exact", !memcmp(guest, &card[(PART_START + 10) * 512], count * 512));
                CHECK("recovery returned host and card to 25MHz", !card_high_speed && !(reg_c0 & 4)
                      && clock_hz(reg_c1) == 25000000 && !high_speed);
                CHECK("one fallback line and no new switch", fallback_lines == !!SD_HIGH_SPEED && switch_commands == switched);
                CHECK("no write replay", write_commands == write);
                CHECK("later read stays at default speed", port(20, 8, GUEST_BASE, 0) == ST_OK && switch_commands == switched);
                CHECK("later write stays at default speed", port(30, 8, GUEST_BASE, 1) == ST_OK && write_commands == write + 1);
                fail_at = data_commands + 1; fail_block = 2;
                CHECK("second recovery still uses 25MHz", port(20, 8, GUEST_BASE, 0) == ST_OK && !card_high_speed
                      && switch_commands == switched && fallback_lines == !!SD_HIGH_SPEED);
                const int n = card_commands;
                SDReset();
                CHECK("reset clears speed failure without commands", card_commands == n && !high_speed_failed);
                init();
                CHECK("reset permits high speed again", high_speed == !!SD_HIGH_SPEED && card_high_speed == !!SD_HIGH_SPEED
                      && switch_commands == switched + (SD_HIGH_SPEED ? 2 : 0));
            }
        }
    }
    puts("group 26: high-speed data errors downgrade once, read replay at 25 MHz, deferred writes, reset re-enables");

    /* 26b. The first sector read right after the 50 MHz switch fails (data CRC/timeout/end bit):
       the card is brought up again at 25 MHz instead of being reported absent (GitHub issue #1). */
    for (int bit = 20; SD_HIGH_SPEED && bit <= 22; bit++) {
        fresh(1); init();
        const int mbr = data_commands;                      /* the last data command of a clean bring-up */
        fresh(1);
        data_error_bits = 1u << bit;
        fail_at = mbr; fail_block = 1;
        init();
        CHECK("card found after a failed first read at high speed", drive_size == PART_SIZE);
        CHECK("second bring-up: card back at default speed", !card_high_speed);
        CHECK("second bring-up: host HS off and 25 MHz", !(reg_c0 & 4) && clock_hz(reg_c1) == 25000000 && !high_speed);
        CHECK("second bring-up: one fallback line", high_speed_failed && fallback_lines == 1);
        CHECK("reads after the fallback are exact", port(10, 8, GUEST_BASE, 0) == ST_OK
              && !memcmp(guest, &card[(PART_START + 10) * 512], 8 * 512));
    }
    puts("group 26b: failed first read after the high-speed switch falls back to 25 MHz during init");

#ifndef BCM2712   /* Pi 4 only: the Pi 5 has a fixed SD source and no mailbox (PI5_SD_CLOCK) */
    /* 26c. The 68k brcm-emmc.device retunes EMMC2 from 100 to 250 MHz after SDInit sampled it; the divider
       must come from the rate at takeover (0.1.0-0.2.1 ran the card 2.5 times too fast: AmiPi603 issue #1). */
    fresh(1); model_base_clock = 250000000; init();
    {   /* 250 MHz has no divider for exactly 50 MHz: the nearest rate at or below the request counts */
        const uint32_t want = SD_HIGH_SPEED ? SD_HS_HZ : 25000000u, got = clock_hz(reg_c1);
        CHECK("divider from the clock at takeover", drive_size == PART_SIZE && clock_refreshed
              && got <= want && got > want / 2);
    }
    CHECK("read at the refreshed clock is exact", port(10, 8, GUEST_BASE, 0) == ST_OK
          && !memcmp(guest, &card[(PART_START + 10) * 512], 8 * 512));
    SDReset(); model_mailbox_busy = 1; init();   /* mailbox busy on a later bring-up: keep the refreshed rate */
    CHECK("busy mailbox after a refresh keeps the last rate", drive_size == PART_SIZE
          && base_clock == 250000000);
    fresh(1); clock_refreshed = 0; init();
    CHECK("no rate ever read: the card stays down instead of guessing", !drive_size && io_error == ST_IO);
    clock_refreshed = 0; model_mailbox_busy = 0;
    /* A Pi 4 Model B reported 250000496 Hz (AmiPi603 issue #1, 0.2.3): a PLL rate is not a round number */
    fresh(1); model_base_clock = 250000496; init();
    CHECK("a rate just above 250 MHz is accepted", drive_size == PART_SIZE && base_clock == 250000496
          && clock_hz(reg_c1) <= (SD_HIGH_SPEED ? SD_HS_HZ : 25000000u));
    clock_refreshed = 0;
    puts("group 26c: EMMC2 clock re-read at takeover, busy mailbox fallback");
#endif

    /* 27. Command/R1 errors and software silence are not controller data faults. */
    for (int kind = 0; kind < 4; kind++) {
        fresh(1); init();
        if (kind == 0) { fail_at = data_commands + 1; fail_block = 0; } /* command CRC */
        if (kind == 1) { fail_at = data_commands + 1; fail_block = 2; fail_silent = 1; }
        if (kind == 2) { fail_at = data_commands + 1; fail_done = 1; } /* auto CMD12 error */
        if (kind == 3) { r1_index = 18; r1_times = 1; r1_error = 1u << 19; }
        CHECK("non-data error still permits read replay", port(0, 8, GUEST_BASE, 0) == ST_OK);
#if SD_READ_RECOVERY
        if (kind == 0 || kind == 2) {
            CHECK("read CRC and Auto CMD12 lower clock once", !high_speed &&
                  clock_hz(reg_c1) == (SD_HIGH_SPEED ? 25000000u : 12500000u));
            continue;
        }
#endif
        CHECK("non-data error does not blacklist HS", !high_speed_failed && !fallback_lines && high_speed == !!SD_HIGH_SPEED
              && switch_commands == (SD_HIGH_SPEED ? 4 : 0));
    }
    fresh(1); init(); controller_index = 13; controller_error = 1u << 21;
    CHECK("late data CRC reported after write", port(0, 8, GUEST_BASE, 1) == ST_IO
          && high_speed_failed == !!SD_HIGH_SPEED && write_commands == 1);
    controller_index = -1;
    CHECK("late write error recovers at 25MHz without replay", port(0, 8, GUEST_BASE, 0) == ST_OK
          && clock_hz(reg_c1) == 25000000 && write_commands == 1 && fallback_lines == !!SD_HIGH_SPEED);
    puts("group 27: downgrade error classification and late write error");
}

/* Two real threads, deterministically interleaved at clock reads outside MMIO critical sections.
   Only one runs the scripted controller at a time; mutex handoffs also publish its ordinary fields.
   force=1 parks core 3 until cancellation, force=2 until the entire reset deadline has elapsed. */
static pthread_mutex_t reset_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reset_cond = PTHREAD_COND_INITIALIZER;
static pthread_t reset_thread, reset_joiner;
static int join_reset, join_started;
static _Thread_local int reset_core;
static int board_delayed;
static int reset_point, reset_force, reset_turn, reset_triggered, reset_finished, reset_owner_done;
static int closure_checked, early_resume_closed, reset_data_start, reset_mmio_done;
static uint64_t reset_started, reset_finished_at;

static void reset_yield(int turn)
{
    pthread_mutex_lock(&reset_mutex);
    reset_turn = turn;
    pthread_cond_broadcast(&reset_cond);
    while (reset_turn == turn && !reset_finished)
        pthread_cond_wait(&reset_cond, &reset_mutex);
    pthread_mutex_unlock(&reset_mutex);
}

static int reset_at_point(void)
{
    switch (reset_point) {
        case 0: return 1;                       /* before the data command */
        case 1: return !short_data && data_left > 0 && data_left < (reg_blk >> 16);
        case 2: return data_commands > reset_data_start && phase && !strcmp(phase, "data-done");
        case 3: return status_polls > 0 && active_cmd == 13;
        case 4: return phase && !strcmp(phase, "line-reset");
        case 5: return active_cmd == 8;          /* lazy initialization, before RCA */
    }
    return 0;
}

static void reset_tick(void)
{
    if (reset_core) {
        if ((gate() & SD_CLOSED) && !closure_checked) {
            const int n = card_commands, m = mmio_accesses;
            closure_checked = 1;
            while (join_reset && !__atomic_load_n(&join_started, __ATOMIC_ACQUIRE))
                asm volatile("yield");
            CHECK("closed read and write commands fail", SDPort(0, 4, 1, 1) == ST_IO
                  && SDPort(0, 4, 1, 2) == ST_IO && SDPort(0, 4, 0, 0) == ST_IO);
            SDPort(4, 4, 1, 0); SDPort(0x18, 4, 1, 1);
            CHECK("closed commands, trace and status do not touch controller", card_commands == n && mmio_accesses == m);
            CHECK("closed legacy parameters never read cleanup-owned fields", !SDPort(4, 4, 0, 0)
                  && !SDPort(8, 4, 0, 0) && !SDPort(12, 4, 0, 0) && !SDPort(0x20, 4, 0, 0));
            SDResume();
            CHECK("release before quiescence cannot reopen", gate() & SD_CLOSED);
        }
        if (reset_owner_done || reset_force == 2 || (reset_force == 1 && !(gate() & SD_ABORT))) return;
        reset_yield(0);
    }
    else {
        if (!reset_triggered && reset_at_point()) { reset_triggered = 1; reset_started = clock_us; }
        if (reset_triggered && !reset_finished) reset_yield(1);
    }
}

static void *reset_worker(void *arg)
{
    (void)arg;
    reset_core = 1;
    pthread_mutex_lock(&reset_mutex);
    while (!reset_turn) pthread_cond_wait(&reset_cond, &reset_mutex);
    pthread_mutex_unlock(&reset_mutex);
    SDQuiesce();
    reset_finished_at = clock_us;
    reset_mmio_done = mmio_accesses;
    if (reset_force == 2) {
        SDResume();
        early_resume_closed = !!(gate() & SD_CLOSED);
        if (board_delayed) {
            ModelPPCReset(0); ModelPPCReset(1); ModelService(board_delayed == 2);
            CHECK("isolated release cannot bypass delayed BUSY worker", !ModelBoardWord(BR_RUN));
        }
    }
    pthread_mutex_lock(&reset_mutex);
    reset_finished = 1; reset_turn = 0;
    pthread_cond_broadcast(&reset_cond);
    pthread_mutex_unlock(&reset_mutex);
    return NULL;
}

/* A second reset source may arrive while the first is waiting for core 3. It only joins the closure. */
static void *join_worker(void *arg)
{
    (void)arg;
    while (!(gate() & SD_CLOSED)) asm volatile("yield");
    __atomic_store_n(&join_started, 1, __ATOMIC_RELEASE);
    SDQuiesce();
    return NULL;
}

static void arm_reset(int point, int force)
{
    reset_point = point; reset_force = force; reset_data_start = data_commands;
    reset_turn = reset_triggered = reset_finished = reset_owner_done = closure_checked = early_resume_closed = 0;
    reset_started = reset_finished_at = 0;
    join_reset = point == 1 && force == 1;
    join_started = 0;
    if (join_reset && pthread_create(&reset_joiner, NULL, join_worker, NULL)) abort();
    reset_enabled = 1;
    if (pthread_create(&reset_thread, NULL, reset_worker, NULL)) abort();
}

static void finish_reset(void)
{
    reset_owner_done = 1;
    CHECK("reset point reached", reset_triggered);
    if (!reset_triggered) { reset_triggered = 1; reset_started = clock_us; }
    if (!reset_finished) reset_yield(1);
    if (pthread_join(reset_thread, NULL)) abort();
    if (join_reset) {
        if (pthread_join(reset_joiner, NULL)) abort();
        CHECK("concurrent reset caller joined quiescence", join_started && (gate() & SD_QUIET));
    }
    reset_enabled = 0;
    CHECK("no MMIO from the late port owner after quiescence", mmio_accesses == reset_mmio_done);
    CHECK("reset deadlines", reset_finished_at - reset_started <= SD_RESET_WAIT_US + SD_RESET_CLEANUP_US + 2000);
    CHECK("closed and quiescent with no port owner", (gate() & (SD_CLOSED | SD_QUIET | SD_BUSY)) == (SD_CLOSED | SD_QUIET));
    CHECK("controller idle after reset", !(reg_status & 3) && !(reg_c1 & RESET_LINES) && !data_left);
    CHECK("card not mid-multiblock", !card_multiblock);
    CHECK("only completion CMD13 / abort CMD12 allowed after closure", !closed_commands);
}

static void next_session(void)
{
    const int starts = host_default_seen, switches = switch_commands;
    int n = card_commands, m = mmio_accesses;
    SDQuiesce();
    CHECK("repeated reset joins completed closure without I/O", n == card_commands && m == mmio_accesses);
    SDResume();
    CHECK("release forgets state without I/O", !gate() && !tried && !drive_size && !high_speed_failed
          && n == card_commands && m == mmio_accesses);
    fail_at = fail_at2 = fail_block = fail_done = fail_silent = 0;
    busy_polls = never_ready = 0;
    memset(guest, 0xee, sizeof(guest));
    CHECK("new PPC session reads successfully", port(23, 8, GUEST_BASE + 11, 0) == ST_OK);
    CHECK("new PPC session exact data and guards", !memcmp(guest + 11, card + (PART_START + 23) * 512, 4096)
          && guest[10] == 0xee && guest[4107] == 0xee);
    CHECK("new session initializes and renegotiates speed", host_default_seen == starts + 1
          && switch_commands == switches + 2 * !!SD_HIGH_SPEED && high_speed == !!SD_HIGH_SPEED);
}

static void reset_tests(void)
{
    fresh(1);
    SDPort(0, 4, 0, 0); SDPort(0x14, 4, 0, 0);
    {
        const int n = mmio_accesses;
        const uint64_t t = clock_us;
        SDQuiesce(); SDResume();
        CHECK("unused session: reset has no MMIO, clock read or state change", n == mmio_accesses && clock_us == t && !gate());
    }
    fresh(1); init();
    SDQuiesce();
    CHECK("idle reset closes port and forgets software", !tried && !drive_size && !rca && (gate() & SD_QUIET));
    CHECK("closed port refuses commands without lazy init", SDPort(0, 4, 1, 1) == ST_IO && !tried);
    next_session();
    puts("group 28: unused/idle reset, closed admission, idempotence, next-session high speed");

    for (int write = 0; write < 2; write++) {
        for (int point = 0; point <= 4; point++) {
            if (point == 3 && !write) continue;
            fresh(1); init();
            SDPort(4, 4, 1, 5); SDPort(8, 4, 1, 8); SDPort(12, 4, 1, GUEST_BASE);
            if (point == 3) busy_polls = 3;
            if (point == 4) {
                /* A prior failed write leaves pending recovery at the next command. */
                fail_at = data_commands + 1; fail_block = 2;
                CHECK("setup deferred recovery", SDPort(0, 4, 1, 2) != ST_OK);
                fail_at = fail_block = 0;
            }
            const int writes = write_commands, reads = cmd_count[18];
            arm_reset(point, 0);
            const uint32_t result = SDPort(0, 4, 1, write ? 2 : 1);
            finish_reset();
            CHECK("finish in time has no forced diagnostic", !forced_reads && !forced_writes);
            if (point >= 1 && point <= 3) {
                CHECK("accepted transfer finishes successfully", result == ST_OK);
                CHECK("completed data exact", !memcmp(guest, card + (PART_START + 5) * 512, 4096));
            }
            else CHECK("closure before data/recovery forbids new transfer", result != ST_OK);
            CHECK("no reset write/read replay", write_commands - writes <= write && cmd_count[18] - reads <= !write);
            next_session();
        }
    }
    fresh(1);
    arm_reset(5, 0);
    SDPort(4, 4, 1, 0);                       /* covers initialization outside a data command */
    finish_reset(); next_session();
    puts("group 29: reset before command, mid-read/write, completion, CMD13, recovery and lazy init");

    for (int force = 1; force <= 2; force++) {
        for (int write = 0; write < 2; write++) {
            for (int point = 1; point <= 4; point++) {
                if (point == 3 && !write) continue;
                fresh(1); init();
                SDPort(4, 4, 1, 5); SDPort(8, 4, 1, 8); SDPort(12, 4, 1, GUEST_BASE);
                if (point == 3) busy_polls = 3;
                if (point == 4) {
                    fail_at = data_commands + 1; fail_block = 2;
                    CHECK("setup forced recovery", SDPort(0, 4, 1, 2) != ST_OK);
                    fail_at = fail_block = 0;
                }
                const int writes = write_commands, reads = cmd_count[18];
                arm_reset(point, force);
                const uint32_t result = SDPort(0, 4, 1, write ? 2 : 1);
                finish_reset();
                CHECK("cut command never succeeds", result != ST_OK);
                CHECK("forced diagnostic exactly once, correct direction", forced_writes == write && forced_reads == !write);
                CHECK("no forced write/read replay", write_commands - writes <= write && cmd_count[18] - reads <= !write);
                if (!write) {
                    int clean = 1;
                    for (int i = 0; i < 4096; i++) clean &= guest[i] == 0xee;
                    CHECK("cut read publishes no data", clean);
                }
                if (force == 2) CHECK("unacknowledged owner keeps admission closed at release", early_resume_closed);
                next_session();
            }
        }
    }
    puts("group 30: forced cancellation, late owner, joined resets, idle card, no replay/publication");

    /* The card itself is slow: no simulated scheduling stall. Completion would outlive the 5s reset budget. */
    for (int write = 0; write < 2; write++) {
        fresh(1); init();
        SDPort(4, 4, 1, 5); SDPort(8, 4, 1, 8); SDPort(12, 4, 1, GUEST_BASE);
        delay_at = data_commands + 1; block_delay_us = 150000; done_delay_us = 8000000;
        arm_reset(1, 0);
        const uint32_t result = SDPort(0, 4, 1, write ? 2 : 1);
        finish_reset();
        CHECK("slow card completion cut at reset deadline", result != ST_OK
              && forced_writes == write && forced_reads == !write && write_commands == write);
        CHECK("slow card reset used 5s budget", reset_finished_at - reset_started >= SD_RESET_WAIT_US);
        next_session();
    }
    /* A finished write can leave a card which never reports ready; cleanup still has only one second. */
    fresh(1); init();
    never_ready = 1;
    CHECK("setup unknown final write status", port(5, 1, GUEST_BASE, 1) == ST_TIMEOUT);
    {
        const uint64_t t = clock_us;
        SDQuiesce();
        CHECK("cleanup CMD13 shares the one-second deadline", clock_us - t <= SD_RESET_CLEANUP_US + 2000);
        CHECK("no write in flight means no unknown-write diagnostic", forced_reads == 1 && !forced_writes);
        CHECK("failed cleanup still forces idle controller", !(reg_status & 3) && !(reg_c1 & RESET_LINES) && !data_left);
    }
    next_session();
    fresh(1); init(); reset_fail = 2;
    {
        const uint64_t t = clock_us;
        SDQuiesce();
        CHECK("stuck controller reset is bounded and stays closed", clock_us - t <= SD_RESET_CLEANUP_US + 2000
              && (gate() & SD_STUCK));
        const int n = mmio_accesses;
        SDResume();
        CHECK("stuck controller cannot be rebound", SDPort(0, 4, 1, 1) == ST_IO && mmio_accesses == n);
    }
    puts("group 31: slow-card deadlines, bounded failing CMD13/line-reset cleanup, stuck controller stays closed");

}

/* A distinct worker pthread, not a synchronous mock of the command write. The
   existing reset scheduler can stop this worker in the same controller phases. */
static pthread_t sd_worker_thread;
static pthread_mutex_t worker_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t worker_cond = PTHREAD_COND_INITIALIZER;
static int worker_go, worker_finished, worker_claims, worker_paused, monitor_enabled;

static int hook_action, hook_point;
static pthread_t copy_reset_thread;
static int copy_reset_arrived;


static void monitor_tick(void)
{
    if (!on_sd_worker || !monitor_enabled || __atomic_load_n(&sd_copy_lock, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&worker_mutex);
    monitor_enabled = 0; worker_paused = 1;
    pthread_cond_broadcast(&worker_cond);
    while (worker_paused) pthread_cond_wait(&worker_cond, &worker_mutex);
    pthread_mutex_unlock(&worker_mutex);
}
static void *copy_reset(void *arg)
{
    (void)arg;
    SDQuiesce();
    return NULL;
}

static void *host_sd_worker(void *arg)
{
    (void)arg;
    on_sd_worker = 1;
    pthread_mutex_lock(&worker_mutex);
    while (!worker_go) pthread_cond_wait(&worker_cond, &worker_mutex);
    pthread_mutex_unlock(&worker_mutex);
    worker_claims = SDWorkerStep();
    if (reset_enabled) finish_reset();
    pthread_mutex_lock(&worker_mutex);
    worker_finished = 1;
    pthread_cond_broadcast(&worker_cond);
    pthread_mutex_unlock(&worker_mutex);
    return NULL;
}

static void start_worker(void)
{
    worker_go = worker_finished = worker_claims = worker_paused = 0;
    if (pthread_create(&sd_worker_thread, NULL, host_sd_worker, NULL)) abort();
}
static void run_worker(void)
{
    pthread_mutex_lock(&worker_mutex);
    worker_go = 1;
    pthread_cond_broadcast(&worker_cond);
    while (!worker_finished) {
        if (worker_paused) {
            const int n = card_commands, m = mmio_accesses;
            const uint32_t lba = SDPort(4, 4, 0, 0), count = SDPort(8, 4, 0, 0);
            CHECK("poll model reached active worker", slot_state() == RUNNING && (gate() & SD_BUSY));
            for (unsigned off = 0; off <= 0x40; off += 4) SDPort(off, 4, 0, 0);
            SDPort(4, 4, 1, 999); SDPort(8, 4, 1, 1); SDPort(0x18, 4, 1, 55);
            CHECK("active legacy command rejected", SDPort(0, 4, 1, 1) == ST_BUSY);
            SDPort(0x38, 4, 1, 1); SDPort(0x3c, 4, 1, 1);
#if PPC_PERF
            const uint32_t saved = perf_n[0];
            SDPerf();
            CHECK("perf dump never reads/zeros active counters", perf_n[0] == saved);
#endif
            CHECK("active polling/control cannot touch controller or clear BUSY", n == card_commands && m == mmio_accesses
                  && (gate() & SD_BUSY) && batch.lba == lba && batch.count == count);
            worker_paused = 0;
            pthread_cond_broadcast(&worker_cond);
        }
        if (!worker_finished) pthread_cond_wait(&worker_cond, &worker_mutex);
    }
    pthread_mutex_unlock(&worker_mutex);
    if (pthread_join(sd_worker_thread, NULL)) abort();
}
static uint32_t ar(uint32_t offset) { return SDPort(offset, 4, 0, 0); }
static uint32_t aw(uint32_t offset, uint32_t value) { return SDPort(offset, 4, 1, value); }
static void async_setup(int initialized)
{
    fresh(1);
    if (initialized) init();
    SDInit(0);
    SDWorkerReady(1);
    CHECK("async capability only with initialized ready worker", ar(0x24) == (SD_ASYNC ? 0x53440103u : 0));
}
static void params(uint32_t id, uint32_t lba, uint32_t count, uint32_t address)
{
    aw(0x28, id); aw(4, lba); aw(8, count); aw(12, address);
}
static void complete_worker(void)
{
    start_worker(); run_worker();
    CHECK("exactly one worker claim", worker_claims == 1 && SDWorkerStep() == 0);
}
static void async_hook(int point)
{
    if (point == 7 && __atomic_load_n(&copy_reset_arrived, __ATOMIC_ACQUIRE) == 1) {
        __atomic_store_n(&copy_reset_arrived, 2, __ATOMIC_RELEASE);
        return;
    }
    if (point != hook_point || !hook_action) return;
    const int action = hook_action;
    hook_action = 0;
    if (action == 1) run_worker();
    if (action == 2) {
        /* Finish the close with a delayed preparation/collection owner. */
        arm_reset(0, 2);
        reset_triggered = 1; reset_started = clock_us;
        reset_yield(1);
    }
    if (action == 3) SDQuiesce(); /* completion published but cause not yet sampled */
    if (action == 5) { SDQuiesce(); SDResume(); }
    if (action == 4) {
        __atomic_store_n(&copy_reset_arrived, 1, __ATOMIC_RELEASE);
        if (pthread_create(&copy_reset_thread, NULL, copy_reset, NULL)) abort();
        while (__atomic_load_n(&copy_reset_arrived, __ATOMIC_ACQUIRE) != 2) asm volatile("yield");
        CHECK("copy lock prevents closure before complete copy", __atomic_load_n(&sd_copy_lock, __ATOMIC_ACQUIRE) && !(gate() & SD_CLOSED));
    }
}

static void async_tests(void)
{
    fresh(1);
    CHECK("worker absent advertises no async", ar(0x24) == (SD_ASYNC ? 0x53440100u : 0));
    SDWorkerReady(1);
    CHECK("worker before boot handshake cannot advertise or touch controller", ar(0x24) == (SD_ASYNC ? 0x53440100u : 0)
          && SDWorkerStep() == 0 && !mmio_accesses);
    SDInit(0); SDWorkerReady(0);
    CHECK("logger wins core 1", !(ar(0x24) & 1));
    if (!SD_ASYNC) {
        CHECK("async-off unknown registers stay zero", !ar(0x2c) && !ar(0x40));
        CHECK("async-off unknown opcode stays range", aw(0, 0x101) == ST_RANGE);
        puts("group 32: async-off legacy ABI and logger/worker fallback");
        return;
    }
    CHECK("logger path rejects async without card I/O", aw(0, 0x101) == ST_RANGE && !mmio_accesses);
    async_setup(0);
    aw(0x18, 123);
    CHECK("legacy boot trace still initializes with worker ready", tried && ar(0x10) == PART_SIZE);
    CHECK("legacy read remains synchronous with worker ready", port(0, SD_MAX_SECTORS, GUEST_BASE, 0) == ST_OK
          && !memcmp(guest, card + PART_START * 512, SD_MAX_SECTORS * 512));
    CHECK("legacy write remains synchronous with worker ready", port(0, SD_MAX_SECTORS, GUEST_BASE, 1) == ST_OK
          && ar(0x2c) == IDLE && SDWorkerStep() == 0 && !async_used);
    async_setup(0);
    const int boot_commands = card_commands;
    params(1, 10, SD_MAX_SECTORS, GUEST_BASE + 19);
    CHECK("parameter and new-control writes do not initialize", card_commands == boot_commands && !tried);
    missing_page = GUEST_BASE + 4096;
    CHECK("missing submit page retries with no commands", aw(0, 0x101) == ST_RETRY
          && ar(0x20) == missing_page && ar(0x2c) == IDLE && !(gate() & SD_BUSY) && !ar(0x38));
    missing_page = 0xffffffff;
    const uint32_t bad_counts[] = {0, SD_MAX_SECTORS + 1};
    for (unsigned i = 0; i < sizeof(bad_counts)/sizeof(bad_counts[0]); i++) {
        aw(8, bad_counts[i]); CHECK("count rejection", aw(0, 0x101) == ST_RANGE);
    }
    aw(8, 1); aw(4, 0xffffffff); CHECK("LBA wrap rejection", aw(0, 0x101) == ST_RANGE);
    aw(4, 0); aw(12, 0xffffff00); CHECK("EA wrap rejection", aw(0, 0x101) == ST_RANGE);
    aw(12, GUEST_BASE);
    aw(0x28, 0); CHECK("zero ID rejected", aw(0, 0x101) == ST_RANGE);
    aw(0x28, 0x80000001); CHECK("31-bit ID required", aw(0, 0x101) == ST_RANGE);
    CHECK("all immediate rejections have no controller or IRQ work", card_commands == boot_commands && !ar(0x38));
    CHECK("collect idle rejected", aw(0, 0x103) == ST_RANGE);
    puts("group 32: worker/logger/boot handshake, no-I/O preflight rejection and fixed ABI");

    /* First write initializes on core 1: CMD6/MBR must preserve staged payload. */
    async_setup(0);
    for (unsigned i = 0; i < SD_MAX_SECTORS * 512; i++) guest[19 + i] = (uint8_t)(i * 13 + 7);
    uint8_t expected[SD_MAX_SECTORS * 512];
    memcpy(expected, guest + 19, sizeof(expected));
    params(1, 10, SD_MAX_SECTORS, GUEST_BASE + 19); aw(0x38, 1);
    CHECK("async write accepted without discovery", aw(0, 0x102) == ST_ACCEPTED && !tried && !card_commands);
    CHECK("queued write owns gate", ar(0x2c) == QUEUED && (gate() & (SD_BUSY | SD_WRITE)) == (SD_BUSY | SD_WRITE));
    CHECK("WAIT gives up on a request nobody runs: the state, no controller work", ar(0x44) == QUEUED && !card_commands);
    aw(4, 999); aw(8, 1); aw(12, GUEST_BASE); aw(0x28, 2); aw(0x18, 123);
    CHECK("frozen parameters while queued", ar(4) == 10 && ar(8) == SD_MAX_SECTORS && ar(12) == GUEST_BASE + 19 && ar(0x28) == 1);
    CHECK("duplicate submit and mixed legacy reject busy", aw(0, 0x101) == ST_BUSY && aw(0, 1) == ST_BUSY);
    CHECK("collect queued rejected", aw(0, 0x103) == ST_RANGE);
    for (unsigned off = 0; off <= 0x40; off += 4) ar(off);
    CHECK("polling never releases worker ownership", gate() & SD_BUSY);
    memset(guest, 0xee, sizeof(guest));
    const int translations = translate_calls;
    complete_worker();
    { const uint64_t t = clock_us; CHECK("WAIT returns a finished request at once", ar(0x44) == DONE && clock_us - t <= (PPC_PERF ? 100u : 50u)); } /* optional PERF timestamp */
    CHECK("worker never translates guest memory", translate_calls == translations);
    CHECK("write survives deferred init with exact payload", !memcmp(expected, card + (PART_START + 10) * 512, sizeof(expected)));
    CHECK("terminal write after CMD13, retained and interrupting", ar(0x2c) == DONE && ar(0x30) == 1 && ar(0x34) == ST_OK
          && ar(0x38) == 3 && model_sd_irq && !(gate() & SD_BUSY) && status_polls);
    CHECK("worker cannot overwrite submission result", ar(0) == ST_RANGE);
    CHECK("write collect rejected", aw(0, 0x103) == ST_RANGE);
    aw(0x3c, 2); CHECK("wrong retire leaves record", ar(0x30) == 1 && ar(0x38) == 3);
    aw(0x38, 0); CHECK("mask preserves pending", ar(0x38) == 2 && !model_sd_irq);
    aw(0x38, 0xffffffff); CHECK("enable reasserts retained cause", ar(0x38) == 3 && model_sd_irq);
    {   /* an acknowledged request which nobody picks up is interrupted again; an unacknowledged or retired one is not */
        void SDWorkerNudge(void);
        const int commands_before = card_commands;
        SDWorkerNudge(); CHECK("nudge leaves an unacknowledged interrupt alone", ar(0x38) == 3 && model_sd_irq);
        aw(0x38, 0); SDWorkerNudge();
        CHECK("nudge raises the acknowledged, unretired request again, no card work", ar(0x38) == 3 && model_sd_irq
              && ar(0x2c) == DONE && card_commands == commands_before);
    }
    aw(0x3c, 1); aw(0x3c, 1);
    { void SDWorkerNudge(void); SDWorkerNudge(); }
    CHECK("matching retirement idempotently empties slot", ar(0x2c) == IDLE && ar(0x38) == 1 && !ar(0x30) && !model_sd_irq);
    CHECK("retired ID cannot be submitted again", aw(0, 0x102) == ST_RANGE);
    puts("group 33: immutable write, initialization scratch, busy/legacy exclusion, IRQ mask and retirement");

    async_setup(1);
    params(1, 23, SD_MAX_SECTORS, GUEST_BASE + 31);
    start_worker(); hook_point = 3; hook_action = 1;
    CHECK("completion before submit returns still ACCEPTED", aw(0, 0x101) == ST_ACCEPTED && ar(0) == ST_ACCEPTED && ar(0x2c) == DONE);
    CHECK("completion before arm remains pending", ar(0x38) == 2 && !model_sd_irq);
    aw(0x38, 1); CHECK("late arm asserts cause", model_sd_irq);
    CHECK("successful read requires collect before retire", !aw(0x3c, 1) && ar(0x2c) == DONE);
    for (unsigned i = 0; i < sizeof(guest); i++) if (guest[i] != 0xee) { CHECK("read not published by worker", 0); break; }
    /* Replace mappings and destination between submit/collect; all pages must be resolved again. */
    scatter_pages = 1; aw(12, GUEST_BASE + 73); missing_page = GUEST_BASE + 4096;
    CHECK("retargeted collect retries", aw(0, 0x103) == ST_RETRY && ar(0x20) == missing_page && ar(0x2c) == DONE);
    int untouched = 1;
    for (unsigned i = 0; i < sizeof(scattered); i++) untouched &= ((uint8_t *)scattered)[i] == 0xee;
    CHECK("failed collect copies no prefix", untouched);
    missing_page = 0xffffffff;
    CHECK("fresh mapped full-batch collection", aw(0, 0x103) == ST_OK && ar(0x2c) == COLLECTED);
    for (unsigned i = 0; i < SD_MAX_SECTORS * 512; i++) {
        unsigned at = i + 73;
        if (scattered[at / 4096][at & 4095] != card[(PART_START + 23) * 512 + i]) { CHECK("remapped data exact", 0); break; }
    }
    CHECK("second collect cannot republish", aw(0, 0x103) == ST_RANGE);
    aw(0x3c, 1); params(0x7fffffff, 23, 1, GUEST_BASE);
    CHECK("last ID accepted", aw(0, 0x101) == ST_ACCEPTED); complete_worker();
    aw(0x3c, 0xffffffff); CHECK("explicit discard releases uncollected read", ar(0x2c) == IDLE);
    params(1, 23, 1, GUEST_BASE); CHECK("ID wraps to one only after retirement", aw(0, 0x101) == ST_ACCEPTED);
    complete_worker(); aw(0x3c, 0xffffffff);
    CHECK("stale retire after wrap cannot consume new record", ar(0x2c) == DONE && ar(0x30) == 1);
    aw(0x3c, 0x80000001);
    puts("group 34: fast completion, fresh guest mappings, retry/fallback collect, discard, ID wrap");

    /* Retain every existing controller fault group; additionally exercise them through async execution. */
    for (int kind = 0; kind < 9; kind++) for (int write = 0; write < 2; write++) {
        async_setup(1); params(1, 7, 8, GUEST_BASE);
        if (kind <= 2) { fail_at = data_commands + 1; fail_block = 2; data_error_bits = 1u << (20 + kind); }
        if (kind == 3) { fail_at = data_commands + 1; fail_block = 2; fail_silent = 1; }
        if (kind == 4) { r1_index = write ? 25 : 18; r1_times = 2; r1_error = 1u << 19; }
        if (kind == 5) { write_protected = 1; }
        if (kind >= 6) {
            fail_at = data_commands + 1; fail_block = 2;
            if (kind == 6) model_cid[2] ^= 1;
            if (kind == 7) card[0x1be + 8]++;
            if (kind == 8) clock_fail = 1;
        }
        CHECK("fault submission accepted", aw(0, write ? 0x102 : 0x101) == ST_ACCEPTED);
        complete_worker();
        const uint32_t terminal = ar(0x34);
        CHECK("fault retains terminal record", ar(0x2c) == DONE && ar(0x30) == 1 && (ar(0x38) & 2));
        CHECK("accepted status separate from terminal error", ar(0) == ST_ACCEPTED);
        if (write) CHECK("fault write never replayed", write_commands <= 1);
        if (terminal != ST_OK) {
            if (!write) {
                int clean = 1;
                for (int i = 0; i < 4096; i++) clean &= guest[i] == 0xee;
                CHECK("terminal read error never publishes card bytes", clean);
            }
            CHECK("failed read cannot collect", aw(0, 0x103) == ST_RANGE);
            aw(0x3c, 1); CHECK("failed read/write retires without collect", ar(0x2c) == IDLE);
        }
        else if (!write) { CHECK("successful replay collects", aw(0, 0x103) == ST_OK); aw(0x3c, 1); }
        else aw(0x3c, 1);
        if (kind <= 2 && write) {
            /* Recovery discovery shares scratch, not the next staged write. */
            for (int i = 0; i < 4096; i++) guest[i] = (uint8_t)(i ^ 0x59);
            memcpy(expected, guest, 4096);
            params(2, 20, 8, GUEST_BASE);
            CHECK("write accepted before pending recovery", pending && aw(0, 0x102) == ST_ACCEPTED);
            complete_worker();
            CHECK("recovery preserved exact staged bytes", ar(0x34) == ST_OK
                  && !memcmp(expected, card + (PART_START + 20) * 512, 4096) && write_commands == 2);
            aw(0x3c, 2);
        }
    }
    async_setup(0); params(1, PART_SIZE, 1, GUEST_BASE);
    CHECK("unknown capacity can defer range validation", aw(0, 0x101) == ST_ACCEPTED); complete_worker();
    CHECK("discovered range error has no guest data", ar(0x34) == ST_RANGE && guest[0] == 0xee);
    aw(0x3c, 1); params(2, PART_SIZE, 1, GUEST_BASE);
    const int range_commands = card_commands;
    CHECK("known capacity rejects before worker/card", aw(0, 0x101) == ST_RANGE && card_commands == range_commands);
    puts("group 35: async CRC/timeout/R1/protection/CID/slice/clock/range errors, replay rules, recovery payload");

    for (int stage = 0; stage < 3; stage++) {
        async_setup(1); params(1, 3, 8, GUEST_BASE); aw(0x38, 1);
        CHECK("reset setup accepted", aw(0, 0x101) == ST_ACCEPTED);
        if (stage) complete_worker();
        if (stage == 2) CHECK("reset collected setup", aw(0, 0x103) == ST_OK);
        const uint32_t before_epoch = ar(0x40);
        const int before_data = data_commands;
        CHECK("isolated reset requests closure without claiming it", SDRequestReset() && (gate() & SD_RESET_REQUESTED) && !(gate() & SD_CLOSED));
        CHECK("reset requested denies submission and collect", aw(0, 0x101) == ST_IO && aw(0, 0x103) == ST_IO);
        SDQuiesce();
        CHECK("queued/done/collected closure cancels or invalidates", ar(0x2c) == CLOSED && !ar(0x30) && !ar(0x38)
              && !model_sd_irq && !(gate() & SD_BUSY) && SDWorkerStep() == 0 && data_commands == before_data);
        SDResume();
        CHECK("resume advances epoch with empty disabled slot", ar(0x40) == before_epoch + 1 && ar(0x2c) == IDLE && !ar(0x38));
        params(1, 3, 8, GUEST_BASE); CHECK("next session may reuse ID", aw(0, 0x101) == ST_ACCEPTED);
        complete_worker(); CHECK("next session reads exact data", aw(0, 0x103) == ST_OK && !memcmp(guest, card + (PART_START + 3) * 512, 4096));
        aw(0x3c, 1);
    }
    async_setup(1); params(1, 3, 8, GUEST_BASE); aw(0x38, 1);
    CHECK("cause race setup", aw(0, 0x101) == ST_ACCEPTED);
    hook_point = 1; hook_action = 3; complete_worker();
    CHECK("late cause publication recomputes closed state", !model_sd_irq && !ar(0x38) && ar(0x2c) == CLOSED);
    puts("group 36: queued cancellation, retained-slot reset, epoch, requested reset and stale IRQ publication");

    for (int force = 0; force <= 2; force++) for (int write = 0; write < 2; write++) for (int point = 0; point <= 5; point++) {
        if (point == 3 && !write) continue;
        async_setup(point != 5);
        params(1, 5, 8, GUEST_BASE); aw(0x38, 1);
        if (point == 3) busy_polls = 3;
        if (point == 4) {
            fail_at = data_commands + 1; fail_block = 2;
            CHECK("deferred recovery setup", aw(0, 2) != ST_OK);
            fail_at = fail_block = 0;
        }
        CHECK("worker reset setup accepted", aw(0, write ? 0x102 : 0x101) == ST_ACCEPTED);
        start_worker(); arm_reset(point, force); run_worker();
        CHECK("closed worker never publishes completion/IRQ", ar(0x2c) == CLOSED && !ar(0x30) && !model_sd_irq && !ar(0x38));
        if (force) CHECK("forced worker diagnostic once", forced_writes == write && forced_reads == !write);
        else CHECK("cooperative worker no forced diagnostic", !forced_reads && !forced_writes);
        if (!write) {
            int clean = 1; for (int i = 0; i < 4096; i++) clean &= guest[i] == 0xee;
            CHECK("reset read never writes guest", clean);
        }
        if (force == 2) CHECK("delayed worker prevents early resume", early_resume_closed);
        next_session();
    }
    puts("group 37: real worker/reset/joiner interleavings at discovery, recovery, PIO, DATA_DONE and CMD13");

    for (int collection = 0; collection <= 1; collection++) {
        async_setup(1); params(1, 5, SD_MAX_SECTORS, GUEST_BASE);
        if (collection) { CHECK("collect-close setup", aw(0, 0x101) == ST_ACCEPTED); complete_worker(); }
        hook_point = collection ? 4 : 2; hook_action = 2;
        CHECK("closure after preflight forbids entire copy", aw(0, collection ? 0x103 : 0x102) == ST_IO);
        finish_reset();
        CHECK("preflight owner prevented early resume", early_resume_closed);
        int clean = 1; for (unsigned i = 0; i < sizeof(guest); i++) clean &= guest[i] == 0xee;
        CHECK("no guest copy after closure", clean);
        next_session();
    }
    puts("group 38: preparation/collection closure, no late guest copy, full-batch copy ownership");
}

void BPPCDump(void);
static void *board_events(void *diagnostic)
{
    for (int i = 0; i < 10000; i++) {
        if (diagnostic) BPPCDump();
        else { BPPCNetIRQ(1); BPPCNetIRQ(0); }
    }
    return NULL;
}

static void board_tests(void)
{
    if (!SD_ASYNC) return;
    ModelBoardFresh();
    pthread_t irq_thread, dump_thread;
    if (pthread_create(&irq_thread, NULL, board_events, NULL)
        || pthread_create(&dump_thread, NULL, board_events, &irq_thread)) abort();   /* any non-null: the diagnostic producer */
    if (pthread_join(irq_thread, NULL) || pthread_join(dump_thread, NULL)) abort();
    CHECK("diagnostic and IRQ producers cannot lose event increments", ModelBoardWord(BR_EVENT_SEQ) == 30000
          && ModelBoardWord(BR_DUMP_SEQ) == 10000 && !ModelBoardWord(BR_EXT_IRQ));
    for (int first = 0; first < 2; first++) for (int cia = 0; cia < 2; cia++) {
        async_setup(1); params(1, 0, 1, GUEST_BASE); aw(0x38, 1);
        CHECK("board read accepted", aw(0, 0x101) == ST_ACCEPTED); complete_worker();
        BPPCNetIRQ(1); ModelBoardCause(cia);
        CHECK("combined NET/SD/CIA asserts external IRQ", ModelBoardWord(BR_EXT_IRQ));
        CHECK("PORTS byte-low synthesis", BPPCBus(0x00dff01f, 1, 0, 0) & 8);
        CHECK("PORTS word synthesis", BPPCBus(0x00dff01e, 2, 0, 0) & 8);
        CHECK("combined INTENAR/INTREQR longword synthesis", (BPPCBus(0x00dff01c, 4, 0, 0) & 0x40000008) == 0x40000008);
        CHECK("INTENAR word and upper bytes do not gain PORTS", !(BPPCBus(0x00dff01c, 2, 0, 0) & 8)
              && !(BPPCBus(0x00dff01d, 1, 0, 0) & 8) && !(BPPCBus(0x00dff01e, 1, 0, 0) & 8));
        for (int mask = 0; mask < 5; mask++) {
            ModelBoardMask(mask, 1);
            CHECK("guest board masks hide IRQ without consuming SD", !ModelBoardWord(BR_EXT_IRQ) && ar(0x38) == 3);
            ModelBoardMask(mask, 0);
            CHECK("unmask reasserts retained IRQ", ModelBoardWord(BR_EXT_IRQ));
        }
        if (first) BPPCNetIRQ(0); else aw(0x38, 0);
        CHECK("first shared server cannot drop other cause", ModelBoardWord(BR_EXT_IRQ));
        if (first) aw(0x38, 0); else BPPCNetIRQ(0);
        CHECK("both server orders preserve CIA level", ModelBoardWord(BR_EXT_IRQ) == (uint32_t)cia);
        ModelBoardCause(0);
        CHECK("all independent causes dropped", !ModelBoardWord(BR_EXT_IRQ));
        aw(0x38, 1); BPPCNetIRQ(1); aw(0x3c, 0x80000001);
        CHECK("retiring SD cannot consume network", ModelBoardWord(BR_EXT_IRQ) && !model_sd_irq);
        BPPCNetIRQ(0); CHECK("last cause drops line", !ModelBoardWord(BR_EXT_IRQ));
    }
    puts("group 39: production board shared NET/SD/CIA, server orders, byte/word/long reads, guest masks and concurrent event producers");

    for (int held = 0; held <= 1; held++) for (int completed = 0; completed <= 1; completed++) {
        async_setup(1); params(1, 0, 8, GUEST_BASE);
        CHECK("isolated board reset setup", aw(0, 0x102) == ST_ACCEPTED);
        if (completed) complete_worker();
        const uint32_t before = ar(0x40), seq = ModelBoardWord(BR_RESET_SEQ);
        ModelPPCReset(0); ModelPPCReset(1); ModelPPCReset(0); ModelPPCReset(1);
        CHECK("rapid reset/release stays parked and denies admission", !ModelBoardWord(BR_RUN)
              && (gate() & SD_RESET_REQUESTED) && !(gate() & SD_CLOSED) && aw(0, 0x101) == ST_IO);
        ModelService(held);
        CHECK("core 0 quiesces then releases latest reset request", ModelBoardWord(BR_RUN)
              && ModelBoardWord(BR_RESET_SEQ) == seq + 1 && ar(0x40) == before + 1 && ar(0x2c) == IDLE);
        CHECK("old queued batch cannot cross session", SDWorkerStep() == 0 && !model_sd_irq);
        ModelPPCReset(0); ModelPPCReset(1);
        CHECK("unused next session retains direct firmware release", ModelBoardWord(BR_RUN) && !(gate() & SD_RESET_REQUESTED));
    }
    async_setup(1);
    CHECK("legacy setup", port(0, 1, GUEST_BASE, 0) == ST_OK);
    ModelPPCReset(0); ModelPPCReset(1);
    CHECK("legacy-only isolated reset unchanged", ModelBoardWord(BR_RUN) && !(gate() & SD_DENIED));
    async_setup(1); params(1, 0, 8, GUEST_BASE); aw(0x38, 1);
    CHECK("Amiga reset setup", aw(0, 0x101) == ST_ACCEPTED); complete_worker();
    BPPCNetIRQ(1); ModelAmigaReset();
    CHECK("Amiga reset restores master, clears SD only", !ModelBoardWord(BR_RUN) && !model_sd_irq && (gate() & SD_CLOSED));
    for (int held = 0; held <= 1; held++) {
        async_setup(1); params(1, 5, 8, GUEST_BASE);
        CHECK("delayed board release setup", aw(0, 0x102) == ST_ACCEPTED);
        board_delayed = held + 1;
        start_worker(); arm_reset(1, 2); run_worker();
        CHECK("late owner has returned but release is still deferred", !ModelBoardWord(BR_RUN));
        CHECK("housekeeper reasserts deferred service after RESET was cleared", ModelWakeDeferred());
        ModelService(held);
        CHECK("next core0 boundary safely releases after delayed worker", ModelBoardWord(BR_RUN) && ar(0x2c) == IDLE);
        board_delayed = 0;
    }
    puts("group 40: production isolated PPC rapid reset/release, held/running 68k, delayed owner, legacy and INT_MASTER");

    async_setup(1); params(1, 0, 8, GUEST_BASE);
    CHECK("poll worker setup", aw(0, 0x101) == ST_ACCEPTED);
    monitor_enabled = 1; complete_worker();
    CHECK("active poll preserved terminal result", ar(0x2c) == DONE && ar(0x34) == ST_OK);
#if PPC_PERF
    SDPerf();
    CHECK("idle perf dump drains async timing points", !async_n[0] && !async_n[1] && !async_n[2] && !async_n[3] && !async_n[4]);
#endif
    aw(0x3c, 0x80000001);
    for (int collection = 0; collection <= 1; collection++) {
        async_setup(1); params(1, 5, SD_MAX_SECTORS, GUEST_BASE + 11);
        if (collection) { CHECK("copy race setup", aw(0, 0x101) == ST_ACCEPTED); complete_worker(); }
        hook_point = collection ? 6 : 5; hook_action = 4;
        const uint32_t r = aw(0, collection ? 0x103 : 0x102);
        CHECK("copy wins closure atomically", r == (collection ? ST_OK : ST_ACCEPTED));
        if (pthread_join(copy_reset_thread, NULL)) abort();
        __atomic_store_n(&copy_reset_arrived, 0, __ATOMIC_RELEASE);
        CHECK("copy/reset fully quiescent with no IRQ or owner", ar(0x2c) == CLOSED && !(gate() & SD_BUSY) && !model_sd_irq);
        if (collection) CHECK("entire winning collect copied before handoff", !memcmp(guest + 11, card + (PART_START + 5) * 512, SD_MAX_SECTORS * 512));
        else CHECK("staged write canceled before card issue", !write_commands);
        SDResume();
    }
    for (int before = 0; before < 2; before++) {
        async_setup(1); params(1, 0, 1, GUEST_BASE); aw(0x38, 1);
        CHECK("retire race setup", aw(0, 0x102) == ST_ACCEPTED); complete_worker();
        hook_point = before ? 8 : 9; hook_action = before ? 3 : 4;
        aw(0x3c, 1);
        if (!before) {
            if (pthread_join(copy_reset_thread, NULL)) abort();
            __atomic_store_n(&copy_reset_arrived, 0, __ATOMIC_RELEASE);
        }
        CHECK("retire/closure race cannot restore record or cause", ar(0x2c) == CLOSED && !ar(0x30) && !model_sd_irq);
    }
    for (int collection = 0; collection <= 1; collection++) {
        async_setup(1); params(1, 0, 1, GUEST_BASE);
        if (collection) { CHECK("late port unwind setup", aw(0, 0x101) == ST_ACCEPTED); complete_worker(); }
        const uint32_t session = ar(0x40);
        hook_point = 10; hook_action = 5;
        aw(0, collection ? 0x103 : 0x102);
        CHECK("old port unwind cannot overwrite resumed session status", ar(0x40) == session + 1
              && ar(0) == ST_ABSENT && ar(0x2c) == IDLE && !ar(0x30) && !model_sd_irq);
    }
    /* A completed async session with broken line reset can never be reopened. */
    async_setup(1); params(1, 5, 8, GUEST_BASE);
    CHECK("stuck worker setup", aw(0, 0x102) == ST_ACCEPTED);
    start_worker();
    /* Force cleanup failure after a normal completed worker. */
    run_worker(); reset_fail = 2;
    SDQuiesce(); SDResume();
    CHECK("async stuck controller keeps session closed", (gate() & SD_STUCK) && ar(0x2c) == CLOSED && !model_sd_irq);
    puts("group 41: RUNNING register/perf polling, copy/retire-versus-closure, maximum batch and stuck controller");
}

static void wake_tests(void)
{
    if (!SD_ASYNC) return;
    async_setup(1);
#if PPC_PERF
    SDPerf();
#endif
    params(1, 0, 1, GUEST_BASE);
    CHECK("wake test read accepted", aw(0, 0x101) == ST_ACCEPTED);
    const uint64_t start = clock_us;
    CHECK("WAIT does not complete unclaimed work", ar(0x44) == QUEUED);
    CHECK("WAIT obeys configured budget", clock_us - start >= SD_WAIT_US
          && clock_us - start <= SD_WAIT_US + 200);
#if PPC_PERF
    SDWakeObserved(0x1000, 0x8000);
    CHECK("no bridge sample before DONE", !wake_n[0]);
#endif
    complete_worker();
    CHECK("WAIT sees terminal state", ar(0x44) == DONE);
    aw(0x38, 1);
#if PPC_PERF
    SDWakeObserved(0x1000, 0x8000);
    SDWakeObserved(0x2000, 0);
    CHECK("first bridge observation retained", wake_n[0] == 1 && bridge_pc == 0x1000 && bridge_msr == 0x8000);
#endif
#if PPC_PERF
    sd_vector_at = clock_us;
#endif
    aw(0x38, 0);
    clock_us += 6000;
    CHECK("task reads its completion", ar(0x30) == 1 && ar(0x30) == 1);
#if PPC_PERF
    CHECK("one ack and one task sample", wake_n[1] == 1 && wake_n[2] == 1 && wake_us[2] >= 6000 && wake_slow[2] == 1);
    CHECK("WAIT hit and timeout counted", wait_n[0] == 1 && wait_n[1] == 1);
    CHECK("all wake stages seen", wake_seen == 7 && wake_n[3] == 1);
    const uint32_t pickups = async_n[6];
#endif
    aw(0x3c, 2);
#if PPC_PERF
    CHECK("wrong retire is not a pickup", async_n[6] == pickups);
#endif
    CHECK("collect succeeds", aw(0, 0x103) == ST_OK);
    aw(0x3c, 1); aw(0x3c, 1);
#if PPC_PERF
    CHECK("duplicate retirement counted only once", async_n[6] == pickups + 1);
    SDPerf();
    CHECK("wake counters dump and clear", !(wake_n[0] | wake_n[1] | wake_n[2] | wake_n[3] | wake_slow[2] | wait_n[0] | wait_n[1]));
#endif
    params(2, 1, 1, GUEST_BASE);
    CHECK("second read accepted", aw(0, 0x101) == ST_ACCEPTED);
    complete_worker();
    CHECK("polled completion", ar(0x30) == 2);
    clock_us += 6000;
    aw(0, 0x103); aw(0x3c, 2);
#if PPC_PERF
    CHECK("previous IRQ cannot classify polled completion", !wake_n[1] && !wake_n[2]
          && wake_seen == 4 && pickup_slow[2] == 1);
#endif
    puts("group 42: WAIT budget, wake-stage timing, per-request reset and valid-retire-only pickup counters");
}

static void irq_snapshot_tests(void)
{
    if (!SD_ASYNC) return;
#if PPC_PERF
    async_setup(1); params(1, 0, 1, GUEST_BASE); aw(0x38, 1);
    CHECK("snapshot setup accepted", aw(0, 0x101) == ST_ACCEPTED);
    capture_irq = 1; irq_lines = 0;
    const uint32_t seq = ModelBoardWord(BR_EVENT_SEQ);
    const int card_before = card_commands, mmio_before = mmio_accesses;
    const uint32_t gate_before = gate();
    BPPCDump();
    CHECK("every request prints snapshot before publishing dump event", irq_lines == 1
          && irq_snapshot[0] == 1 && irq_snapshot[12] == seq
          && ModelBoardWord(BR_EVENT_SEQ) == seq + 1);
    CHECK("snapshot reports queued enabled slot without changing ownership", irq_snapshot[2] == 1
          && irq_snapshot[3] == QUEUED && irq_snapshot[4] == gate_before && !irq_snapshot[5]
          && gate() == gate_before && card_commands == card_before && mmio_accesses == mmio_before);
    complete_worker(); BPPCDump();
    CHECK("snapshot identifies retained SD cause", irq_snapshot[1] == 2 && irq_snapshot[2] == 3
          && irq_snapshot[3] == DONE && irq_snapshot[6] == 1 && irq_snapshot[7] == 0);
    SDWakeObserved(0x1000, 0x8000); aw(0x38, 0); BPPCDump();
    CHECK("observation and acknowledgement leave no SD board cause", irq_snapshot[1] == 0
          && irq_snapshot[2] == 2 && irq_snapshot[3] == DONE && irq_snapshot[6] == 0);
    CHECK("snapshot test collects", aw(0, 0x103) == ST_OK);
    aw(0x3c, 1); BPPCDump();
    CHECK("retirement clears pending and returns idle", irq_snapshot[1] == 0 && irq_snapshot[2] == 0
          && irq_snapshot[3] == IDLE && irq_snapshot[6] == 0);
    BPPCNetIRQ(1); BPPCDump();
    CHECK("snapshot distinguishes NET from SD", irq_snapshot[1] == 1 && irq_snapshot[2] == 0 && irq_snapshot[6] == 1);
    BPPCNetIRQ(0); ModelBoardCause(1); BPPCDump();
    CHECK("snapshot distinguishes physical IPL from synthetic PORTS", irq_snapshot[1] == 0
          && irq_snapshot[6] == 1 && irq_snapshot[7] == 2 && irq_snapshot[8] == 1);
    ModelBoardMask(0, 1); BPPCDump();
    CHECK("snapshot explains master enable masking", irq_snapshot[6] == 0 && irq_snapshot[7] == 2 && irq_snapshot[8] == 0);
    slot_lock(); BPPCDump(); slot_unlock();
    CHECK("snapshot never waits for a held SD slot lock", irq_snapshot[0] == 1 && irq_snapshot[5] == 1);
    ModelIRQDumpBusy();
    CHECK("busy board snapshot marks board fields invalid without waiting", irq_snapshot[0] == 0 && !irq_snapshot[5]);
    CHECK("each dump has its own diagnostic", irq_lines == 9);
    capture_irq = 0;
#endif
    {   /* Idle passes of core 1 and core 0 take no lock: taking one on every pass starved the PPC core (A1200:
           boot stall; retire writes of 0.8 ms). With the lock held here an offending pass would hang. */
        void ModelServiceLocked(void);
        const int idle = slot_state() != QUEUED;
        slot_lock();
        CHECK("idle worker step leaves the slot lock alone", idle && !SDWorkerStep());
        slot_unlock();
        ModelServiceLocked();
        CHECK("idle board service leaves the board lock alone", 1);
    }
    puts("group 43: per-dump IRQ diagnostics, SD ack/retire, NET/IPL/masks and held-lock snapshots");
}

static void guest_trace_tests(void)
{
    if (!SD_ASYNC) return;
    async_setup(1); params(1, 0, 1, GUEST_BASE);
    for (unsigned i = 0; i < 201; ++i) aw(0x18, 99); /* exhaust ordinary quota */
    CHECK("trace setup queued", aw(0, 0x101) == ST_ACCEPTED);
    const uint32_t before_gate = gate();
    const int before_mmio = mmio_accesses, before_card = card_commands;
    capture_guest_trace = 1; guest_trace_count = 0;
    for (unsigned i = 0; i < 65; ++i) {
        aw(0x18, 0x53570001); aw(0x18, i); aw(0x18, 0xffffffffu); aw(0x18, 0x53570002);
    }
    capture_guest_trace = 0;
    CHECK("wake packets bypass ordinary quota but stop at 64 records", guest_trace_count == 256);
    CHECK("marker-looking payload stays payload", guest_trace_values[0] == 0x53570001
          && guest_trace_values[2] == 0xffffffffu && guest_trace_values[3] == 0x53570002
          && guest_trace_values[253] == 63);
    CHECK("active trace does not touch controller or slot ownership", gate() == before_gate
          && slot_state() == QUEUED && mmio_accesses == before_mmio && card_commands == before_card);
    complete_worker(); aw(0, 0x103); aw(0x3c, 1);
    puts("group 44: bounded wake trace after ordinary quota, active-slot delivery without card access");
}

int main(void)
{
    /* 1. card starts and partition type 0x76 is visible */
    fresh(1);
    CHECK("port signature", SDPort(0x14, 4, 0, 0) == 0x41505344);
    CHECK("read signature without card commands", card_commands == 0);
    init();
    CHECK("disk size equals partition size", SDPort(0x10, 4, 0, 0) == PART_SIZE);

    /* 2. read eight sectors into an unaligned buffer across a page boundary */
    CHECK("read", port(10, 8, GUEST_BASE + 4096 - 1001, 0) == ST_OK);
    CHECK("read data", !memcmp(&guest[4096 - 1001], &card[(PART_START + 10) * 512], 8 * 512));
    CHECK("byte before buffer unchanged", guest[4096 - 1002] == 0xee && guest[4096 - 1001 + 8 * 512] == 0xee);

    /* 3. single and multi-sector writes leave neighbours unchanged */
    {
        uint8_t before[512], after[512];
        memcpy(before, &card[(PART_START + 99) * 512], 512);
        memcpy(after, &card[(PART_START + 103) * 512], 512);
        for (int i = 0; i < 3 * 512; i++) guest[100 + i] = (uint8_t)(i ^ 0x5a);
        CHECK("write three sectors", port(100, 3, GUEST_BASE + 100, 1) == ST_OK);
        CHECK("data on card", !memcmp(&card[(PART_START + 100) * 512], &guest[100], 3 * 512));
        CHECK("neighbours", !memcmp(before, &card[(PART_START + 99) * 512], 512) && !memcmp(after, &card[(PART_START + 103) * 512], 512));
        CHECK("write one sector", port(PART_SIZE - 1, 1, GUEST_BASE + 100, 1) == ST_OK);
        CHECK("last partition sector", !memcmp(&card[(PART_START + PART_SIZE - 1) * 512], &guest[100], 512));
    }

    /* 4. range checking: no command reaches the card */
    {
        const int n = data_commands;
        CHECK("zero sectors", port(0, 0, GUEST_BASE, 0) == ST_RANGE);
        CHECK("too many sectors", port(0, SD_MAX_SECTORS + 1, GUEST_BASE, 0) == ST_RANGE);
        CHECK("past end", port(PART_SIZE, 1, GUEST_BASE, 1) == ST_RANGE);
        CHECK("past end", port(PART_SIZE - 1, 2, GUEST_BASE, 1) == ST_RANGE);
        CHECK("wraparound", port(0xffffffff, 2, GUEST_BASE, 1) == ST_RANGE);
        SDPort(0x00, 4, 1, 3);
        CHECK("unknown command", SDPort(0x00, 4, 0, 0) == ST_RANGE);
        CHECK("without card commands", data_commands == n);
    }

    /* 5. missing page translation: retry without a card command */
    {
        const int n = data_commands;
        missing_page = GUEST_BASE + 4096;
        CHECK("missing second page", port(0, 8, GUEST_BASE + 4096 - 512, 1) == ST_RETRY);
        CHECK("missing first page", port(0, 1, GUEST_BASE + 4096, 0) == ST_RETRY);
        CHECK("without card commands", data_commands == n);
        missing_page = 0xffffffff;
        CHECK("works after page touch", port(0, 8, GUEST_BASE + 4096 - 512, 0) == ST_OK);
    }

    /* 6. third-block error: retry once in this call; a second error publishes no data */
    fresh(1);
    init();
    fail_at = data_commands + 1; fail_block = 3;
    CHECK("block error recovered in the same command", port(0, 8, GUEST_BASE, 0) == ST_OK);
    CHECK("read after recovery", commands == 1 && cmd_count[18] == 2 && !memcmp(guest, &card[PART_START * 512], 4096));
    fresh(1); init();
    fail_at = data_commands + 1; fail_at2 = fail_at + 2; fail_block = 3;
    CHECK("error on retry too", port(0, 8, GUEST_BASE, 0) == ST_IO);
    { int clean = 1; for (int i = 0; i < 8 * 512; i++) clean &= guest[i] == 0xee; CHECK("guest received no partial data", clean); }

    /* 7. card not responding: timeout instead of an endless loop */
    fresh(1);
    init();
    fail_at = data_commands + 1; fail_block = 0; fail_silent = 1;
    CHECK("command timeout", port(0, 1, GUEST_BASE, 1) == ST_TIMEOUT);
    fresh(1);
    init();
    fail_at = data_commands + 1; fail_block = 2; fail_silent = 1;
    CHECK("block timeout", port(0, 4, GUEST_BASE, 1) == ST_TIMEOUT);

    /* 8. MBR without partition type 0x76: no disk */
    fresh(0);
    init();
    CHECK("no type 0x76 partition means no disk", SDPort(0x10, 4, 0, 0) == 0);
    CHECK("command without a disk", port(0, 1, GUEST_BASE, 0) == ST_ABSENT);

    puts("groups 1-8: explicit init write, in-call read replay, timeout status 5");
#if PPC_SD_BOOT
    /* Boot partition (FAT32 type 0x0c at sector 8, 32 sectors): reached with bit 31 of the sector */
    {
        enum { BOOT_START = 8, BOOT_SIZE = 32 };
        uint8_t *e;
        fresh(1);
        e = card + 0x1ce; e[4] = 0x0c; put32(e + 8, BOOT_START); put32(e + 12, BOOT_SIZE);
        init();
        CHECK("boot partition size on 0x48", SDPort(0x48, 4, 0, 0) == BOOT_SIZE);
        CHECK("drive unchanged", SDPort(0x10, 4, 0, 0) == PART_SIZE);
        CHECK("boot read", port(0x80000000u | 5, 2, GUEST_BASE, 0) == ST_OK);
        CHECK("boot read data", !memcmp(guest, &card[(BOOT_START + 5) * 512], 1024));
        CHECK("drive read still at the 0x76 slice", port(5, 1, GUEST_BASE, 0) == ST_OK
              && !memcmp(guest, &card[(PART_START + 5) * 512], 512));
        memset(guest, 0x5a, 1024);
        allowed_start = BOOT_START; allowed_size = BOOT_SIZE;
        CHECK("boot write", port(0x80000000u | 30, 2, GUEST_BASE, 1) == ST_OK);
        CHECK("boot write lands in the partition", card[(BOOT_START + 30) * 512] == 0x5a
              && card[(BOOT_START + 31) * 512 + 511] == 0x5a);
        CHECK("boot write past the end refused", port(0x80000000u | 31, 2, GUEST_BASE, 1) == ST_RANGE);
        CHECK("boot read past the end refused", port(0x80000000u | BOOT_SIZE, 1, GUEST_BASE, 0) == ST_RANGE);
        CHECK("published range: boot inside", published_range(0, 0x80000000u | 30, 2));
        CHECK("published range: boot outside", !published_range(0, 0x80000000u | 31, 2));
        CHECK("published range: drive", published_range(0, PART_SIZE - 1, 1) && !published_range(0, PART_SIZE, 1));
        fresh(1);
        init();
        CHECK("no FAT partition: 0x48 is 0", SDPort(0x48, 4, 0, 0) == 0);
        CHECK("no FAT partition: boot sector refused", port(0x80000000u, 1, GUEST_BASE, 0) == ST_RANGE);
        CHECK("no FAT partition: published range refuses", !published_range(0, 0x80000000u, 1));
        puts("group B: FAT boot partition through bit 31 (PPC_SD_BOOT)");
    }
#endif
#if PPC_SD_SLICES
    /* Further type 0x76 partitions: sectors 2112.. (1024) and 3136.. (512), reached with the disk number in the command */
    {
        enum { S1_START = 2112, S1_SIZE = 1024, S2_START = 3136, S2_SIZE = 512 };
        uint8_t *e;
        fresh(1);
        e = card + 0x1ce; e[4] = 0x76; put32(e + 8, S1_START); put32(e + 12, S1_SIZE);
        e = card + 0x1de; e[4] = 0x76; put32(e + 8, S2_START); put32(e + 12, S2_SIZE);
        init();
        CHECK("slices: count on 0x4c", SDPort(0x4c, 4, 0, 0) == 2);
        CHECK("slices: size of slice 1 on 0x50", SDPort(0x50, 4, 0, 0) == S1_SIZE);
        CHECK("slices: size of slice 2 on 0x54", SDPort(0x54, 4, 0, 0) == S2_SIZE);
        CHECK("slices: no slice 3", SDPort(0x58, 4, 0, 0) == 0);
        CHECK("slices: drive unchanged", SDPort(0x10, 4, 0, 0) == PART_SIZE);
        CHECK("slices: slice 1 read", port_disk(1, 5, 2, GUEST_BASE, 0) == ST_OK
              && !memcmp(guest, &card[(S1_START + 5) * 512], 1024));
        CHECK("slices: slice 2 read", port_disk(2, 7, 1, GUEST_BASE, 0) == ST_OK
              && !memcmp(guest, &card[(S2_START + 7) * 512], 512));
        CHECK("slices: slice 2 last sector", port_disk(2, S2_SIZE - 1, 1, GUEST_BASE, 0) == ST_OK
              && !memcmp(guest, &card[(S2_START + S2_SIZE - 1) * 512], 512));
        CHECK("slices: past the end of slice 2 refused", port_disk(2, S2_SIZE, 1, GUEST_BASE, 0) == ST_RANGE);
        CHECK("slices: straddling the end refused", port_disk(1, S1_SIZE - 1, 2, GUEST_BASE, 0) == ST_RANGE);
        CHECK("slices: no slice 3 to read", port_disk(3, 0, 1, GUEST_BASE, 0) == ST_RANGE);
        CHECK("slices: drive read unchanged", port(9, 1, GUEST_BASE, 0) == ST_OK
              && !memcmp(guest, &card[(PART_START + 9) * 512], 512));
        CHECK("published range: slice inside", published_range(1, 1000, 24));
        CHECK("published range: slice outside", !published_range(1, 1000, 25));
        CHECK("published range: no such slice", !published_range(3, 0, 1));
        fresh(1);
        init();
        CHECK("one 0x76 partition: no slices", SDPort(0x4c, 4, 0, 0) == 0 && SDPort(0x50, 4, 0, 0) == 0);
        CHECK("one 0x76 partition: slice sector refused", port_disk(1, 0, 1, GUEST_BASE, 0) == ST_RANGE);
        /* disks past 128 GiB and past 2^31 sectors: all 32 bits of the sector count from the disk's start */
        {
            uint32_t first = 0;
            published_slices = 1; slice_start[0] = 0x1000; slice_size[0] = 0xf0000000u;
            CHECK("large disk: sector above 2^28", card_sector(1, 0x20000000u, 8, &first) && first == 0x20001000u);
            CHECK("large disk: sector with bit 31", card_sector(1, 0x90000000u, 1, &first) && first == 0x90001000u);
            CHECK("large disk: end", card_sector(1, 0xefffffffu, 1, &first) && !card_sector(1, 0xefffffffu, 2, &first));
            published_slices = 0; slice_start[0] = slice_size[0] = 0;
        }
        puts("group S: further type 0x76 partitions as slices (PPC_SD_SLICES)");
    }
#endif
    mmc_tests();
    extra_tests();
    stage3_tests();
    stage4_tests();
    reset_tests();
    async_tests();
    board_tests();
    wake_tests();
    irq_snapshot_tests();
    guest_trace_tests();
    ModelHostFaultLocked();
    puts("PASS diagnostics board: housekeeper escapes dead board_lock owner");
    printf("%s: sd-host, %d groups, %d checks (max=%d pre-erase=%d perf=%d high-speed=%d async=%d)\n",
           failed ? "FAIL" : "PASS", SD_ASYNC ? 44 : 32, checks, SD_MAX_SECTORS, SD_PRE_ERASE, PPC_PERF, SD_HIGH_SPEED, SD_ASYNC);
    return failed;
}
