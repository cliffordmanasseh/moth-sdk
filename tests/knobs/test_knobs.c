/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/hal_knobs_map.c.  No hardware. */
#include <stdio.h>
#include <string.h>

#include "hal_knobs.h"

static int failures;

#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void test_touch_map(void)
{
    int seen[HAL_KNOBS_TOUCH];
    memset(seen, 0, sizeof seen);
    int count = 0;
    for (int c = 0; c < 9; c++) {
        int k = hal_knobs_touch_map(0, c);
        if (k >= 0) { CHECK(k < HAL_KNOBS_TOUCH, "a knob %d", k); seen[k]++; count++; }
        else CHECK(k == -1, "a gap %d", k);
    }
    for (int c = 0; c < 8; c++) {
        int k = hal_knobs_touch_map(1, c);
        if (k >= 0) { CHECK(k < HAL_KNOBS_TOUCH, "b knob %d", k); seen[k]++; count++; }
        else CHECK(k == -1, "b gap %d", k);
    }
    CHECK(count == HAL_KNOBS_TOUCH, "mapped %d knobs", count);
    for (int k = 0; k < HAL_KNOBS_TOUCH; k++) {
        CHECK(seen[k] == 1, "knob %d mapped %d times", k, seen[k]);
    }
    CHECK(hal_knobs_touch_map(0, 9) == -1, "controller 0 channel 9");
    CHECK(hal_knobs_touch_map(1, 8) == -1, "controller 1 channel 8");
}

static void test_adc_side(void)
{
    CHECK(hal_knobs_adc_side(0x8B) == 1, "encoder A 0x8B is B side");
    CHECK(hal_knobs_adc_side(0x87) == 1, "encoder B 0x87 is B side");
    CHECK(hal_knobs_adc_side(0x0E) == 1, "0x0E is B side");
    CHECK(hal_knobs_adc_side(0x40) == 0, "bit 6 set is A side");
    CHECK(hal_knobs_adc_side(0xC0) == 0, "0xC0 is A side");
}

static void test_value(void)
{
    CHECK(hal_knobs_value_from_raw(0) == 0, "raw 0");
    CHECK(hal_knobs_value_from_raw(4095) == 127, "raw 4095 = %d",
          hal_knobs_value_from_raw(4095));
    CHECK(hal_knobs_value_from_raw(2048) == 64, "raw 2048 = %d",
          hal_knobs_value_from_raw(2048));
    CHECK(hal_knobs_value_from_raw(5000) == 127, "raw clamp");
}

static void test_touch_mask(void)
{
    hal_knobs_set_touch_mask(0x0005);
    CHECK(hal_knobs_touched(0) == 1, "knob 0");
    CHECK(hal_knobs_touched(1) == 0, "knob 1");
    CHECK(hal_knobs_touched(2) == 1, "knob 2");
    CHECK(hal_knobs_touched(15) == 0, "knob 15");
    CHECK(hal_knobs_touch_mask() == 5, "mask %u", hal_knobs_touch_mask());
}

static void test_combine(void)
{
    int16_t v[4] = { 10, 20, 30, 40 };
    CHECK(hal_knobs_combine(v, 0x5, 0, 0, 100) == 40, "sum 0+2");
    CHECK(hal_knobs_combine(v, 0xF, 0, 0, 100) == 100, "sum clamp");
    CHECK(hal_knobs_combine(v, 0xF, 0, 0, 25) == 25, "sum low clamp");
    CHECK(hal_knobs_combine(v, 0x4, 2, 0, 100) == 30, "type2 v2");
    CHECK(hal_knobs_combine(v, 0xC, 2, 0, 100) == 70, "type2 v2+v3");

    int16_t q[4] = { 0x4000, 0x2000, 0x1000, 0x0800 };
    CHECK(hal_knobs_combine(q, 0x3, 1, 0, 0x7FFF) == 0x1000,
          "Q15 product = %d", hal_knobs_combine(q, 0x3, 1, 0, 0x7FFF));
    CHECK(hal_knobs_combine(q, 0x0, 1, 0, 0x7FFF) == 0x7FFF,
          "empty Q15 clamps to max");
    CHECK(hal_knobs_combine(v, 0xF, 9, 0, 100) == 0, "unknown type");
}

int main(void)
{
    test_touch_map();
    test_adc_side();
    test_value();
    test_touch_mask();
    test_combine();
    if (failures) {
        printf("knob-test: %d failures\n", failures);
        return 1;
    }
    printf("knob-test: all checks passed\n");
    return 0;
}
