/* SPDX-License-Identifier: MIT */
/* libplay: hal_knobs15 -- the 15 knobs.
 * Rules: raw samples arrive from the 1 ms mux pipeline (hal_buttons_mux.c);
 *        touch state from hal_knobs_map
 * Public API: hal_knobs15_init(), hal_knobs15_update(), hal_knobs15_get(),
 *             hal_knobs15_take_delta(), hal_knobs15_slot(),
 *             hal_knobs15_get_knob(), hal_knobs15_knob_for_slot()
 *
 * The mux pipeline samples the two mux-output channels (logical 50/38) for
 * each slot and passes them to hal_knobs15_set_raw().  When both axes of a
 * slot have arrived they are mapped to one 12-bit value and fed to that
 * knob's delta filter.  Changes smaller than HAL_KNOB15_DEADBAND are ignored.
 */
#include "play_hal.h"
#include "hal_knobs.h"
#include "hal_knobs15.h"
#include "encoder_core.h"
#include "hal_encoder.h"

#define HAL_KNOB15_DEADBAND 16

/* Printed legend index -> mux slot.  All 15 slots 0..14 are identity-mapped
 * on hardware. */
static const uint8_t knob_slot[HAL_KNOBS15] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14
};

static encoder_filter_t filters[HAL_KNOBS15];
static hal_knob15_t state[HAL_KNOBS15];
static uint8_t primed[HAL_KNOBS15];
static uint16_t stable[HAL_KNOBS15];
/* Main-loop side only: how many of filters[].steps take_delta() has handed
 * out.  The ISR never touches it. */
static int32_t consumed[HAL_KNOBS15];

/* Latest raw axis values from the 1 ms mux pipeline.  A and B are sampled on
 * different ticks (the ADC converts one channel at a time), so the pair is
 * handed to hal_knobs15_update() when both have arrived. */
static uint16_t raw_a[HAL_KNOBS15], raw_b[HAL_KNOBS15];
static uint8_t have_a[HAL_KNOBS15], have_b[HAL_KNOBS15];

void hal_knobs15_init(void)
{
    for (int i = 0; i < HAL_KNOBS15; i++) {
        encoder_filter_reset(&filters[i], HAL_ENCODER_THRESHOLD_SHIFT);
        state[i].value = 0;
        state[i].delta = 0;
        state[i].touched = 0;
        primed[i] = 0;
        stable[i] = 0;
        consumed[i] = 0;
        raw_a[i] = raw_b[i] = 0;
        have_a[i] = have_b[i] = 0;
    }
}

int hal_knobs15_update(int knob, uint16_t a, uint16_t b)
{
    if (knob < 0 || knob >= HAL_KNOBS15) return 0;
    uint16_t value = encoder_map_ab(a, b);
    if (!primed[knob]) {
        filters[knob].last = (int16_t)value;
        primed[knob] = 1;
        stable[knob] = value;
        state[knob].value = value;
        state[knob].delta = 0;
        state[knob].touched = (uint8_t)hal_knobs_touched(knob);
        return 0;
    }
    int diff = (int)(((uint32_t)(value - stable[knob]) + 2048u) & 4095u) - 2048;
    if (diff < 0) diff = -diff;
    if (diff < HAL_KNOB15_DEADBAND) {
        state[knob].touched = (uint8_t)hal_knobs_touched(knob);
        return 0;
    }
    stable[knob] = value;
    int step = encoder_filter_step(&filters[knob], (int16_t)value);
    state[knob].value = value;
    state[knob].delta = (int16_t)step;
    state[knob].touched = (uint8_t)hal_knobs_touched(knob);
    return step;
}

/* Called by the 1 ms mux owner with one axis result for one slot.  When the
 * other axis arrives, run the phase update on the pair. */
void hal_knobs15_set_raw(int slot, int axis, uint16_t value)
{
    if (slot < 0 || slot >= HAL_KNOBS15) return;
    if (axis == 0) {
        raw_a[slot] = value;
        have_a[slot] = 1;
    } else {
        raw_b[slot] = value;
        have_b[slot] = 1;
    }
    if (have_a[slot] && have_b[slot]) {
        hal_knobs15_update(slot, raw_a[slot], raw_b[slot]);
        have_a[slot] = have_b[slot] = 0;
    }
}

uint16_t hal_knobs15_get_raw(int slot, int axis)
{
    if (slot < 0 || slot >= HAL_KNOBS15) return 0;
    return axis ? raw_b[slot] : raw_a[slot];
}

/* Steps accepted since the last call.  state[].delta only holds the latest
 * pair update's step (the ISR overwrites it, a wobble writes 0), so a main
 * loop pass longer than one ~30 ms pair period lost detents.  Instead this
 * reads the filter's running step count, which the 1 ms ISR already keeps:
 * one aligned 32-bit read is atomic on the M4, so no lock and no change to
 * the ISR.  A backlog after a long pass is handed out at most
 * HAL_KNOB15_TAKE_MAX per call so it does not land as one accelerated jump;
 * the rest follows on the next polls. */
#define HAL_KNOB15_TAKE_MAX 4
int hal_knobs15_take_delta(int slot)
{
    if (slot < 0 || slot >= HAL_KNOBS15) return 0;
    int32_t now = *(volatile int32_t *)&filters[slot].steps;
    int32_t d = now - consumed[slot];
    if (d > HAL_KNOB15_TAKE_MAX) d = HAL_KNOB15_TAKE_MAX;
    if (d < -HAL_KNOB15_TAKE_MAX) d = -HAL_KNOB15_TAKE_MAX;
    consumed[slot] += d;
    state[slot].delta = 0;
    return (int)d;
}

const hal_knob15_t *hal_knobs15_get(int slot)
{
    if (slot < 0 || slot >= HAL_KNOBS15) return 0;
    return &state[slot];
}

int hal_knobs15_slot(int knob)
{
    if (knob < 0 || knob >= HAL_KNOBS15) return -1;
    return knob_slot[knob];
}

const hal_knob15_t *hal_knobs15_get_knob(int knob)
{
    int slot = hal_knobs15_slot(knob);
    return slot < 0 ? 0 : &state[slot];
}

int hal_knobs15_knob_for_slot(int slot)
{
    if (slot < 0 || slot >= HAL_KNOBS15) return -1;
    for (int k = 0; k < HAL_KNOBS15; k++) {
        if (knob_slot[k] == slot) return k;
    }
    return -1;
}
