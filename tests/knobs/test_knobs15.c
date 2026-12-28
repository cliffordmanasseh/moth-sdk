/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/hal_knobs15.c.  No ADC hardware. */
#include <stdio.h>
#include <string.h>

#include "hal_knobs15.h"
#include "hal_knobs.h"

/* The test calls the pure update path, not the ADC poll. */
uint16_t hal_knobs_adc(int channel) { (void)channel; return 0; }

static int failures;
#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void test_init(void)
{
    hal_knobs15_init();
    for (int k = 0; k < HAL_KNOBS15; k++) {
        const hal_knob15_t *s = hal_knobs15_get(k);
        CHECK(s != 0, "knob %d null", k);
        CHECK(s->value == 0 && s->delta == 0 && s->touched == 0, "knob %d init", k);
    }
    CHECK(hal_knobs15_get(15) == 0, "knob 15");
}

static void test_value_touch(void)
{
    hal_knobs15_init();
    hal_knobs_set_touch_mask(1u << 3);
    CHECK(hal_knobs15_update(3, 1000, 1200) == 0, "first update");
    const hal_knob15_t *s = hal_knobs15_get(3);
    CHECK(s->value == 3569, "value %u", s->value);   /* encoder_map_ab(1000,1200) */
    CHECK(s->delta == 0, "delta %d", s->delta);
    CHECK(s->touched == 1, "touched %u", s->touched);
    CHECK(hal_knobs15_get(4)->touched == 0, "knob 4 touched");
}

static void test_delta(void)
{
    hal_knobs15_init();
    CHECK(hal_knobs15_update(0, 0, 0) == 0, "0");
    CHECK(hal_knobs15_get(0)->value == 3122, "0 map %u", hal_knobs15_get(0)->value);
    CHECK(hal_knobs15_update(0, 400, 400) == 1, "400 step");
    CHECK(hal_knobs15_get(0)->delta == 1, "delta field");
    CHECK(hal_knobs15_update(1, 0, 0) == 0, "knob 1 independent");
    CHECK(hal_knobs15_get(1)->delta == 0, "knob 1 delta");
}

/* Steps that arrive between two takes (a long main-loop pass) all count;
 * a wobble that the filter scores 0 must not erase a pending step. */
static void test_take_accumulates(void)
{
    hal_knobs15_init();
    (void)hal_knobs15_update(0, 0, 0);
    CHECK(hal_knobs15_take_delta(0) == 0, "primed take");
    CHECK(hal_knobs15_update(0, 400, 400) == 1, "step 1");
    {
        /* Feed a steady ramp until the filter has emitted two more steps. */
        int got = 1, v = 400;
        while (got < 3 && v < 4000) {
            v += 40;
            got += hal_knobs15_update(0, (uint16_t)v, (uint16_t)v) != 0;
        }
        CHECK(got == 3, "ramp gave %d steps", got);
    }
    CHECK(hal_knobs15_take_delta(0) == 3, "three steps, one take");
    CHECK(hal_knobs15_take_delta(0) == 0, "taken");

    hal_knobs15_init();
    (void)hal_knobs15_update(1, 0, 0);
    CHECK(hal_knobs15_update(1, 400, 400) == 1, "step");
    (void)hal_knobs15_update(1, 380, 380);   /* above deadband, filter 0 */
    CHECK(hal_knobs15_take_delta(1) == 1, "wobble kept the step");
}

static void test_take_caps_backlog(void)
{
    int sum = 0, takes = 0, d;

    hal_knobs15_init();
    (void)hal_knobs15_update(2, 0, 0);
    for (int i = 0; i < 3; i++)
        (void)hal_knobs15_take_delta(2);
    /* Fake a 10-step backlog through the real filter path. */
    {
        int got = 0, v = 0;
        while (got < 10 && v < 60000) {
            v += 60;
            got += hal_knobs15_update(2, (uint16_t)(v & 0xFFF),
                                      (uint16_t)(v & 0xFFF)) != 0;
        }
        CHECK(got == 10, "backlog %d", got);
    }
    while ((d = hal_knobs15_take_delta(2)) != 0) {
        CHECK(d <= 4 && d >= -4, "take %d over cap", d);
        sum += d < 0 ? -d : d;
        takes++;
    }
    CHECK(sum == 10, "backlog handed out %d", sum);
    CHECK(takes >= 3, "spread over %d takes", takes);
}

static void test_wrap_deadband(void)
{
    hal_knobs15_init();
    /* Prime near 4095: encoder_map_ab(200, 2041) == 4092. */
    CHECK(hal_knobs15_update(5, 200, 2041) == 0, "prime wrap hi");
    CHECK(hal_knobs15_get(5)->value == 4092, "hi val %u",
          hal_knobs15_get(5)->value);
    /* encoder_map_ab(200, 2047) == 0 -> wrapped diff +4 < 16: ignored! */
    CHECK(hal_knobs15_update(5, 200, 2047) == 0, "wrap jitter step");
    CHECK(hal_knobs15_get(5)->value == 4092, "wrap jitter bypassed deadband: %u",
          hal_knobs15_get(5)->value);
    /* encoder_map_ab(200, 2077) == 14 -> wrapped diff +18 >= 16: accepted! */
    (void)hal_knobs15_update(5, 200, 2077);
    CHECK(hal_knobs15_get(5)->value == 14, "wrap move rejected: %u",
          hal_knobs15_get(5)->value);
}

int main(void)
{
    test_init();
    test_value_touch();
    test_delta();
    test_take_accumulates();
    test_take_caps_backlog();
    test_wrap_deadband();
    if (failures) {
        printf("knob15-test: %d failures\n", failures);
        return 1;
    }
    printf("knob15-test: all checks passed\n");
    return 0;
}
