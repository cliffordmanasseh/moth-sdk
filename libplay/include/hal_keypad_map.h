/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* TCA8418 scancode tables for left/I2C0 and right/I2C2 keypads.
 * Index = (TCA key code & 0x7F) - 1; value = pad id 0..159. */
int hal_keypad_decode(uint8_t chip, uint8_t code, uint8_t pressed,
                      uint16_t *pad);
/* Raw table lookup: pad id 0..159, or 0xFF for an unused key. */
uint8_t hal_keypad_pad_id(uint8_t chip, uint8_t code);
