/* SPDX-License-Identifier: MIT */
/* midi_port.h -- one MIDI API over the DIN (UART4) and USB-MIDI transports.
 *
 * The byte layer is midi.h; the drivers are hal_midi_uart.c and the
 * HAL_USB_MIDI=1 side of hal_usb.c.  This header is the only API an app needs:
 *
 *   midi_send(MIDI_PORT_DIN, &msg);      0, or -1 if the TX ring is full
 *   while (midi_poll(MIDI_PORT_USB, &msg)) { ... }
 *   midi_stats(MIDI_PORT_DIN, &stats);
 *
 * No allocation; safe from the main loop.  The RX side is filled by the UART4
 * IRQ and the USB handler.  A SysEx pointer returned by midi_poll() is valid
 * until the next poll on the same port.
 */
#pragma once

#include <stdint.h>
#include "midi.h"

enum midi_port {
    MIDI_PORT_USB = 0,
    MIDI_PORT_DIN = 1,
};

typedef struct {
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_messages;
    uint32_t tx_messages;
    uint32_t rx_overrun;    /* UART S1.OR */
    uint32_t rx_framing;    /* UART S1.FE */
    uint32_t rx_noise;      /* UART S1.NF */
    uint32_t rx_parity;     /* UART S1.PF */
    uint32_t rx_dropped;    /* software ring/queue full */
    uint32_t tx_dropped;    /* software TX ring full */
    uint32_t rx_malformed;  /* bad USB-MIDI packet */
} midi_stats_t;

int  midi_send(enum midi_port p, const midi_msg_t *m);
int  midi_poll(enum midi_port p, midi_msg_t *out);
void midi_stats(enum midi_port p, midi_stats_t *s);
uint32_t midi_port_clock_count(enum midi_port p);
uint32_t midi_port_last_clock_us(enum midi_port p);
