/* SPDX-License-Identifier: MIT */
/* libplay: hal_leds -- pad and button LEDs (WS2812 chain).
 *
 * Rules: logical RGB frame only; hal_ws2812_frame owns the wire format
 * Public API: hal_leds_init(), hal_leds_clear(), hal_leds_set_index(),
 *             hal_leds_set_pad(), hal_leds_set_button(), hal_leds_brightness(),
 *             hal_leds_show(), hal_leds_frame()
 */
#pragma once

#include <stdint.h>

#define HAL_LED_CHAIN 322
#define HAL_LED_PADS 160          /* 8 rows x 20 columns, id = row*20+col */
#define HAL_LED_KEYPAD 160        /* 0..159, two LEDs each */
#define HAL_LED_PAD_ROWS 8
#define HAL_LED_PAD_COLS 20

void hal_leds_init(void);
void hal_leds_clear(void);
void hal_leds_set_index(int index, uint8_t r, uint8_t g, uint8_t b);
void hal_leds_set_pad(int row, int col, uint8_t r, uint8_t g, uint8_t b);
int  hal_leds_pad_index(int row, int col);  /* keypad id for a physical pad */
void hal_leds_set_keypad(int id, uint8_t r, uint8_t g, uint8_t b);
void hal_leds_set_button(int id, uint8_t r, uint8_t g, uint8_t b); /* no WS2812 index */
void hal_leds_brightness(uint8_t b);
void hal_leds_show(void);

/* The logical RGB frame (HAL_LED_CHAIN x RGB), for host tests. */
const uint8_t *hal_leds_frame(void);
