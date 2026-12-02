/* SPDX-License-Identifier: MIT */
/* libplay: hal_leds
 *
 * Rules: logical RGB frame only; hal_ws2812_frame owns the wire format
 * Public API: hal_leds_init(), hal_leds_clear(), hal_leds_set_index(),
 *             hal_leds_set_pad(), hal_leds_set_button(), hal_leds_brightness(),
 *             hal_leds_show(), hal_leds_frame()
 */
/* hal_leds.c -- the logical LED frame.
 *
 * hal_ws2812_frame() owns the wire transport (0x07/0x3F bit expansion).  This
 * file maps pad/button positions to chain indices and holds the RGB frame.
 * Every keypad id 0..159 owns two consecutive LEDs, 2*id and 2*id+1.  The
 * 160 pads are an 8-row x 20-column grid numbered row-major: pad = row*20 + col.
 * Columns 0..15 are the main block and columns 16..19 are the four rightmost
 * pads of the same row (ids 16..19, 36..39, ..., 156..159).  LEDs 320/321 are
 * the encoder-push/no-key pair.  The six mux buttons have no WS2812 index.
 */
#include "play_hal.h"
#include "hal_leds.h"

static uint8_t frame[HAL_LED_CHAIN * 3];
static uint8_t bright = 255;

static uint8_t scale(uint8_t c)
{
    return (uint8_t)(((uint16_t)c * bright + 127u) / 255u);
}

void hal_leds_init(void)
{
    hal_ws2812_init();
    hal_leds_clear();
}

void hal_leds_clear(void)
{
    for (int i = 0; i < (int)sizeof frame; i++) frame[i] = 0;
}

void hal_leds_set_index(int index, uint8_t r, uint8_t g, uint8_t b)
{
    if (index < 0 || index >= HAL_LED_CHAIN) return;
    frame[index * 3 + 0] = scale(r);
    frame[index * 3 + 1] = scale(g);
    frame[index * 3 + 2] = scale(b);
}

void hal_leds_set_keypad(int id, uint8_t r, uint8_t g, uint8_t b)
{
    if (id < 0 || id >= HAL_LED_KEYPAD) return;
    hal_leds_set_index(id * 2, r, g, b);
    hal_leds_set_index(id * 2 + 1, r, g, b);
}

int hal_leds_pad_index(int row, int col)
{
    if (row < 0 || row >= HAL_LED_PAD_ROWS ||
        col < 0 || col >= HAL_LED_PAD_COLS) return -1;
    return row * HAL_LED_PAD_COLS + col;
}

void hal_leds_set_pad(int row, int col, uint8_t r, uint8_t g, uint8_t b)
{
    int id = hal_leds_pad_index(row, col);
    if (id < 0) return;
    hal_leds_set_keypad(id, r, g, b);
}

void hal_leds_set_button(int id, uint8_t r, uint8_t g, uint8_t b)
{
    /* The six mux buttons have no WS2812 index; the chain is 160 keypad
     * pairs (0..319) + the no-key pair (320/321). */
    (void)id; (void)r; (void)g; (void)b;
}

void hal_leds_brightness(uint8_t b)
{
    bright = b;
}

void hal_leds_show(void)
{
    hal_ws2812_frame(frame, HAL_LED_CHAIN);
}

const uint8_t *hal_leds_frame(void)
{
    return frame;
}
