// SPDX-License-Identifier: MPL-2.0
/* A statically linked entry per page. Never allocate or modify executable memory. */
#define FOUR_STUBS(F, B, N) F(B##a, N) F(B##b, N+1) F(B##c, N+2) F(B##d, N+3)
#define SIXTEEN(F, B, N) FOUR_STUBS(F, B##a, N) FOUR_STUBS(F, B##b, N+4) \
                         FOUR_STUBS(F, B##c, N+8) FOUR_STUBS(F, B##d, N+12)
#define CODE_PAGES(F) SIXTEEN(F, a, 0) SIXTEEN(F, b, 16) SIXTEEN(F, c, 32) SIXTEEN(F, d, 48)
#define STUB(B, N) static __attribute__((noinline, aligned(4096))) \
    uint32_t stub_##B(uint32_t x) { return x + (N) + 1; }
CODE_PAGES(STUB)
#define ENTRY(B, N) stub_##B,
static uint32_t (*const code_pages[])(uint32_t) = { CODE_PAGES(ENTRY) };
#undef ENTRY
#undef STUB
#undef CODE_PAGES
#undef SIXTEEN
#undef FOUR_STUBS

static struct sample paged_code(const struct workload *w)
{
    uint32_t pages = w->bytes / PAGE;
    enum { capacity = sizeof code_pages / sizeof *code_pages };
    struct sample r = {0, 0, 0, "UNSUPPORTED"};
    if (pages > capacity) return r;
    uint32_t order[capacity];
    shuffle(order, pages, w->seed);
    /* Check loaded addresses as well as linker alignment in the ELF. */
    for (uint32_t i = 0; i < pages; ++i) {
        uintptr_t entry = (uintptr_t)code_pages[i];
        if (entry % PAGE > PAGE - 64) return r;
        for (uint32_t j = 0; j < i; ++j)
            if (entry / PAGE == (uintptr_t)code_pages[j] / PAGE) return r;
    }
    uint32_t sum = w->seed;
    uint64_t start = ticks();
    uint32_t completed = 0;
    for (; completed < w->iterations; ++completed) {
#ifdef AMB_GUI
        if ((completed & 255) == 0 && gui_stopping()) break;
#endif
        if ((completed & 1023) == 0 && break_requested()) break;
        for (uint32_t j = 0; j < pages; ++j) sum = code_pages[order[j]](sum);
    }
    uint64_t end = ticks();
    r.ticks = end - start;
    r.accesses = (uint64_t)pages * completed;
    r.checksum = sum;
    uint32_t expected = w->seed + (pages * (pages + 1) / 2) * w->iterations;
    r.status = end > start && completed == w->iterations && sum == expected ? "PASS" : "FAIL";
    return r;
}
