// SPDX-License-Identifier: MPL-2.0
/* Tests without a buffer. The unit is one step (G13, G14) or one call (G15).
 *
 * G13: integer work. One step takes two odd numbers from a generator, finds their greatest common divisor with
 *      shifts, subtractions and data dependent branches, and mixes it in through a function pointer.
 *      Check: the same steps again with Euclid's remainders and a switch.
 * G14: floating point. One step evaluates (x+1)^4 by Horner's rule and divides by x+1.
 *      Check: the sum against the sum of (x+1)^3, to one part in 10^9.
 * G15: one call of 68k code from PowerPC code and back (exec Emulate): "addq.l #1,d0; rts".
 *      Check: the value after the calls is the seed plus their number.
 */
#ifdef AMB_OS4
#include <exec/emulation.h>
static const uint16_t add_one_68k[2] __attribute__((aligned(4))) = {0x5280, 0x4e75};
static uint32_t call_68k(uint32_t value)
{
    const struct TagItem tags[] = {{ET_RegisterD0, value}, {TAG_DONE, 0}};
    return exec->Emulate(exec, add_one_68k, tags);
}
#else
static __attribute__((noinline)) uint32_t call_68k(uint32_t value) { return value + 1; }
#endif

static uint32_t odd_number(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 1 | 1;
}
static __attribute__((noinline)) uint32_t binary_gcd(uint32_t a, uint32_t b)
{
    while (a != b) {
        if (a > b) { a -= b; do a >>= 1; while (!(a & 1)); }
        else { b -= a; do b >>= 1; while (!(b & 1)); }
    }
    return a;
}
static __attribute__((noinline)) uint32_t mix_add(uint32_t a, uint32_t g) { return a + g; }
static __attribute__((noinline)) uint32_t mix_rotate(uint32_t a, uint32_t g) { return (a << 5 | a >> 27) ^ g; }
static __attribute__((noinline)) uint32_t mix_multiply(uint32_t a, uint32_t g) { return a * (g | 1); }
static __attribute__((noinline)) uint32_t mix_subtract(uint32_t a, uint32_t g) { return a - g * 3; }
static uint32_t (*volatile const mixers[4])(uint32_t, uint32_t) = {mix_add, mix_rotate, mix_multiply, mix_subtract};

static __attribute__((noinline)) double horner_quotient(double x)
{
    return ((((x + 4.0) * x + 6.0) * x + 4.0) * x + 1.0) / (x + 1.0);
}
static double fraction(uint32_t step, uint32_t seed)
{
    return (double)(int32_t)((step + seed) & 1023) * (1.0 / 1024.0);
}

static int cpu_stop(uint32_t step)
{
#ifdef AMB_GUI
    if ((step & 1023) == 0 && gui_stopping()) return 1;
#endif
    return (step & 1023) == 0 && break_requested();
}

static struct sample cpu_test(const struct workload *w)
{
    struct sample r = {0, 0, 0, "FAIL"};
    uint32_t done = 0, state = w->seed, value = w->seed, check = w->seed;
    double sum = 0, want = 0;
    uint64_t start = ticks();
    if (w->id == 13) {
        for (; done < w->iterations && !cpu_stop(done); ++done) {
            uint32_t a = odd_number(&state), g = binary_gcd(a, odd_number(&state));
            value = mixers[(a >> 8) & 3](value, g);
        }
    } else if (w->id == 14) {
        for (; done < w->iterations && !cpu_stop(done); ++done) sum += horner_quotient(fraction(done, w->seed));
    } else {
        for (; done < w->iterations && !cpu_stop(done); ++done) value = call_68k(value);
    }
    uint64_t end = ticks();
    r.ticks = end - start;
    if (done != w->iterations || end <= start) return r;
    if (w->id == 13) {
        state = w->seed;
        for (uint32_t i = 0; i < done; ++i) {
            uint32_t a = odd_number(&state), x = a, y = odd_number(&state);
            if (cpu_stop(i)) return r;
            while (y) { uint32_t t = x % y; x = y; y = t; }
            switch ((a >> 8) & 3) {
            case 0: check += x; break;
            case 1: check = (check << 5 | check >> 27) ^ x; break;
            case 2: check *= x | 1; break;
            default: check -= x * 3; break;
            }
        }
    } else if (w->id == 14) {
        for (uint32_t i = 0; i < done; ++i) {
            double x = fraction(i, w->seed) + 1.0;
            if (cpu_stop(i)) return r;
            want += x * x * x;
        }
        double error = sum - want;
        if (error < 0) error = -error;
        if (!(error <= want * 1e-9)) return r;
        value = check = (uint32_t)(int32_t)sum;      /* below 8 a step: fits for every allowed count */
    } else {
        check = w->seed + done;
    }
    r.checksum = value;
    if (value == check) r.status = "PASS";
    return r;
}
