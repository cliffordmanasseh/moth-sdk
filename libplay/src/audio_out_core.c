/* SPDX-License-Identifier: MIT */
/* libplay: audio_out_core -- click-free output level and output select.
 * Rules: digital gain ramp; codec HP/line mute bits
 * Public API: audio_out_db_to_q15/ramp/ana_ctrl
 *
 * The SGTL5000 headphone/line volumes are left at the hardware values.  The
 * level control is a digital gain ramp in the DMA ISR, so a dB step never
 * writes a codec volume register mid-waveform.  The codec ANA_CTRL bits are
 * only changed after the caller has ramped to mute.
 */
#include "audio_out_core.h"

#include <math.h>

uint32_t audio_out_db_to_q15(float db)
{
    if (db < AUDIO_OUT_DB_MIN) db = AUDIO_OUT_DB_MIN;
    if (db > AUDIO_OUT_DB_MAX) db = AUDIO_OUT_DB_MAX;
    float g = powf(10.0f, db / 20.0f) * 32768.0f;
    if (g >= 32768.0f) return 32768u;
    if (g <= 0.0f) return 0u;
    return (uint32_t)(g + 0.5f);
}

uint32_t audio_out_ramp_step(uint32_t from, uint32_t to, uint32_t frames)
{
    uint32_t diff = (from > to) ? (from - to) : (to - from);
    if (diff == 0) return 0;
    if (frames == 0) return diff;
    uint32_t step = (diff + frames - 1u) / frames;
    return step ? step : 1u;
}

uint32_t audio_out_ramp_next(uint32_t cur, uint32_t target, uint32_t step)
{
    if (cur < target) {
        uint32_t n = cur + step;
        return (n < cur || n > target) ? target : n;
    }
    if (cur > target) {
        uint32_t n = cur - step;
        return (n > cur || n < target) ? target : n;
    }
    return cur;
}

uint16_t audio_out_ana_ctrl(uint16_t ana, uint32_t mask)
{
    if (mask & HAL_AUDIO_OUT_HP)
        ana &= (uint16_t)~0x0010u;
    else
        ana |= 0x0010u;
    if (mask & HAL_AUDIO_OUT_LINE)
        ana &= (uint16_t)~0x0020u;
    else
        ana |= 0x0020u;
    return ana;
}

uint32_t audio_out_i2s_sclk_per_frame(uint32_t tcr4, uint32_t tcr5)
{
    uint32_t words = ((tcr4 >> 16) & 0x1Fu) + 1u;
    uint32_t bits = ((tcr5 >> 24) & 0x1Fu) + 1u;
    return words * bits;
}

uint16_t audio_out_sgtl_i2s_ctrl(uint32_t sclk_per_frame)
{
    uint16_t v = 0x0030u;                 /* DLEN = 16 bits, I2S format */
    if (sclk_per_frame == 32u)
        v |= 0x0100u;                     /* SCLKFREQ = 32*Fs */
    return v;
}
