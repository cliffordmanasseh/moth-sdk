/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/hal_input.c queue invariants. */
#include <stdio.h>
#include <stdint.h>

#include "play_hal.h"
#include "hal_keypad.h"
#include "hal_buttons_mux.h"

static int mux_polls;
void hal_keypad_init(void) { }
int hal_buttons_mux_poll(void) { mux_polls++; return 0; }

static int checks, failures;
#define CHECK(c, msg) do { \
    checks++; \
    if (!(c)) { failures++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

int main(void)
{
    hal_event ev;
    hal_input_init();
    CHECK(!hal_input_poll(&ev), "empty after init");

    hal_input_tick();
    CHECK(mux_polls == 1, "tick calls mux poll");
    hal_input_push(HAL_EV_BUTTON, 17, 1);
    hal_input_tick();
    hal_input_push(HAL_EV_PAD, 42, 0);

    CHECK(hal_input_poll(&ev) && ev.type == HAL_EV_BUTTON &&
          ev.id == 17 && ev.value == 1 && ev.tick == 1, "first event intact");
    CHECK(hal_input_poll(&ev) && ev.type == HAL_EV_PAD &&
          ev.id == 42 && ev.value == 0 && ev.tick == 2, "second event intact");
    CHECK(!hal_input_poll(&ev), "empty after drain");

    /* Fill 63 slots (Q_MASK=63), verify overflow drops without wrapping. */
    for (int i = 0; i < 70; i++)
        hal_input_push(HAL_EV_PAD, (uint8_t)i, (int16_t)(i * 2));
    int count = 0;
    while (hal_input_poll(&ev)) {
        CHECK(ev.id == (uint8_t)count && ev.value == (int16_t)(count * 2),
              "FIFO order preserved across overflow");
        count++;
    }
    CHECK(count == 63, "queue holds exactly 63 events");

    /* Wrap around the ring buffer. */
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < 20; i++)
            hal_input_push(HAL_EV_BUTTON, (uint8_t)(round * 20 + i), 1);
        for (int i = 0; i < 20; i++)
            CHECK(hal_input_poll(&ev) && ev.id == (uint8_t)(round * 20 + i),
                  "ring wrap matches");
    }
    CHECK(!hal_input_poll(&ev), "empty after wrap");

    printf("input-test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
