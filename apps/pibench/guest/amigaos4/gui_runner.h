// SPDX-License-Identifier: MPL-2.0
#include <stdint.h>
static uint32_t *cancel_flag;
static int gui_stopping(void)
{
    return cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE);
}
#define AMB_GUI 1
#include "guest_engine.h"
/* The OS4 ELF loader stops at libgcc's PIC float helpers (.got2, R_PPC_REL16), leaving later
   relocations unapplied. Convert through signed 32-bit values, which compile inline. */
static double u32d(uint32_t v) { return (double)(int32_t)(v ^ 0x80000000u) + 2147483648.0; }
static double u64d(uint64_t v) { return u32d((uint32_t)(v >> 32)) * 4294967296.0 + u32d((uint32_t)v); }
static __attribute__((unused)) uint32_t du32(double x)
{
    return x >= 2147483648.0 ? (uint32_t)(int32_t)(x - 2147483648.0) + 0x80000000u : (uint32_t)(int32_t)x;
}
static __attribute__((unused)) uint64_t du64(double x)
{
    uint32_t hi = du32(x / 4294967296.0);
    double lo = x - u32d(hi) * 4294967296.0;
    if (lo < 0) { --hi; lo += 4294967296.0; }
    return (uint64_t)hi << 32 | du32(lo);
}

struct settings { uint32_t id, bytes, iterations, seed, trials; };
enum preset { SELECTION, QUICK, FULL };
enum event_kind { CALIBRATING, BEGIN_CASE, TRIAL_RESULT, RETRY_CASE, CASE_SUMMARY };
struct result_pair {
    struct sample samples[2];
    const char *variants[2];
    unsigned count;
};
struct distribution { double median, iqr, minimum, maximum; };
struct event {
    struct settings settings;
    uint64_t case_id;
    unsigned trial, done, total, valid;
    struct result_pair pair;
    struct distribution stats[2];
};
typedef int (*notify_fn)(void *, enum event_kind, const struct event *);

#define MIB (1024u * 1024u)
static const struct settings full_plan[] = {
    {1,PAGE,400000,41,10}, {2,PAGE,2048,41,10}, {3,4*MIB,4,41,10}, {4,4*MIB,4,41,10},
    {5,32*MIB,4,41,10}, {6,32*MIB,4,41,10}, {7,4*MIB,16,41,10}, {7,16*MIB,16,41,10},
    {7,32*MIB,40,41,10}, {8,32*MIB,1,41,10}, {9,PAGE,256,41,10}, {10,PAGE,128,41,10},
    {11,4*MIB,4,41,10}, {12,64*PAGE,64,41,10}, {13,PAGE,200000,41,10}, {14,PAGE,2000000,41,10},
    {15,PAGE,20000,41,10}
};
static const struct settings quick_plan[] = {
    {1,PAGE,60000,41,3}, {7,16*MIB,160,41,3}, {7,32*MIB,8,41,3}
};

static int valid_settings(const struct settings *s)
{
    return s->id >= 1 && s->id <= 15 && s->bytes && s->bytes <= 128*MIB
        && s->bytes % PAGE == 0 && ((s->id > 2 && s->id != 10 && s->id < 13) || s->bytes == PAGE)
        && (s->id != 12 || s->bytes <= 64*PAGE) && (s->id != 8 || s->iterations == 1)
        && s->iterations && s->iterations <= 100000000 && s->trials && s->trials <= 10000;
}

static struct result_pair *captured;
static int capture(const struct sample *s, const char *variant)
{
    unsigned i = captured->count;
    if (i >= 2) return 0;
    captured->samples[i] = *s;
    captured->variants[i] = variant;
    ++captured->count;
    return 1;
}

static int take_trial(struct event *e)
{
    job = (struct workload){e->settings.id, e->settings.bytes, e->settings.seed,
                            e->settings.iterations, NULL, NULL};
    e->pair.count = 0;
    captured = &e->pair;
    capture_sample = capture;
    int rc = run();
    capture_sample = NULL;
    captured = NULL;
    return rc;
}

static int save_pair(const struct event *e)
{
    job = (struct workload){e->settings.id, e->settings.bytes, e->settings.seed,
                            e->settings.iterations, NULL, NULL};
    gui_case_id = e->case_id;
    for (unsigned i = 0; i < e->pair.count; ++i)
        if (!emit(&e->pair.samples[i], e->pair.variants[i], e->trial)) return 0;
    return 1;
}

static double elapsed_ns(const struct sample *s)
{
    return hz ? u64d(s->ticks) * 1e9 / u64d(hz) : 0;
}
static const char *unit(unsigned id)
{
    if (id == 3 || id == 4 || id == 11) return "MiB/s";
    if (id == 9 || id == 10) return "ns/pair";
    if (id == 13 || id == 14) return "ns/step";
    return id == 12 || id == 15 ? "ns/call" : "ns/access";
}
static double metric(const struct settings *w, const struct sample *s)
{
    double ns = elapsed_ns(s);
    if (!same(s->status, "PASS") || ns <= 0) return 0;
    if (w->id == 3 || w->id == 4 || w->id == 11)
        return u64d(w->bytes) * u64d(w->iterations) * 1e9 / (MIB * ns);
    return ns / u64d(w->id == 9 || w->id == 10 || w->id >= 13 ? w->iterations : s->accesses);
}

