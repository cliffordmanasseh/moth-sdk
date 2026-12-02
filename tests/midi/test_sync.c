/* SPDX-License-Identifier: MIT */
/* Host tests for midi_sync_core.c: PLL lock, tempo change, beat/SPP and
 * clock-out scheduling.  No hardware; time is exact microseconds. */
#include "midi_sync_core.h"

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

static uint32_t q8_diff(uint32_t a, uint32_t b)
{
    return a > b ? a - b : b - a;
}

static void feed(midi_sync_core_t *c, uint32_t *t, uint32_t period,
                 int count, int jitter)
{
    for (int i = 0; i < count; i++) {
        int j = jitter ? (((i * 37) % (2 * jitter + 1)) - jitter) : 0;
        *t += (uint32_t)((int)period + j);
        midi_sync_core_clock(c, *t);
    }
}

int main(void)
{
    midi_sync_core_t c;
    uint32_t t = 1000000;

    midi_sync_core_init(&c, 120u * 256u);
    check(c.source == MIDI_SYNC_SRC_INTERNAL, "init source internal");
    check(c.bpm_q8 == 120u * 256u, "init bpm");

    midi_sync_core_set_source(&c, MIDI_SYNC_SRC_DIN);
    midi_sync_core_start(&c, t);
    feed(&c, &t, 20833, 96, 120);
    check(c.locked, "locked after 96 clocks");
    check(q8_diff(c.bpm_q8, 120u * 256u) <= 26,
          "120 BPM within 0.1 after 2 s");
    check(c.beat_q32 >= (4ull << 32) - 256ull &&
          c.beat_q32 <= (4ull << 32) + (1ull << 28),
          "beat advanced by 4 quarter notes");

    uint32_t t90 = t;
    uint64_t beat_before = c.beat_q32;
    feed(&c, &t90, 27778, 24, 120);
    uint64_t beat_delta = c.beat_q32 - beat_before;
    check(beat_delta >= (1ull << 32) - 256ull &&
          beat_delta <= (1ull << 32) + 256ull,
          "tempo change keeps the beat within one beat");
    feed(&c, &t90, 27778, 72, 120);
    check(q8_diff(c.bpm_q8, 90u * 256u) <= 26,
          "90 BPM locked within 2 s");

    midi_sync_core_stop(&c);
    uint64_t frozen = c.beat_q32;
    feed(&c, &t90, 27778, 4, 0);
    check(c.beat_q32 == frozen, "stop freezes beat");

    midi_sync_core_song_position(&c, 16);
    check(c.beat_q32 == (4ull << 32), "SPP 16 -> beat 4.0");
    check(midi_sync_core_beat_q16(&c) == 4u * 65536u, "beat q16");

    /* Clock-out scheduler at internal 120 BPM. */
    midi_sync_core_init(&c, 120u * 256u);
    midi_sync_core_set_clock_out(&c, 1, 0);
    midi_sync_core_start(&c, 1000);
    uint32_t j = 0;
    check(midi_sync_core_due(&c, 1000, &j) == 1, "first clock due");
    check(j == 0 && c.out_count == 1, "first clock jitter 0");
    check(midi_sync_core_due(&c, 20000, &j) == 0, "no early clock");
    check(midi_sync_core_due(&c, 21833, &j) == 1, "second clock due");
    check(midi_sync_core_due(&c, 43066, &j) == 1, "late clock due");
    check(j == 400, "late clock jitter 400 us");
    check(c.out_jitter_max_us == 400, "jitter max");
    check(c.out_drops == 0, "no drops at one late tick");

    /* Internal 90 BPM period is 27778 us. */
    midi_sync_core_set_internal_bpm(&c, 90u * 256u);
    midi_sync_core_stop(&c);
    midi_sync_core_start(&c, 100000);
    check(midi_sync_core_due(&c, 100000, &j) == 1, "90 start clock");
    check(midi_sync_core_due(&c, 127778, &j) == 1, "90 second clock");
    check(c.out_period_us >= 27777u && c.out_period_us <= 27778u,
          "90 BPM period");

    printf("midi-sync-test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
