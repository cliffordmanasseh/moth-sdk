/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/hal_touch.c.  I2C is stubbed. */
#include <stdio.h>
#include <string.h>

#include "hal_touch.h"
#include "hal_knobs.h"

static int fail;
static uint8_t reg3, reg4;

int hal_i2c_read_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    (void)bus; (void)addr7;
    if (fail) return -1;
    if (reg == 3) *val = reg3;
    else if (reg == 4) *val = reg4;
    else *val = 0x5A;
    return 0;
}

int hal_i2c_write_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t val)
{
    (void)bus; (void)addr7; (void)reg; (void)val;
    return fail ? -1 : 0;
}

static int failures;

#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void test_state(void)
{
    CHECK(hal_touch_state(0x3F, 0x3FF) == 0xFFFF, "all bits");
    CHECK(hal_touch_state(0x01, 0x000) == 0x0001, "bit 0");
    CHECK(hal_touch_state(0x00, 0x001) == 0x0040, "bit 6");
    CHECK(hal_touch_state(0x20, 0x200) == 0x8020, "bit 5 and 15");
}

static void test_read(void)
{
    fail = 0; reg3 = 0x05; reg4 = 0x002;
    uint16_t s = 0;
    CHECK(hal_touch_read(0, &s) == 0, "read");
    CHECK(s == (uint16_t)(0x05 | (0x002u << 6)), "state %04X", s);
    fail = 1;
    CHECK(hal_touch_read(0, &s) == -1, "read fail");
    fail = 0;
    CHECK(hal_touch_init(0) == 0, "init");
    fail = 1;
    CHECK(hal_touch_init(0) == -1, "init fail");
    fail = 0;
}

static void test_knob_mask(void)
{
    /* Controller 0 channel 0 -> knob 1; channel 1 -> knob 7. */
    CHECK(hal_touch_knob_mask(0x0001, 0) == (1u << 1), "a ch0");
    CHECK(hal_touch_knob_mask(0x0002, 0) == (1u << 7), "a ch1");
    /* Controller 1 channel 0 -> knob 8; channel 1 -> knob 2. */
    CHECK(hal_touch_knob_mask(0x0001, 1) == (1u << 8), "b ch0");
    CHECK(hal_touch_knob_mask(0x0002, 1) == (1u << 2), "b ch1");
    /* Gaps and out-of-range channels are ignored. */
    CHECK(hal_touch_knob_mask(0x0080, 0) == 0, "a gap ch7");
    CHECK(hal_touch_knob_mask(0x0010, 1) == 0, "b gap ch4");
    CHECK(hal_touch_knob_mask(0xFFFF, 0) == 0x1CE3, "a all knobs");
    CHECK(hal_touch_knob_mask(0xFFFF, 1) == 0x631C, "b all knobs");
    CHECK((hal_touch_knob_mask(0xFFFF, 0) | hal_touch_knob_mask(0xFFFF, 1)) == 0x7FFF,
          "the two controllers cover all 15 knobs");
}

int main(void)
{
    test_state();
    test_read();
    test_knob_mask();
    if (failures) {
        printf("touch-test: %d failures\n", failures);
        return 1;
    }
    printf("touch-test: all checks passed\n");
    return 0;
}