static uint32_t calibrate(uint32_t n, double ns)
{
    if (!(ns > 0) || n >= 100000000) return 0;
    uint32_t limit = n > 100000000 / 32 ? 100000000 : n * 32;
    double target = n * 700000000.0 / ns;
    if (target >= limit) return limit;
    uint32_t floor = (uint32_t)target;
    return floor + (target > floor);
}

static double quartile(const double *v, unsigned n, unsigned k)
{
    unsigned q = (n-1)*k, i = q / 4;
    return q % 4 ? v[i] + (v[i+1]-v[i]) * (q % 4) / 4 : v[i];
}
static struct distribution summarise_values(double *v, unsigned n)
{
    for (unsigned gap = n/2; gap; gap /= 2) {
        for (unsigned i = gap; i < n; ++i) {
            double x = v[i];
            unsigned j = i;
            while (j >= gap && v[j-gap] > x) { v[j] = v[j-gap]; j -= gap; }
            v[j] = x;
        }
    }
    return (struct distribution){quartile(v,n,2), quartile(v,n,3)-quartile(v,n,1), v[0], v[n-1]};
}

enum outcome { FINISHED, STOPPED, BAD_SAMPLE, NO_MEMORY, NO_CLOCK, PROBE_LIMIT };
static enum outcome run_case(struct event *e, int full, double *values, notify_fn notify, void *ctx,
                             int (*trial_fn)(struct event *))
{
    struct settings *s = &e->settings;
    unsigned base = e->done;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (gui_stopping()) return STOPPED;
        if (full && s->id != 8) {
            if (!notify(ctx, CALIBRATING, e)) return NO_MEMORY;
            int rc = trial_fn(e);
            if (gui_stopping()) return STOPPED;
            if (rc) return BAD_SAMPLE;
            if (same(e->pair.samples[0].status, "PASS")) {
                double ns = elapsed_ns(&e->pair.samples[0]);
                if (ns < 600000000) {
                    s->iterations = calibrate(s->iterations, ns);
                    if (!s->iterations) return PROBE_LIMIT;
                    continue;
                }
            }
        }
        e->case_id = ticks();
        e->valid = 1;
        if (!notify(ctx, BEGIN_CASE, e)) return NO_MEMORY;
        for (e->trial = 1; e->trial <= s->trials; ++e->trial) {
            if (gui_stopping()) return STOPPED;
            int rc = trial_fn(e);
            if (gui_stopping()) return STOPPED;  /* Discard the whole partial pair. */
            if (e->pair.count != (s->id == 8 ? 2u : 1u)) return BAD_SAMPLE;
            double ns = elapsed_ns(&e->pair.samples[0]);
            if (full && s->id != 8 && same(e->pair.samples[0].status, "PASS") && ns < 500000000) {
                e->done = base;
                if (!notify(ctx, RETRY_CASE, e)) return NO_MEMORY;
                s->iterations = calibrate(s->iterations, ns);
                if (!s->iterations) return PROBE_LIMIT;
                break;
            }
            for (unsigned v = 0; v < e->pair.count; ++v) {
                double value = metric(s, &e->pair.samples[v]);
                values[v*s->trials + e->trial-1] = value;
                if (value <= 0) e->valid = 0;
            }
            ++e->done;
            if (!notify(ctx, TRIAL_RESULT, e)) return NO_MEMORY;
            if (rc) return BAD_SAMPLE;
        }
        if (e->trial <= s->trials) continue;
        if (e->valid)
            for (unsigned v = 0; v < e->pair.count; ++v)
                e->stats[v] = summarise_values(values + v*s->trials, s->trials);
        return notify(ctx, CASE_SUMMARY, e) ? FINISHED : NO_MEMORY;
    }
    return PROBE_LIMIT;
}

static enum outcome execute_plan(enum preset mode, struct settings custom, uint32_t *stop,
                                 notify_fn notify, void *ctx)
{
    const struct settings *plan = &custom;
    unsigned count = 1;
    if (mode == QUICK) { plan = quick_plan; count = sizeof quick_plan / sizeof *quick_plan; }
    if (mode == FULL) { plan = full_plan; count = sizeof full_plan / sizeof *full_plan; }
    if (!hz) return NO_CLOCK;
    struct event e = {0};
    for (unsigned i = 0; i < count; ++i) {
        if (!valid_settings(plan+i)) return BAD_SAMPLE;
        e.total += plan[i].trials;
    }
    cancel_flag = stop;
    enum outcome result = FINISHED;
    for (unsigned i = 0; i < count && result == FINISHED; ++i) {
        e.settings = plan[i];
        double *values = allocate(2 * e.settings.trials * sizeof(double));
        if (!values) { result = NO_MEMORY; break; }
        result = run_case(&e, mode == FULL, values, notify, ctx, take_trial);
        release(values);
    }
    cancel_flag = NULL;
    return result;
}

/* Keep the most recent comparable below-capacity G07 case across manual runs. */
struct g07_reference { uint32_t bytes, seed; double median; };
static double compare_g07(struct g07_reference *ref, const struct settings *s, double value)
{
    if (s->id != 7 || !(value > 0)) return 0;
    if (s->bytes <= 16*MIB) {
        *ref = (struct g07_reference){s->bytes,s->seed,value};
        return 0;
    }
    return ref->median > 0 && ref->seed == s->seed ? value / ref->median : 0;
}
