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

int main(void)
{
    test_init();
    test_value_touch();
    test_delta();
    if (failures) {
        printf("knob15-test: %d failures\n", failures);
        return 1;
    }
    printf("knob15-test: all checks passed\n");
    return 0;
}
