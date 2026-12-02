/* SPDX-License-Identifier: MIT */
/* encoder_core.h -- pure knob/encoder decoding, no hardware access.
 *
 * Filter keeps three deltas per knob and emits a step when their weighted
 * sum crosses 1 << threshold_shift.  Scan averages 16 ADC samples per axis
 * and maps the two 12-bit axis values to one 12-bit phase value.  All three
 * pieces are host-tested (tests/encoder); hal_knobs15.c feeds them the ADC
 * samples from the knob mux.
 */
#pragma once

#include <stdint.h>

#define ENCODER_HISTORY 3

typedef struct {
    int16_t last;                 /* last accepted combined value */
    int16_t hist[ENCODER_HISTORY];/* last 3 deltas */
    int16_t threshold_shift;      /* step threshold shift; default 6 */
    int32_t steps;                /* accepted signed steps */
} encoder_filter_t;

typedef struct {
    uint8_t last;                 /* last A/B state, 0..3 */
    int8_t quarter;               /* quarter steps, -3..3 */
    int32_t detents;              /* signed detents */
} encoder_quad_t;

void encoder_filter_reset(encoder_filter_t *f, int threshold_shift);
int  encoder_filter_step(encoder_filter_t *f, int16_t value);

void encoder_quad_reset(encoder_quad_t *q);
int  encoder_quad_step(encoder_quad_t *q, int a, int b);

/* Main-encoder history: shift the last four samples of each pin, compare
 * the combined 16-bit value with 0x0309/0x0C09, and return -1/0/+1.
 * Digital quadrature map used by PTA12/PTA13. */
int  encoder_quad_history_step(uint8_t *hist_a, uint8_t *hist_b, int a, int b);

/* 16-sample average: (sum + 8) >> 4. */
int  encoder_average16(const uint16_t *samples, int n);

/* Map the two 12-bit axis values to the combined 12-bit phase
 * (tested in tests/encoder/test_encoder.c). */
uint16_t encoder_map_ab(uint16_t a, uint16_t b);
