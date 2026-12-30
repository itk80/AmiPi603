/* SPDX-License-Identifier: MPL-2.0 */
#ifndef FAN_RP1_H
#define FAN_RP1_H
#include <stdint.h>

/* RP1 PWM1 channel 3. The board DT specifies inverted polarity, 41566 ns. */
#define FAN_RANGE 2078u
#define FAN_TACH_STATUS (0xf30d4000u + 1u * 8u) /* IO_BANK1 in the RP1 window */
#define FAN_PWM_STATUS  (BCM2712_RP1_IO_BANK0_VA + 0x8000u + 11u * 8u)
static inline void fan_rp1_update(uintptr_t pwm, uint32_t pct)
{
    if (pct > 100u) pct = 100u;
    wr32le(pwm + 0x44u, 0x109u);
    wr32le(pwm + 0x48u, FAN_RANGE);
    wr32le(pwm + 0x50u, (FAN_RANGE * pct + 50u) / 100u);
    wr32le(pwm, rd32le(pwm) | 0x80000008u);
}

struct fan_tach {
    unsigned level, edges, samples;
};
static inline void fan_tach_sample(struct fan_tach *t, uint32_t status)
{
    unsigned level = (status >> 17) & 1u; /* INFROMPAD, independent of pin mux */
    if (t->samples && level && !t->level) t->edges++;
    t->level = level;
    t->samples++;
}
#endif
