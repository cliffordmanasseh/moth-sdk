/* SPDX-License-Identifier: MIT */
/* audio_sine -- audio output example: I2S0 + eDMA + SGTL5000.
 *
 * hal_audio_start() calls tone_cb() once per 128-frame block with float
 * buffers (-1..1); libplay converts them to 16-bit I2S.  The app starts
 * with a 1 kHz square wave; screen key 3 switches to 440 Hz (left) /
 * 880 Hz (right) sines.  Screen keys 1 and 2 switch the amplifier on and
 * off.  The page shows the measured block rate, CPU load and underruns.
 */
#include "play_hal.h"
#include "hal_buttons_mux.h"
#include "hal_timer.h"
#include <math.h>
#include <stdio.h>

#define SINE_SIZE 1024u
/* hal_buttons_mux.c reports button events as id = 8 + mux channel. */
#define KEY_AMP_ON   8u      /* screen key 1 */
#define KEY_AMP_OFF  11u     /* screen key 2 */
#define KEY_TONE     15u     /* screen key 3 */

static float sine_tab[SINE_SIZE];
static uint32_t phase_l, phase_r;
static uint32_t inc_l, inc_r;
static uint32_t square_phase, square_inc;
static volatile int square = 1;

static void tone_cb(float *left, float *right, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        if (square) {
            float v = (square_phase & 0x80000000u) ? 0.9f : -0.9f;
            left[i] = right[i] = v;
            square_phase += square_inc;
        } else {
            left[i]  = 0.8f * sine_tab[(phase_l >> 22) & (SINE_SIZE - 1u)];
            right[i] = 0.8f * sine_tab[(phase_r >> 22) & (SINE_SIZE - 1u)];
            phase_l += inc_l;
            phase_r += inc_r;
        }
    }
}

static uint32_t phase_inc(double hz)
{
    return (uint32_t)(hz * 4294967296.0 / (double)HAL_SAMPLE_RATE);
}

int main(void)
{
    hal_display_init();
    hal_buttons_mux_init();           /* screen keys -> HAL_EV_BUTTON */
    hal_timer_init();

    for (uint32_t i = 0; i < SINE_SIZE; i++)
        sine_tab[i] = sinf(2.0f * 3.14159265f * (float)i / (float)SINE_SIZE);
    inc_l = phase_inc(440.0);
    inc_r = phase_inc(880.0);
    square_inc = phase_inc(1000.0);

    hal_audio_start(tone_cb);              /* codec init, then amp on */
    int amp_on = 1;
    uint64_t start_us = hal_micros();
    uint32_t start_cbs = hal_audio_cb_count;
    uint32_t last_ms = 0;

    for (;;) {
        hal_event ev;
        while (hal_input_poll(&ev)) {
            if (ev.type != HAL_EV_BUTTON || !ev.value) continue;
            if (ev.id == KEY_AMP_ON)  { amp_on = 1; hal_audio_amp(1); }
            if (ev.id == KEY_AMP_OFF) { amp_on = 0; hal_audio_amp(0); }
            if (ev.id == KEY_TONE)    square = !square;
        }

        uint32_t now = hal_millis();
        if (now - last_ms < 500u) continue;
        last_ms = now;

        uint64_t elapsed = hal_micros() - start_us;
        uint32_t cbs = hal_audio_cb_count - start_cbs;
        uint32_t rate = elapsed ? (uint32_t)
            (((uint64_t)cbs * HAL_BLOCK_FRAMES * 1000000ull) / elapsed) : 0;
        uint32_t load = hal_audio_load();   /* percent x 100 */

        char l0[40], l1[40], l2[40], l3[40], l4[40];
        snprintf(l0, sizeof l0, "AUDIO SINE");
        snprintf(l1, sizeof l1, "TONE %s  AMP %s",
                 square ? "1 KHZ SQUARE" : "440/880 SINE", amp_on ? "ON" : "OFF");
        snprintf(l2, sizeof l2, "K1 AMP ON  K2 OFF  K3 TONE");
        snprintf(l3, sizeof l3, "RATE %u  CPU %u.%02u%%", (unsigned)rate,
                 (unsigned)(load / 100u), (unsigned)(load % 100u));
        snprintf(l4, sizeof l4, "UNDERRUNS %u", (unsigned)hal_audio_underruns);
        const char *lines[] = { l0, l1, l2, l3, l4 };
        hal_display_lines(lines, 5);
    }
}
