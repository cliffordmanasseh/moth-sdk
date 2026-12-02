/* SPDX-License-Identifier: MIT */
/* libplay: hal_knobs_map
 *
 * Rules: pure C; no ADC or I2C access
 * Public API: hal_knobs_touch_map(), hal_knobs_touch_channel(),
 *             hal_knobs_set_touch_mask(), hal_knobs_touch_mask(),
 *             hal_knobs_touched(), hal_knobs_value_from_raw(),
 *             hal_knobs_combine()
 */
/* hal_knobs_map.c -- touch-channel map and value combiner.
 *
 * The board has two touch controllers: 9 channels on bank 0 (I2C0) and
 * 8 channels on bank 1 (I2C2).  The 17 table entries cover the 15 knobs
 * once; -1 marks an unused channel.  The app fills the mask with
 * hal_knobs_set_touch_mask() once the driver reads the two chips.
 */
#include "hal_knobs.h"

static const int8_t touch_a[9] = { 1, 7, 12, 6, 0, 5, 11, -1, 10 };
static const int8_t touch_b[8] = { 8, 2, 13, 4, -1, 3, 9, 14 };
static uint16_t touch_mask;

/* Inverse of the two channel tables: logical knob 0..14 -> controller/channel.
 * Bank 0 is the 9-channel I2C0 controller, bank 1 is the 8-channel I2C2
 * controller. */
static const int8_t touch_knob_bank[15] =
    { 0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 1, 1 };
static const int8_t touch_knob_channel[15] =
    { 4, 0, 1, 5, 3, 5, 3, 1, 0, 6, 8, 6, 2, 2, 7 };

int hal_knobs_touch_map(int controller, int channel)
{
    if (controller == 0 && channel >= 0 && channel < 9) {
        return touch_a[channel];
    }
    if (controller == 1 && channel >= 0 && channel < 8) {
        return touch_b[channel];
    }
    return -1;
}

void hal_knobs_set_touch_mask(uint16_t mask)
{
    touch_mask = (uint16_t)(mask & 0x7FFFu);
}

uint16_t hal_knobs_touch_mask(void)
{
    return touch_mask;
}

int hal_knobs_touched(int knob)
{
    if (knob < 0 || knob >= HAL_KNOBS_TOUCH) return 0;
    return (touch_mask >> knob) & 1u;
}

int hal_knobs_touch_channel(int knob, int *bank, int *channel)
{
    if (knob < 0 || knob >= HAL_KNOBS_TOUCH) return -1;
    if (bank) *bank = touch_knob_bank[knob];
    if (channel) *channel = touch_knob_channel[knob];
    return 0;
}

/* An adc_map entry with bit 6 CLEAR selects the B-side channel (CFG2.MUXSEL=1);
 * bit 6 SET selects the A side.  The 15-slot knob mux pins PTB5/PTC11 are both
 * B-side (entries 0x8B/0x87). */
int hal_knobs_adc_side(uint8_t entry)
{
    return (entry & 0x40u) ? 0 : 1;
}

int hal_knobs_value_from_raw(uint16_t raw)
{
    if (raw > 4095u) raw = 4095u;
    return (int)(((uint32_t)raw * 127u + 2047u) / 4095u);
}

/* Type 0 sums the selected values, type 1 multiplies them as Q15, type 2 sums
 * with the v[2]/v[3] special case.  The result is clamped to [min, max]. */
int hal_knobs_combine(const int16_t v[4], uint8_t mask, uint8_t type,
                      int16_t min, int16_t max)
{
    int32_t out = 0;
    if (type == 1) {
        out = 0x8000;
        for (int i = 0; i < 4; i++) {
            if (mask & (1u << i)) {
                int32_t prod = out * v[i];
                if (prod < 0) prod += 0x7FFF;   /* round toward zero */
                out = prod >> 15;
            }
        }
    } else if (type == 2) {
        if (mask & 4u) {
            out = v[2];
            if (mask & 8u) out += v[3];
        } else {
            for (int i = 0; i < 4; i++) {
                if (mask & (1u << i)) out += v[i];
            }
        }
    } else if (type == 0) {
        for (int i = 0; i < 4; i++) {
            if (mask & (1u << i)) out += v[i];
        }
    } else {
        out = 0;
    }
    if (out < min) out = min;
    if (out > max) out = max;
    return (int)out;
}
