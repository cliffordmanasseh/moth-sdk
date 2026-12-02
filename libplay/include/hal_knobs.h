/* SPDX-License-Identifier: MIT */
/* libplay: hal_knobs -- ADC access for the knobs and muxed analog inputs.
 * Rules: ADC0/ADC1 registers only here; raw values only, no model calls
 * Public API: hal_knobs_init(), hal_knobs_adc(), hal_knobs_adc_start/
 *             _ready/_result(); mapping helpers in hal_knobs_map.c
 */
#pragma once

#include <stdint.h>

#define HAL_KNOBS_TOUCH 15

void hal_knobs_init(void);
uint16_t hal_knobs_adc(int channel);       /* blocking; logical channel in adc_map */

/* Non-blocking conversion for the 1 ms mux pipeline: start now, read the
 * result on a later tick.  Only the mux owner (hal_buttons_mux.c) calls these
 * at run time; hal_knobs_adc() above is the blocking helper. */
int      hal_knobs_adc_start(uint8_t channel);  /* 0 = started */
int      hal_knobs_adc_ready(void);             /* COCO set */
uint16_t hal_knobs_adc_result(void);            /* read and clear */
int  hal_knobs_adc_side(uint8_t entry);    /* 1 = B side, 0 = A */

/* Pure mapping helpers; see hal_knobs_map.c. */
int  hal_knobs_touch_map(int controller, int channel); /* knob 0..14, -1 = gap */
int  hal_knobs_touch_channel(int knob, int *bank, int *channel);
void hal_knobs_set_touch_mask(uint16_t mask);
uint16_t hal_knobs_touch_mask(void);
int  hal_knobs_touched(int knob);
int  hal_knobs_value_from_raw(uint16_t raw);           /* 0..127 */
int  hal_knobs_combine(const int16_t v[4], uint8_t mask, uint8_t type,
                       int16_t min, int16_t max);
