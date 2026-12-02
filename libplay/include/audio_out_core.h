/* SPDX-License-Identifier: MIT */
/* libplay: audio_out_core
 * Rules: pure C; digital gain ramp into the codec, codec HP/line mute bits
 * Public API: db->q15, ramp step/next, ANA_CTRL mute-bit update,
 *             SGTL5000 I2S_CTRL from the K66 I2S0 frame
 */
#pragma once

#include <stdint.h>

#define AUDIO_OUT_DB_MIN      (-60.0f)
#define AUDIO_OUT_DB_MAX      (0.0f)
#define AUDIO_OUT_RAMP_FRAMES 441u        /* 10 ms at 44.1 kHz */

#define HAL_AUDIO_OUT_HP      0x1u
#define HAL_AUDIO_OUT_LINE    0x2u
#define HAL_AUDIO_OUT_BOTH    (HAL_AUDIO_OUT_HP | HAL_AUDIO_OUT_LINE)

/* 0 dB -> 32768, -60 dB -> 32.  Clamped to the supported range. */
uint32_t audio_out_db_to_q15(float db);

/* Frames to move from `from` to `to` in `frames`, at least 1 when they
 * differ.  `next` clamps at the target. */
uint32_t audio_out_ramp_step(uint32_t from, uint32_t to, uint32_t frames);
uint32_t audio_out_ramp_next(uint32_t cur, uint32_t target, uint32_t step);

/* SGTL5000 CHIP_ANA_CTRL (0x0024): bit 4 mutes HP, bit 5 mutes line.
 * `mask` selects the outputs that stay unmuted. */
uint16_t audio_out_ana_ctrl(uint16_t ana, uint32_t mask);

/* I2S0 transmit frame (K66 is the clock master, the SGTL5000 a slave):
 * TCR4.FRSZ = 1 (2 words per frame), TCR5.W0W/WNW = 31 (32-bit words), so
 * the codec sees 64 SCLK per frame (64*Fs).  16-bit samples sit in the upper
 * half of each 32-bit slot. */
#define AUDIO_I2S0_TCR4       0x00011F1Bu
#define AUDIO_I2S0_TCR5       0x1F1F1F00u

/* SCLK cycles per frame implied by TCR4/TCR5: (FRSZ + 1) * (WNW + 1). */
uint32_t audio_out_i2s_sclk_per_frame(uint32_t tcr4, uint32_t tcr5);

/* SGTL5000 CHIP_I2S_CTRL (0x0006) for a 16-bit I2S slave stream.  In slave
 * mode SCLKFREQ (bit 8) must match the incoming SCLK: 0 = 64*Fs, 1 = 32*Fs.
 * (The old 0x0130 was a datasheet mismatch; the owner heard no
 * difference on the board.)  DLEN = 3 (16 bits), I2S mode, LRPOL 0. */
uint16_t audio_out_sgtl_i2s_ctrl(uint32_t sclk_per_frame);

/* SGTL5000 CHIP_SSS_CTRL (0x000A) playback route: DAC_SELECT = I2S_IN
 * (bits 5:4 = 1), DAP_SELECT = I2S_IN (bits 7:6 = 1).  DAC_LRSWAP (bit 12)
 * stays clear: with it set the Play loses the right channel. */
#define AUDIO_SGTL_SSS_PLAYBACK 0x0050u
#define AUDIO_SGTL_SSS_DAC_LRSWAP 0x1000u
