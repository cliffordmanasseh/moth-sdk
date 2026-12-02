/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/hal_leds.c.  The WS2812 transport is stubbed. */
#include <stdio.h>
#include <string.h>

#include "play_hal.h"
#include "hal_leds.h"

void hal_ws2812_init(void) { }
void hal_ws2812_frame(const uint8_t *rgb, int n) { (void)rgb; (void)n; }

static int failures;

#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void test_pad_map(void)
{
    hal_leds_init();
    hal_leds_clear();
    hal_leds_set_pad(0, 0, 1, 2, 3);
    const uint8_t *f = hal_leds_frame();
    int i0 = hal_leds_pad_index(0, 0) * 2;
    CHECK(f[i0 * 3] == 1 && f[i0 * 3 + 1] == 2 && f[i0 * 3 + 2] == 3,
          "pad 0,0 led0");
    CHECK(f[(i0 + 1) * 3] == 1 && f[(i0 + 1) * 3 + 1] == 2 &&
          f[(i0 + 1) * 3 + 2] == 3, "pad 0,0 led1");

    hal_leds_set_pad(7, 15, 4, 5, 6);
    int idx = hal_leds_pad_index(7, 15) * 2;
    CHECK(f[idx * 3] == 4 && f[idx * 3 + 1] == 5 && f[idx * 3 + 2] == 6,
          "pad 7,15 led0");
    CHECK(f[(idx + 1) * 3] == 4, "pad 7,15 led1");
    CHECK(hal_leds_pad_index(0, 0) == 0, "pad 0,0 id");
    CHECK(hal_leds_pad_index(0, 15) == 15, "pad 0,15 id");
    CHECK(hal_leds_pad_index(0, 16) == 16, "pad 0,16 id");
    CHECK(hal_leds_pad_index(0, 19) == 19, "pad 0,19 id");
    CHECK(hal_leds_pad_index(1, 0) == 20, "pad 1,0 id");
    CHECK(hal_leds_pad_index(7, 0) == 140, "pad 7,0 id");
    CHECK(hal_leds_pad_index(7, 16) == 156, "pad 7,16 id");
    CHECK(hal_leds_pad_index(7, 19) == 159, "pad 7,19 id");

    /* Out-of-range pads have no index and must not write any LED. */
    CHECK(hal_leds_pad_index(8, 0) == -1, "pad 8,0 id");
    CHECK(hal_leds_pad_index(0, 20) == -1, "pad 0,20 id");
    CHECK(hal_leds_pad_index(-1, 0) == -1 && hal_leds_pad_index(0, -1) == -1,
          "negative pad id");
    uint8_t before[HAL_LED_CHAIN * 3];
    memcpy(before, f, sizeof before);
    hal_leds_set_pad(8, 0, 9, 9, 9);
    hal_leds_set_pad(0, 20, 9, 9, 9);
    CHECK(memcmp(before, f, sizeof before) == 0, "out-of-range pad wrote the frame");
}

static void test_pad_unique(void)
{
    hal_leds_clear();
    for (int r = 0; r < HAL_LED_PAD_ROWS; r++) {
        for (int c = 0; c < HAL_LED_PAD_COLS; c++) {
            int id = hal_leds_pad_index(r, c);
            hal_leds_set_pad(r, c, (uint8_t)id, (uint8_t)(id >> 8), 0x5A);
        }
    }
    const uint8_t *f = hal_leds_frame();
    for (int r = 0; r < HAL_LED_PAD_ROWS; r++) {
        for (int c = 0; c < HAL_LED_PAD_COLS; c++) {
            int id = hal_leds_pad_index(r, c);
            int a = id * 2, b = a + 1;
            CHECK(f[a * 3] == (uint8_t)id && f[a * 3 + 1] == (uint8_t)(id >> 8) &&
                  f[a * 3 + 2] == 0x5A, "pad %d,%d led0", r, c);
            CHECK(f[b * 3] == (uint8_t)id && f[b * 3 + 1] == (uint8_t)(id >> 8) &&
                  f[b * 3 + 2] == 0x5A, "pad %d,%d led1", r, c);
        }
    }
    int lit = 0;
    for (int i = 0; i < HAL_LED_CHAIN; i++) {
        if (f[i * 3] || f[i * 3 + 1] || f[i * 3 + 2]) lit++;
    }
    CHECK(lit == 320, "pad LEDs lit = %d (want 320)", lit);
}

static void test_keypad_map(void)
{
    hal_leds_clear();
    hal_leds_set_keypad(128, 10, 11, 12);
    hal_leds_set_keypad(159, 13, 14, 15);
    const uint8_t *f = hal_leds_frame();
    CHECK(f[256 * 3] == 10 && f[257 * 3] == 10, "keypad 128 pair");
    CHECK(f[318 * 3 + 2] == 15 && f[319 * 3 + 2] == 15, "keypad 159 pair");
    hal_leds_set_keypad(160, 1, 1, 1);
    CHECK(f[320 * 3] == 0 && f[321 * 3] == 0, "keypad 160 ignored");
}

static void test_brightness(void)
{
    hal_leds_clear();
    hal_leds_brightness(128);
    hal_leds_set_index(0, 200, 100, 50);
    const uint8_t *f = hal_leds_frame();
    CHECK(f[0] == 100 && f[1] == 50 && f[2] == 25, "brightness %u %u %u",
          f[0], f[1], f[2]);
    hal_leds_brightness(255);
}

static void test_frame_bounds(void)
{
    hal_leds_clear();
    hal_leds_set_index(HAL_LED_CHAIN - 1, 7, 8, 9);
    const uint8_t *f = hal_leds_frame();
    CHECK(f[(HAL_LED_CHAIN - 1) * 3] == 7, "last led");
    hal_leds_set_index(HAL_LED_CHAIN, 1, 1, 1);
    hal_leds_set_index(-1, 1, 1, 1);
    CHECK(f[0] == 0, "out-of-range index ignored");
}

int main(void)
{
    test_pad_map();
    test_pad_unique();
    test_keypad_map();
    test_brightness();
    test_frame_bounds();
    if (failures) {
        printf("led-test: %d failures\n", failures);
        return 1;
    }
    printf("led-test: all checks passed\n");
    return 0;
}
