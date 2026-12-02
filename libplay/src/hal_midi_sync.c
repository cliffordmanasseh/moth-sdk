/* SPDX-License-Identifier: MIT */
/* libplay: hal_midi_sync -- transport wrapper for midi_sync_core.
 * Rules: transport clock counters; 10 kHz clock-out tick
 * Public API: hal_midi_sync_*
 *
 * DIN F8 timestamps come from the UART4 ISR; USB F8 timestamps come from the
 * USB-MIDI packet handler.  The app polls both transports, feeds FA/FB/FC/F2
 * through hal_midi_sync_feed_msg(), and calls hal_midi_sync_tick() from the
 * 10 kHz PIT.
 */
#include "hal_midi_sync.h"

#include <string.h>

#include "play_hal.h"

static hal_midi_sync_t sync;
static int send_msg(const midi_msg_t *m);

void hal_midi_sync_init(uint32_t internal_bpm_q8)
{
    memset(&sync, 0, sizeof sync);
    midi_sync_core_init(&sync.core, internal_bpm_q8);
    sync.seen_din = midi_port_clock_count(MIDI_PORT_DIN);
    sync.seen_usb = midi_port_clock_count(MIDI_PORT_USB);
    sync.out_din = 0;
    sync.out_usb = 0;
}

void hal_midi_sync_set_source(midi_sync_source_t src)
{
    midi_sync_core_set_source(&sync.core, src);
    sync.core.running = 0;
    sync.seen_din = midi_port_clock_count(MIDI_PORT_DIN);
    sync.seen_usb = midi_port_clock_count(MIDI_PORT_USB);
}

void hal_midi_sync_set_internal_bpm(uint32_t bpm_q8)
{
    midi_sync_core_set_internal_bpm(&sync.core, bpm_q8);
}

void hal_midi_sync_set_clock_out(int din, int usb)
{
    sync.out_din = din ? 1u : 0u;
    sync.out_usb = usb ? 1u : 0u;
    midi_sync_core_set_clock_out(&sync.core, din, usb);
}

void hal_midi_sync_poll(uint32_t now_us)
{
    if (sync.core.source == MIDI_SYNC_SRC_DIN) {
        uint32_t count = midi_port_clock_count(MIDI_PORT_DIN);
        if (count != sync.seen_din) {
            uint32_t ts = midi_port_last_clock_us(MIDI_PORT_DIN);
            while (sync.seen_din != count) {
                midi_sync_core_clock(&sync.core, ts);
                sync.seen_din++;
            }
        }
    } else if (sync.core.source == MIDI_SYNC_SRC_USB) {
        uint32_t count = midi_port_clock_count(MIDI_PORT_USB);
        if (count != sync.seen_usb) {
            uint32_t ts = midi_port_last_clock_us(MIDI_PORT_USB);
            while (sync.seen_usb != count) {
                midi_sync_core_clock(&sync.core, ts);
                sync.seen_usb++;
            }
        }
    } else {
        sync.seen_din = midi_port_clock_count(MIDI_PORT_DIN);
        sync.seen_usb = midi_port_clock_count(MIDI_PORT_USB);
    }
    (void)now_us;
}

void hal_midi_sync_feed_msg(const midi_msg_t *m, uint32_t now_us,
                            enum midi_port port)
{
    if (m == 0)
        return;
    if (sync.core.source == MIDI_SYNC_SRC_INTERNAL)
        return;
    if (sync.core.source == MIDI_SYNC_SRC_DIN && port != MIDI_PORT_DIN)
        return;
    if (sync.core.source == MIDI_SYNC_SRC_USB && port != MIDI_PORT_USB)
        return;

    switch (m->type) {
    case MIDI_MSG_START:
        (void)send_msg(m);
        midi_sync_core_start(&sync.core, now_us);
        break;
    case MIDI_MSG_CONTINUE:
        (void)send_msg(m);
        midi_sync_core_continue(&sync.core, now_us);
        break;
    case MIDI_MSG_STOP:
        (void)send_msg(m);
        midi_sync_core_stop(&sync.core);
        break;
    case MIDI_MSG_SONG_POSITION:
        (void)send_msg(m);
        midi_sync_core_song_position(&sync.core, m->value);
        break;
    default:
        break;
    }
}

void hal_midi_sync_tick(uint32_t now_us)
{
    uint32_t jitter = 0;
    if (!midi_sync_core_due(&sync.core, now_us, &jitter))
        return;
    midi_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = MIDI_MSG_CLOCK;
    if (sync.out_din && midi_send(MIDI_PORT_DIN, &m) != 0)
        sync.tx_errors++;
    if (sync.out_usb && midi_send(MIDI_PORT_USB, &m) != 0)
        sync.tx_errors++;
}

static int send_msg(const midi_msg_t *m)
{
    int rc = 0;
    if (sync.out_din && midi_send(MIDI_PORT_DIN, m) != 0)
        rc = -1;
    if (sync.out_usb && midi_send(MIDI_PORT_USB, m) != 0)
        rc = -1;
    if (rc != 0)
        sync.tx_errors++;
    return rc;
}

int hal_midi_sync_send_start(uint32_t now_us)
{
    midi_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = MIDI_MSG_START;
    int rc = send_msg(&m);
    midi_sync_core_start(&sync.core, now_us);
    return rc;
}

int hal_midi_sync_send_continue(uint32_t now_us)
{
    midi_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = MIDI_MSG_CONTINUE;
    int rc = send_msg(&m);
    midi_sync_core_continue(&sync.core, now_us);
    return rc;
}

int hal_midi_sync_send_stop(uint32_t now_us)
{
    (void)now_us;
    midi_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = MIDI_MSG_STOP;
    int rc = send_msg(&m);
    midi_sync_core_stop(&sync.core);
    return rc;
}

int hal_midi_sync_send_song_position(uint16_t value, uint32_t now_us)
{
    (void)now_us;
    midi_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = MIDI_MSG_SONG_POSITION;
    m.value = value;
    m.data1 = (uint8_t)(value & 0x7Fu);
    m.data2 = (uint8_t)((value >> 7) & 0x7Fu);
    int rc = send_msg(&m);
    midi_sync_core_song_position(&sync.core, value);
    return rc;
}

void hal_midi_sync_get(hal_midi_sync_t *out)
{
    if (out)
        *out = sync;
}
