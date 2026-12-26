// SPDX-License-Identifier: MPL-2.0
#ifndef AMB_WORKLOAD_H
#define AMB_WORKLOAD_H
#include <stdint.h>

enum { PAGE = 4096, STRIDE = PAGE / sizeof(uint32_t) };

struct workload {
    uint32_t id, bytes, seed, iterations;
    uint32_t *data, *aux;
};

struct sample {
    uint64_t ticks, accesses;
    uint32_t checksum;
    const char *status;
};

static inline uint32_t pattern(uint32_t seed, uint32_t index)
{
    return (seed ^ 0xa53c91e7u) + index * 0x9e3779b9u;
}

/* Fisher-Yates with a fixed-width PRNG, including a defined seed 0. */
static void shuffle(uint32_t *v, uint32_t count, uint32_t seed)
{
    for (uint32_t i = 0; i < count; ++i) v[i] = i;
    for (uint32_t i = count; i > 1; --i) {
        seed = seed * 1664525u + 1013904223u;
        uint32_t j = (uint32_t)(((uint64_t)seed * i) >> 32);
        uint32_t tmp = v[i-1];
        v[i-1] = v[j];
        v[j] = tmp;
    }
}

static uint32_t prepare(struct workload *w)
{
    uint32_t sum = 0, pages = w->bytes / PAGE;
    if (w->id >= 5 && w->id <= 7) shuffle(w->aux, pages, w->seed);
    if (w->id == 7) {
        /* One closed cycle of page offsets. Each load produces the next address. */
        for (uint32_t i = 0; i < pages; ++i) {
            uint32_t next = w->aux[(i+1) % pages] * STRIDE;
            w->data[w->aux[i] * STRIDE] = next;
            sum += next;
        }
    } else {
        for (uint32_t i = 0; i < w->bytes / 4; ++i) {
#ifdef AMB_GUI
            if ((i & 65535) == 0 && gui_stopping()) return 0;
#endif
            w->data[i] = pattern(w->seed, i);
            if (w->id == 11) w->aux[i] = ~w->data[i];
            if (w->id < 5 || i % STRIDE == 0) sum += w->data[i];
        }
    }
    return sum;
}

#ifdef AMB_OS4
static inline uint32_t load_word(const uint32_t *p)
{
    uint32_t value;
    __asm__ volatile ("lwz %0,0(%1)" : "=r"(value) : "b"(p) : "memory");
    return value;
}
static inline void store_word(uint32_t *p, uint32_t v)
{
    __asm__ volatile ("stw %0,0(%1)" :: "r"(v), "b"(p) : "memory");
}
#else
static inline uint32_t load_word(const uint32_t *p) { return *(const volatile uint32_t *)p; }
static inline void store_word(uint32_t *p, uint32_t v) { *(volatile uint32_t *)p = v; }
#endif

static uint32_t chase(const uint32_t *data, uint32_t n, uint32_t *index)
{
    uint32_t sum = 0, k = *index;
#ifdef AMB_OS4
    uint32_t offset;
    __asm__ volatile (
        "mtctr %3\n\t"
        "1: slwi %2,%0,2\n\t"
        "lwzx %0,%4,%2\n\t"
        "add %1,%1,%0\n\t"
        "bdnz 1b"
        : "+&r"(k), "+&r"(sum), "=&r"(offset)
        : "r"(n), "b"(data) : "ctr", "memory");
#else
    for (uint32_t j = 0; j < n; ++j) {
        k = load_word(data + k);
        sum += k;
    }
#endif
    *index = k;
    return sum;
}

/* The caller allocates and prepares buffers once, including before both G08 passes. */
static struct sample measure(const struct workload *w, uint32_t expected)
{
    const uint32_t pages = w->bytes / PAGE, words = w->bytes / 4;
    const uint32_t passes = w->iterations, id = w->id;
    const int pagewise = id >= 5 && id <= 8;
    uint32_t sum = 0, k = 0;
    struct sample result = {0, (uint64_t)passes * (pagewise ? pages : words), 0, "PASS"};
    if (id == 11) result.accesses *= 2;
    uint64_t start = ticks();
    for (uint32_t r = 0; r < passes; ++r) {
#ifdef AMB_GUI
        if ((w->bytes > 65536 || (r & 63) == 0) && gui_stopping()) return (struct sample){0, 0, 0, "SKIP"};
#endif
        switch (id) {
        case 1: case 3:
            for (uint32_t i = 0; i < words; ++i) sum += load_word(w->data + i);
            break;
        case 2: case 4:
            for (uint32_t i = 0; i < words; ++i) store_word(w->data + i, w->seed + r + i);
            break;
        case 5:
            for (uint32_t i = 0; i < pages; ++i) sum += load_word(w->data + w->aux[i] * STRIDE);
            break;
        case 6:
            for (uint32_t i = 0; i < pages; ++i)
                store_word(w->data + w->aux[i] * STRIDE, w->seed + r + w->aux[i]);
            break;
        case 7:
            sum += chase(w->data, pages, &k);
            break;
        case 8:
            for (uint32_t i = 0; i < pages; ++i) sum += load_word(w->data + i * STRIDE);
            break;
        case 11:
            for (uint32_t i = 0; i < words; ++i) store_word(w->aux + i, load_word(w->data + i));
            break;
        }
    }
    uint64_t stop = ticks();
    result.ticks = stop - start;
    if (stop <= start) result.status = "FAIL";
    if (id == 2 || id == 4 || id == 6 || id == 11) {
        const uint32_t *out = id == 11 ? w->aux : w->data;
        for (uint32_t i = 0; i < words; ++i) {
#ifdef AMB_GUI
            if ((i & 65535) == 0 && gui_stopping()) return (struct sample){0, 0, 0, "SKIP"};
#endif
            uint32_t want = pattern(w->seed, i);
            if (id == 2 || id == 4) want = w->seed + passes - 1 + i;
            if (id == 6 && i % STRIDE == 0) want = w->seed + passes - 1 + i / STRIDE;
            if (out[i] != want) result.status = "FAIL";
            sum += out[i];
        }
    } else if (sum != expected * passes || k != 0) {
        result.status = "FAIL";
    }
    result.checksum = sum;
    return result;
}
#endif
