/* SPDX-License-Identifier: MIT */
/* libplay: hal_touch
 *
 * Rules: I2C access only through hal_i2c_read_reg/write_reg
 * Public API: hal_touch_init(), hal_touch_read(), hal_touch_state(),
 *             hal_touch_knob_mask()
 */
#pragma once

#include <stdint.h>

#define HAL_TOUCH_ADDR 0x28
#define HAL_TOUCH_CHANNELS 16

int  hal_touch_init(uint8_t bus);
int  hal_touch_read(uint8_t bus, uint16_t *state);
uint16_t hal_touch_state(uint8_t r3, uint16_t r4);
uint16_t hal_touch_knob_mask(uint16_t state, int controller);
