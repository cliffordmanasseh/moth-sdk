/* SPDX-License-Identifier: MIT */
/* libplay: hal_touch
 *
 * Rules: I2C access only through hal_i2c_read_reg/write_reg
 * Public API: hal_touch_init(), hal_touch_read(), hal_touch_state(),
 *             hal_touch_knob_mask()
 */
/* hal_touch.c -- the two I2C touch controllers (address 0x28).
 *
 * hal_touch_read() (the app calls it, e.g. every 25 ms) reads, per chip:
 *   r3 = read register 3, r4 = read register 4
 *   state = (r3 & 0x3F) | ((r4 & 0x3FF) << 6)
 * Each bit is one channel; hal_knobs_map maps channels to knobs 0..14.
 */
#include "hal_touch.h"
#include "hal_i2c.h"
#include "hal_knobs.h"

static const uint8_t init_pairs[][2] = {
    { 0x1E, 0x00 }, { 0x1F, 0x6F }, { 0x20, 0x30 }, { 0x21, 0xFF },
    { 0x22, 0x00 }, { 0x23, 0x00 }, { 0x24, 0xD4 }, { 0x26, 0x00 },
    { 0x27, 0xFF }, { 0x28, 0x00 }, { 0x2A, 0x00 }, { 0x37, 0x10 },
};

int hal_touch_init(uint8_t bus)
{
    uint8_t id = 0;
    if (hal_i2c_read_reg(bus, HAL_TOUCH_ADDR, 0xFD, &id) != 0) return -1;
    for (unsigned i = 0; i < sizeof init_pairs / sizeof init_pairs[0]; i++) {
        if (hal_i2c_write_reg(bus, HAL_TOUCH_ADDR, init_pairs[i][0],
                              init_pairs[i][1]) != 0) {
            return -1;
        }
    }
    return 0;
}

uint16_t hal_touch_state(uint8_t r3, uint16_t r4)
{
    return (uint16_t)((r3 & 0x3Fu) | ((uint16_t)(r4 & 0x3FFu) << 6));
}

int hal_touch_read(uint8_t bus, uint16_t *state)
{
    uint8_t r3 = 0, r4 = 0;
    if (state == 0) return -1;
    if (hal_i2c_read_reg(bus, HAL_TOUCH_ADDR, 3, &r3) != 0) return -1;
    if (hal_i2c_read_reg(bus, HAL_TOUCH_ADDR, 4, &r4) != 0) return -1;
    *state = hal_touch_state(r3, r4);
    return 0;
}

uint16_t hal_touch_knob_mask(uint16_t state, int controller)
{
    uint16_t mask = 0;
    int channels = controller == 0 ? 9 : 8;
    for (int c = 0; c < channels && c < HAL_TOUCH_CHANNELS; c++) {
        if ((state >> c) & 1u) {
            int knob = hal_knobs_touch_map(controller, c);
            if (knob >= 0 && knob < HAL_KNOBS_TOUCH) {
                mask |= (uint16_t)(1u << knob);
            }
        }
    }
    return mask;
}
