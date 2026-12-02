/* SPDX-License-Identifier: MIT */
/* libplay: encoder_core -- delta filter, quadrature decoder and
 *                          ADC-pair two-axis map
 *
 * Rules: pure C; no ADC or GPIO access
 * Public API: encoder_filter_reset(), encoder_filter_step(),
 *             encoder_quad_reset(), encoder_quad_step(), encoder_average16(),
 *             encoder_map_ab()
 */
#include "encoder_core.h"

void encoder_filter_reset(encoder_filter_t *f, int threshold_shift)
{
    f->last = 0;
    f->hist[0] = f->hist[1] = f->hist[2] = 0;
    f->threshold_shift = (int16_t)(threshold_shift < 1 ? 1 :
                                   threshold_shift > 14 ? 14 : threshold_shift);
    f->steps = 0;
}

int encoder_filter_step(encoder_filter_t *f, int16_t value)
{
    if (value != f->last) {
        int16_t delta = (int16_t)(value - f->last);
        /* Wrap 12-bit delta across the 0x000/0xFFF boundary (-0x1000 / +0xFFE). */
        if (delta >= 0x801) delta = (int16_t)(delta - 0x1000);
        else if (delta < -0x800) delta = (int16_t)(delta + 0xFFE);

        int16_t h0 = f->hist[0];
        int16_t h1 = f->hist[1];
        f->hist[2] = h1;
        f->hist[0] = delta;
        f->hist[1] = h0;

        int16_t sum = (int16_t)(delta + h1 + h0);
        int16_t thr = (int16_t)(1 << f->threshold_shift);
        if (sum <= -thr || thr <= sum) {
            int16_t filtered = (int16_t)((1 << (f->threshold_shift - 1)) +
                                         ((h1 + delta * 5 + h0 * 2) >> 3));
            int step = filtered >> f->threshold_shift;
            if (step != 0) {
                f->last = value;
                f->steps += (step > 0) ? 1 : -1;
                return (step > 0) ? 1 : -1;
            }
        }
        return 0;
    }

    /* No movement: the hardware shifts a zero into the history. */
    f->hist[2] = f->hist[1];
    f->hist[1] = f->hist[0];
    f->hist[0] = 0;
    return 0;
}

void encoder_quad_reset(encoder_quad_t *q)
{
    q->last = 0;
    q->quarter = 0;
    q->detents = 0;
}

/* States are binary A<<1 | B: 00, 01, 10, 11.  A clockwise sequence is
 * 00 -> 01 -> 11 -> 10 -> 00; four valid transitions make one detent. */
static const int8_t quad_table[16] = {
     0, +1, -1,  0,
    -1,  0,  0, +1,
    +1,  0,  0, -1,
     0, -1, +1,  0,
};

int encoder_quad_step(encoder_quad_t *q, int a, int b)
{
    uint8_t now = (uint8_t)((a ? 2 : 0) | (b ? 1 : 0));
    int8_t d = quad_table[((q->last & 3u) << 2) | now];
    q->last = now;
    q->quarter = (int8_t)(q->quarter + d);
    if (q->quarter >= 4) {
        q->quarter = (int8_t)(q->quarter - 4);
        q->detents++;
        return 1;
    }
    if (q->quarter <= -4) {
        q->quarter = (int8_t)(q->quarter + 4);
        q->detents--;
        return -1;
    }
    return 0;
}

/* hardware, exact: both histories are 4-bit shift registers; the
 * combined value is hist_a | (hist_b << 8).  0x0309 is one direction and
 * 0x0C09 the other. */
int encoder_quad_history_step(uint8_t *hist_a, uint8_t *hist_b, int a, int b)
{
    *hist_a = (uint8_t)(((*hist_a << 1) | (a ? 1u : 0u)) & 0x0fu);
    *hist_b = (uint8_t)(((*hist_b << 1) | (b ? 1u : 0u)) & 0x0fu);
    uint16_t both = (uint16_t)(*hist_a | ((uint16_t)*hist_b << 8));
    if (both == 0x0309u) return -1;
    if (both == 0x0c09u) return 1;
    return 0;
}

int encoder_average16(const uint16_t *samples, int n)
{
    if (samples == 0 || n != 16) return 0;
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) sum += samples[i];
    return (int)((sum + 8u) >> 4);
}

/* Map the two 12-bit quadrature axis averages (a, b) to a 12-bit phase.
 *
 * Inputs are the two 12-bit averages from the 16-sample scan.  C99 integer
 * division truncates toward zero, matching signed division on ARM.
 */
static int32_t map_div(int32_t n, int32_t d)
{
    return n / d;
}

static int32_t map_min(int32_t x, int32_t y)
{
    return x < y ? x : y;
}

uint16_t encoder_map_ab(uint16_t a, uint16_t b)
{
    int32_t r;

    if (a < 0x800) {
        if (b > 0x7fe) {
            if (a == 0x7ff) {
                r = 0x32 + map_div(0x3ce * (int32_t)a, (int32_t)a);
            } else if ((((int32_t)a - 0x333) & 0xffff) <= 0x999) {
                r = 0x32 + map_div(0x3ce * map_min((int32_t)a, 0x7ff), 0x7ff);
            } else {
                r = map_div(0x3ce * (map_min((int32_t)b, 0xfff) - 0x7ff), 0x800);
            }
        } else {
            if (a > 0x7fe) {
                r = 0x832 + map_div((0x7ff - 0xfff) * 0x3ce, -0x800);
            } else if ((((int32_t)a - 0x333) & 0xffff) <= 0x999) {
                r = 0xc00 + map_div((map_min((int32_t)a, 0x7ff) - 0x7ff) * 0x3cd,
                                    -0x7ff);
            } else {
                r = 0xc32 + map_div(0x3cd * map_min((int32_t)b, 0x7ff), 0x7ff);
            }
        }
    } else {
        if (b > 0x7fe) {
            if ((((int32_t)a - 0x333) & 0xffff) <= 0x999) {
                r = 0x400 + map_div((map_min((int32_t)a, 0xfff) - 0x7ff) * 0x3ce,
                                    0x800);
            } else {
                r = 0x432 + map_div((map_min((int32_t)b, 0xfff) - 0xfff) * 0x3ce,
                                    -0x800);
            }
        } else {
            if ((((int32_t)a - 0x333) & 0xffff) <= 0x999) {
                r = 0x832 + map_div((map_min((int32_t)a, 0xfff) - 0xfff) * 0x3ce,
                                    -0x800);
            } else {
                r = 0x800 + map_div((map_min((int32_t)b, 0x7ff) - 0x7ff) * 0x3ce,
                                    -0x7ff);
            }
        }
    }
    return (uint16_t)(r & 0xffff);
}
