/* SPDX-License-Identifier: MIT */
/* libplay: hal_midi_sync
 *
 * Rules: core is pure C; this wrapper owns the transport clock counters
 * Public API: init/set_source/set_bpm/set_clock_out/poll/feed/tick/send
 */
#pragma once

#include <stdint.h>
#include "midi.h"
#include "midi_port.h"
#include "midi_sync_core.h"

typedef struct {
    midi_sync_core_t core;
    uint32_t seen_din;
    uint32_t seen_usb;
    uint32_t tx_errors;
    uint8_t  out_din;
    uint8_t  out_usb;
} hal_midi_sync_t;

void hal_midi_sync_init(uint32_t internal_bpm_q8);
void hal_midi_sync_set_source(midi_sync_source_t src);
void hal_midi_sync_set_internal_bpm(uint32_t bpm_q8);
void hal_midi_sync_set_clock_out(int din, int usb);

/* Feed the selected transport's F8 counter; call from the main loop. */
void hal_midi_sync_poll(uint32_t now_us);

/* Feed a non-clock MIDI message (FA/FB/FC/F2) from the app's midi_poll(). */
void hal_midi_sync_feed_msg(const midi_msg_t *m, uint32_t now_us,
                            enum midi_port port);

/* Call from the 10 kHz tick; sends F8 on the selected clock-out ports. */
void hal_midi_sync_tick(uint32_t now_us);

int  hal_midi_sync_send_start(uint32_t now_us);
int  hal_midi_sync_send_continue(uint32_t now_us);
int  hal_midi_sync_send_stop(uint32_t now_us);
int  hal_midi_sync_send_song_position(uint16_t value, uint32_t now_us);

void hal_midi_sync_get(hal_midi_sync_t *out);
