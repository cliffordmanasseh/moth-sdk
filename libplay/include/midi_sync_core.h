/* SPDX-License-Identifier: MIT */
/* libplay: midi_sync_core
 *
 * Rules: pure C, no hardware; time is a caller-supplied microsecond counter.
 * Public API: midi_sync_core_* (PLL, beat position, clock-out scheduler)
 */
#pragma once

#include <stdint.h>

typedef enum {
    MIDI_SYNC_SRC_INTERNAL = 0,
    MIDI_SYNC_SRC_DIN = 1,
    MIDI_SYNC_SRC_USB = 2,
} midi_sync_source_t;

/* 24 F8 clocks per quarter note.  bpm_q8 = BPM * 256.  beat_q32 uses
 * 1.0 beat = 1 << 32; the exposed helper returns 16.16 beats. */
typedef struct {
    midi_sync_source_t source;
    uint8_t  running;
    uint8_t  locked;
    uint8_t  clock_out_din;
    uint8_t  clock_out_usb;
    uint32_t internal_bpm_q8;
    uint32_t bpm_q8;
    uint64_t beat_q32;
    uint64_t period_us_q16;      /* filtered F8 interval */
    uint32_t last_clock_us;
    uint32_t clock_count;
    uint32_t out_period_us;
    uint32_t out_next_us;
    uint32_t out_count;
    uint32_t out_drops;
    uint32_t out_jitter_last_us;
    uint32_t out_jitter_max_us;
    uint32_t out_jitter_sum_us;
    uint16_t spp;
} midi_sync_core_t;

void midi_sync_core_init(midi_sync_core_t *c, uint32_t internal_bpm_q8);
void midi_sync_core_set_source(midi_sync_core_t *c, midi_sync_source_t src);
void midi_sync_core_set_internal_bpm(midi_sync_core_t *c, uint32_t bpm_q8);
void midi_sync_core_set_clock_out(midi_sync_core_t *c, int din, int usb);

/* Feed one external F8, timestamped by the transport ISR. */
void midi_sync_core_clock(midi_sync_core_t *c, uint32_t now_us);
void midi_sync_core_start(midi_sync_core_t *c, uint32_t now_us);
void midi_sync_core_continue(midi_sync_core_t *c, uint32_t now_us);
void midi_sync_core_stop(midi_sync_core_t *c);
void midi_sync_core_song_position(midi_sync_core_t *c, uint16_t value);

/* Call from the 10 kHz tick.  Returns 1 when an F8 is due. */
int midi_sync_core_due(midi_sync_core_t *c, uint32_t now_us,
                       uint32_t *jitter_us);

uint32_t midi_sync_core_beat_q16(const midi_sync_core_t *c);
