/* SPDX-License-Identifier: MIT */
/* libplay: midi_sync_core
 * Rules: pure C; caller supplies microseconds
 * Public API: midi_sync_core_*
 */
/* libplay: midi_sync_core -- PLL tempo follower and clock-out scheduler.
 *
 * Pure C: the caller supplies the microsecond timestamp, so the host test
 * can feed exact intervals and the board can feed the transport ISR time.
 * F8 = 24 ppqn; FA/FB/FC/F2 are handled by the HAL wrapper.
 */
#include "midi_sync_core.h"

#include <string.h>

#define BPM_MIN_Q8  (30u * 256u)
#define BPM_MAX_Q8  (300u * 256u)
#define BEAT_ONE_Q32 (1ull << 32)
#define BEAT_CLOCK_Q32 (BEAT_ONE_Q32 / 24ull)
#define CLOCK_MAX_US 1000000u

static uint32_t clamp_bpm(uint32_t bpm_q8)
{
    if (bpm_q8 < BPM_MIN_Q8) return BPM_MIN_Q8;
    if (bpm_q8 > BPM_MAX_Q8) return BPM_MAX_Q8;
    return bpm_q8;
}

static uint32_t period_from_bpm(uint32_t bpm_q8)
{
    if (bpm_q8 == 0) return 0;
    /* 60e6 us/min * 256 / (bpm_q8 * 24 clocks/beat) */
    return (uint32_t)(640000000ull / bpm_q8);
}

void midi_sync_core_init(midi_sync_core_t *c, uint32_t internal_bpm_q8)
{
    if (c == 0) return;
    memset(c, 0, sizeof *c);
    c->source = MIDI_SYNC_SRC_INTERNAL;
    c->internal_bpm_q8 = clamp_bpm(internal_bpm_q8);
    c->bpm_q8 = c->internal_bpm_q8;
    c->out_period_us = period_from_bpm(c->bpm_q8);
}

void midi_sync_core_set_source(midi_sync_core_t *c, midi_sync_source_t src)
{
    if (c == 0) return;
    c->source = src;
    c->locked = 0;
    c->period_us_q16 = 0;
    c->last_clock_us = 0;
    c->clock_count = 0;
    if (src == MIDI_SYNC_SRC_INTERNAL) {
        c->bpm_q8 = c->internal_bpm_q8;
        c->out_period_us = period_from_bpm(c->bpm_q8);
    }
}

void midi_sync_core_set_internal_bpm(midi_sync_core_t *c, uint32_t bpm_q8)
{
    if (c == 0) return;
    c->internal_bpm_q8 = clamp_bpm(bpm_q8);
    if (c->source == MIDI_SYNC_SRC_INTERNAL) {
        c->bpm_q8 = c->internal_bpm_q8;
        c->out_period_us = period_from_bpm(c->bpm_q8);
    }
}

void midi_sync_core_set_clock_out(midi_sync_core_t *c, int din, int usb)
{
    if (c == 0) return;
    c->clock_out_din = din ? 1u : 0u;
    c->clock_out_usb = usb ? 1u : 0u;
}

void midi_sync_core_clock(midi_sync_core_t *c, uint32_t now_us)
{
    if (c == 0 || c->source == MIDI_SYNC_SRC_INTERNAL)
        return;

    uint32_t dt = now_us - c->last_clock_us;
    if (c->last_clock_us != 0 && dt != 0 && dt < CLOCK_MAX_US) {
        uint64_t target = (uint64_t)dt << 16;
        if (c->period_us_q16 == 0) {
            c->period_us_q16 = target;
        } else {
            int64_t err = (int64_t)target - (int64_t)c->period_us_q16;
            c->period_us_q16 = (uint64_t)((int64_t)c->period_us_q16 +
                                          err / 8);
        }
        uint32_t period = (uint32_t)(c->period_us_q16 >> 16);
        if (period != 0) {
            c->bpm_q8 = (uint32_t)(((2500000ull << 8) + period / 2u) /
                                   period);
            c->locked = (c->clock_count >= 8u) ? 1u : 0u;
        }
    }
    c->last_clock_us = now_us;
    c->clock_count++;

    if (c->running)
        c->beat_q32 += BEAT_CLOCK_Q32;
}

void midi_sync_core_start(midi_sync_core_t *c, uint32_t now_us)
{
    if (c == 0) return;
    c->running = 1;
    c->beat_q32 = 0;
    c->spp = 0;
    c->out_next_us = now_us;
}

void midi_sync_core_continue(midi_sync_core_t *c, uint32_t now_us)
{
    if (c == 0) return;
    c->running = 1;
    c->out_next_us = now_us;
}

void midi_sync_core_stop(midi_sync_core_t *c)
{
    if (c == 0) return;
    c->running = 0;
    c->out_next_us = 0;
}

void midi_sync_core_song_position(midi_sync_core_t *c, uint16_t value)
{
    if (c == 0) return;
    c->spp = value;
    c->beat_q32 = (uint64_t)value * (BEAT_ONE_Q32 / 4ull);
}

int midi_sync_core_due(midi_sync_core_t *c, uint32_t now_us,
                       uint32_t *jitter_us)
{
    if (c == 0)
        return 0;
    if (!c->running || (!c->clock_out_din && !c->clock_out_usb))
        return 0;

    uint32_t period;
    if (c->source == MIDI_SYNC_SRC_INTERNAL) {
        c->bpm_q8 = c->internal_bpm_q8;
        period = period_from_bpm(c->bpm_q8);
    } else {
        period = (uint32_t)(c->period_us_q16 >> 16);
        if (!c->locked || period == 0)
            period = period_from_bpm(c->bpm_q8);
    }
    if (period == 0)
        return 0;

    c->out_period_us = period;
    if (c->out_next_us == 0)
        c->out_next_us = now_us;

    int32_t late = (int32_t)(now_us - c->out_next_us);
    if (late < 0)
        return 0;

    uint32_t jitter = (uint32_t)late;
    c->out_jitter_last_us = jitter;
    c->out_jitter_sum_us += jitter;
    if (jitter > c->out_jitter_max_us)
        c->out_jitter_max_us = jitter;
    if (jitter_us) *jitter_us = jitter;

    c->out_count++;
    c->out_next_us += period;
    if ((int32_t)(now_us - c->out_next_us) >= 0) {
        /* The tick was late by more than one period; do not burst. */
        c->out_drops++;
        c->out_next_us = now_us + period;
    }
    return 1;
}

uint32_t midi_sync_core_beat_q16(const midi_sync_core_t *c)
{
    if (c == 0) return 0;
    return (uint32_t)(c->beat_q32 >> 16);
}
