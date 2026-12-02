/* SPDX-License-Identifier: MIT */
/* Host tests for audio_out_core.c: dB mapping, ramp and SGTL5000 mute bits. */
#include "audio_out_core.h"

#include <stdio.h>

static int checks, failures;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

int main(void)
{
    check(audio_out_db_to_q15(0.0f) == 32768u, "0 dB = full scale");
    check(audio_out_db_to_q15(-60.0f) == 33u, "-60 dB rounds to 33");
    uint32_t q6 = audio_out_db_to_q15(-6.0f);
    check(q6 >= 16400u && q6 <= 16440u, "-6 dB near 0.501");
    check(audio_out_db_to_q15(-70.0f) == 33u, "-70 dB clamped");
    check(audio_out_db_to_q15(3.0f) == 32768u, "+3 dB clamped");

    uint32_t step = audio_out_ramp_step(0, 32768, AUDIO_OUT_RAMP_FRAMES);
    check(step == 75u, "ramp step 75");
    uint32_t g = 0;
    for (uint32_t i = 0; i < AUDIO_OUT_RAMP_FRAMES; i++)
        g = audio_out_ramp_next(g, 32768, step);
    check(g == 32768u, "ramp reaches full scale");
    g = audio_out_ramp_next(g, 32768, step);
    check(g == 32768u, "ramp clamps at target");

    step = audio_out_ramp_step(32768, 0, 441);
    g = 32768;
    for (uint32_t i = 0; i < 441; i++)
        g = audio_out_ramp_next(g, 0, step);
    check(g == 0u, "ramp reaches mute");

    check(audio_out_ana_ctrl(0x0026, HAL_AUDIO_OUT_HP) == 0x0026,
          "HP unmuted, line muted stays standard");
    check(audio_out_ana_ctrl(0x0026, HAL_AUDIO_OUT_BOTH) == 0x0006,
          "both outputs unmuted");
    check(audio_out_ana_ctrl(0x0026, HAL_AUDIO_OUT_LINE) == 0x0016,
          "line unmuted, HP muted");
    check(audio_out_ana_ctrl(0x0006, HAL_AUDIO_OUT_HP) == 0x0026,
          "line mute bit when HP selected");

    /* I2S: the codec SCLKFREQ must match the frame I2S0 actually sends. */
    uint32_t sclk = audio_out_i2s_sclk_per_frame(AUDIO_I2S0_TCR4,
                                                 AUDIO_I2S0_TCR5);
    check(sclk == 64u, "I2S0 frame is 64 SCLK (2 x 32-bit words)");
    check(audio_out_sgtl_i2s_ctrl(sclk) == 0x0030u,
          "64*Fs stream: CHIP_I2S_CTRL = 0x0030 (SCLKFREQ 0, 16-bit)");
    check((audio_out_sgtl_i2s_ctrl(sclk) & 0x0100u) == 0u,
          "SCLKFREQ clear on a 64*Fs stream");
    check(audio_out_sgtl_i2s_ctrl(32u) == 0x0130u, "32*Fs stream sets SCLKFREQ");

    /* SSS_CTRL: I2S -> DAC, and no DAC_LRSWAP (it drops the right channel). */
    check((AUDIO_SGTL_SSS_PLAYBACK & 0x30u) == 0x10u, "SSS DAC_SELECT = I2S_IN");
    check((AUDIO_SGTL_SSS_PLAYBACK & AUDIO_SGTL_SSS_DAC_LRSWAP) == 0u,
          "SSS DAC_LRSWAP clear (0x1050 loses the right channel)");
    printf("audio-out-test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
