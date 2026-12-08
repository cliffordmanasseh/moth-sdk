/* SPDX-License-Identifier: MIT */
/* libplay: hal_knobs15 -- the 15 knobs (see hal_knobs15.c). */
#pragma once

#include <stdint.h>

#define HAL_KNOBS15 15

/* Mux-output pair: logical ADC channels 50 (A) and 38 (B). */
#define HAL_KNOBS15_ADC_A 50
#define HAL_KNOBS15_ADC_B 38

typedef struct {
    uint16_t value;    /* combined value, 0..4095 */
    int16_t  delta;    /* step, -1/0/+1 */
    uint8_t  touched;  /* from hal_knobs_touched() */
} hal_knob15_t;

void hal_knobs15_init(void);
int  hal_knobs15_update(int knob, uint16_t a, uint16_t b);

/* The 1 ms mux owner calls set_raw() once per axis; the pair is applied when
 * both have arrived.  get_raw() returns the last value for that axis. */
void     hal_knobs15_set_raw(int slot, int axis, uint16_t value);
uint16_t hal_knobs15_get_raw(int slot, int axis);   /* axis 0=A, 1=B */
int      hal_knobs15_take_delta(int slot);          /* steps since last take */
const hal_knob15_t *hal_knobs15_get(int slot);
int  hal_knobs15_slot(int knob);
const hal_knob15_t *hal_knobs15_get_knob(int knob);
int  hal_knobs15_knob_for_slot(int slot);
