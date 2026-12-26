// SPDX-License-Identifier: MPL-2.0
#include <stdint.h>
#ifdef AMB_OS4
#include "platform.h"
#else
#include "../../correctness/native.h"
#endif
#include "../../common/workload.h"
#include "task_switch.h"
#include "paged_code.h"
#include "cpu_tests.h"

static uint64_t hz;
#ifndef AMB_GUI
static char *filename;
#endif
static uint32_t repeat = 1;
static uint32_t clock_sample;
static struct workload job = {5, 1048576, 1, 1, 0, 0};

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int decimal(const char *s, uint32_t *value)
{
    uint32_t v = 0;
    if (!*s) return 0;
    while (*s) {
        uint32_t d = *s++ - '0';
        if (d > 9 || v > (UINT32_MAX - d) / 10) return 0;
        v = v * 10 + d;
    }
    *value = v;
    return 1;
}

#ifndef AMB_GUI
static int parse(int argc, char **argv)
{
    if (argc == 2 && same(argv[0], "--clock-sample"))
        return decimal(argv[1], &clock_sample) && clock_sample != 0;
    if (argc % 2) return 0;
    int given_size = 0;
    for (int i = 0; i < argc; i += 2) {
        char *key = argv[i], *v = argv[i+1];
        if (same(key, "--test")) {
            if (*v != 'G' || !v[1] || !v[2] || v[3] || !decimal(v+1, &job.id)) return 0;
        } else if (same(key, "--size")) {
            given_size = 1;
            if (!decimal(v, &job.bytes)) return 0;
        } else if (same(key, "--iterations")) {
            if (!decimal(v, &job.iterations)) return 0;
        } else if (same(key, "--repeat")) {
            if (!decimal(v, &repeat)) return 0;
        } else if (same(key, "--seed")) {
            if (!decimal(v, &job.seed)) return 0;
        } else if (same(key, "--output") && *v) filename = v;
        else return 0;
    }
    if ((job.id <= 2 || job.id == 10 || job.id >= 13) && !given_size) job.bytes = PAGE;
    if (job.id == 12 && !given_size) job.bytes = PAGE * (sizeof code_pages / sizeof *code_pages);
    return job.id && job.id <= 15 && ((job.id > 2 && job.id != 10 && job.id < 13) || job.bytes == PAGE)
        && job.bytes && job.bytes <= (128u << 20) && job.bytes % PAGE == 0
        && repeat && repeat <= 10000 && job.iterations && job.iterations <= 100000000
        && (job.id != 8 || job.iterations == 1);
}

#endif

static char line[1536];
static unsigned used;
static void append(const char *s)
{
    while (*s && used < sizeof(line)) line[used++] = *s++;
}
static void number(uint64_t value)
{
    char digits[21];
    int i = 20;
    digits[i] = 0;
    do { digits[--i] = '0' + value % 10; } while ((value /= 10));
    append(digits + i);
}

#ifdef AMB_GUI
/* Only the worker captures rows. Saving uses the same serializer after worker exit. */
static int (*capture_sample)(const struct sample *, const char *);
static uint64_t gui_case_id;
#endif
static int emit(const struct sample *s, const char *variant, unsigned trial)
{
#ifdef AMB_GUI
    if (capture_sample) return capture_sample(s, variant);
#endif
    int measured = s->status[0] == 'P' || s->status[0] == 'F';
    used = 0;
#ifdef AMB_GUI
    append("{\"schema_version\":1,\"timestamp\":null,\"run_id\":\"gui-");
    number(gui_case_id);
    append("\",\"trial\":");
#else
    append("{\"schema_version\":1,\"timestamp\":null,\"run_id\":null,\"trial\":");
#endif
    number(trial);
#ifdef AMB_OS4
    append(",\"synthetic\":false,\"backend\":null,\"notes\":\"Guest TB, Hz from Exec\"");
#else
    append(",\"synthetic\":true,\"backend\":\"native-test\",\"notes\":\"Synthetic clock\"");
#endif
    append(",\"git_commit\":null,\"firmware_hash\":null,\"guest_hash\":null,\"hardware\":null,"
           "\"clocks\":null,\"temperature\":null,\"throttling\":null,\"jit_config\":null,"
           "\"profiler_mode\":null,\"counters\":null,\"mapping_changes\":null,\"warmup_state\":\"UNKNOWN\","
           "\"page_size\":4096,\"test_id\":\"G");
    if (job.id < 10) append("0");
    number(job.id);
    append("\",\"variant\":\""); append(variant);
    append("\",\"seed\":"); number(job.seed);
    append(",\"working_set_bytes\":"); number(job.bytes);
    append(",\"iterations\":"); number(job.iterations);
    append(",\"accesses\":");
    if (measured && job.id != 9 && job.id != 10 && job.id < 13) number(s->accesses); else append("null");
    append(",\"elapsed_ticks\":");
    if (measured) number(s->ticks); else append("null");
    append(",\"timer_hz\":");
    if (hz) number(hz); else append("null");
    append(",\"elapsed_ns\":");
    if (measured && hz && hz <= UINT32_MAX && s->ticks / hz <= UINT64_MAX / 1000000000 - 1)
        number(s->ticks / hz * 1000000000 + (s->ticks % hz) * 1000000000 / hz);
    else append("null");
    append(",\"checksum\":");
    if (measured) number(s->checksum); else append("null");
    append(",\"correctness_status\":\""); append(s->status); append("\"}\n");
    return used < sizeof(line) && write_line(line, used);
}

static struct sample alloc_pairs(void)
{
    struct sample result = {0, 0, 0, "PASS"};
    uint64_t start = ticks();
    for (uint32_t i = 0; i < job.iterations; ++i) {
#ifdef AMB_GUI
        if ((i & 255) == 0 && gui_stopping()) break;
#endif
        void *p = allocate(job.bytes);
        if (!p) { result.status = "SKIP"; break; }
        if ((uintptr_t)p % PAGE) result.status = "FAIL";
        release(p);
        ++result.checksum;
    }
    uint64_t end = ticks();
    result.ticks = end - start;
    if (end <= start) result.status = "FAIL";
    return result;
}

static int run(void)
{
    if (clock_sample) {
        uint64_t tb = ticks();
#ifdef AMB_OS4
        append("AMB-TB-1 os4 ");
#else
        append("AMB-TB-1 synthetic ");
#endif
        number(clock_sample); append(" "); number(tb); append(" "); number(hz); append("\n");
        return write_line(line, used) ? 0 : 20;
    }
    int code = 0;
    for (unsigned trial = 1; trial <= repeat; ++trial) {
        struct sample a = {0, 0, 0, "SKIP"}, b = a;
        const char *variant = "default";
        if (job.id == 10) {
            a = task_switch(job.iterations);
            variant = "message_roundtrip";
        } else if (job.id >= 13) {
            a = cpu_test(&job);
        } else if (job.id == 12) {
            a = paged_code(&job);
            variant = "static_pages";
        } else if (job.id == 9) {
            a = alloc_pairs();
            variant = "alloc_free";
        } else {
            uint32_t extra = job.id == 11 ? job.bytes :
                (job.id >= 5 && job.id <= 7 ? job.bytes / PAGE * 4 : 0);
            job.data = allocate(job.bytes);
            job.aux = extra && job.data ? allocate(extra) : 0;
            if (job.data && (!extra || job.aux)) {
                if (((uintptr_t)job.data | (uintptr_t)job.aux) % PAGE) {
                    a.status = b.status = "FAIL";
                } else {
                    uint32_t expected = prepare(&job);
                    a = measure(&job, expected);
                    if (job.id == 8) b = measure(&job, expected);
                }
            }
            release(job.aux);
            release(job.data);
            if (job.id == 8) variant = "first";
        }
        if (!emit(&a, variant, trial) || (job.id == 8 && !emit(&b, "second", trial))) return 20;
        if (same(a.status, "FAIL") || same(b.status, "FAIL")) code = 10;
        if ((job.id == 10 || job.id >= 12) && break_requested()) return 10;
    }
    return code;
}

