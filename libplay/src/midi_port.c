/* SPDX-License-Identifier: MIT */
/* libplay: midi_port
 * Rules: one API over UART4 DIN and USB-MIDI; no hardware access here
 * Public API: midi_send(), midi_poll(), midi_stats()
 */
/* midi_port.c -- the small dispatch layer between an app and the two MIDI
 * transports.  The UART4 driver owns the DIN registers; the HAL_USB_MIDI=1
 * build owns EP3/EP4.  This file only routes calls and maps the two stats
 * structs into midi_stats_t.
 */
#include "midi_port.h"

#include <string.h>

#include "hal_midi_uart.h"
#if HAL_USB_MIDI
#include "hal_usb_midi.h"
#endif

static void stats_zero(midi_stats_t *s)
{
    memset(s, 0, sizeof(*s));
}

int midi_send(enum midi_port p, const midi_msg_t *m)
{
    switch (p) {
    case MIDI_PORT_DIN:
        return hal_midi_uart_send(m);
    case MIDI_PORT_USB:
#if HAL_USB_MIDI
        return hal_usb_midi_send_msg(m);
#else
        return -1;
#endif
    default:
        return -1;
    }
}

uint32_t midi_port_clock_count(enum midi_port p)
{
    switch (p) {
    case MIDI_PORT_DIN:
        return hal_midi_uart_clock_count();
    case MIDI_PORT_USB:
#if HAL_USB_MIDI
        return hal_usb_midi_clock_count();
#else
        return 0;
#endif
    default:
        return 0;
    }
}

uint32_t midi_port_last_clock_us(enum midi_port p)
{
    switch (p) {
    case MIDI_PORT_DIN:
        return hal_midi_uart_last_clock_us();
    case MIDI_PORT_USB:
#if HAL_USB_MIDI
        return hal_usb_midi_last_clock_us();
#else
        return 0;
#endif
    default:
        return 0;
    }
}

int midi_poll(enum midi_port p, midi_msg_t *out)
{
    switch (p) {
    case MIDI_PORT_DIN:
        return hal_midi_uart_poll(out);
    case MIDI_PORT_USB:
#if HAL_USB_MIDI
        return hal_usb_midi_poll_msg(out);
#else
        return 0;
#endif
    default:
        return 0;
    }
}

void midi_stats(enum midi_port p, midi_stats_t *s)
{
    if (s == NULL) {
        return;
    }
    stats_zero(s);

    switch (p) {
    case MIDI_PORT_DIN: {
        hal_midi_uart_stats_t u;
        hal_midi_uart_stats(&u);
        s->rx_bytes = u.rx_bytes;
        s->tx_bytes = u.tx_bytes;
        s->rx_messages = u.rx_messages;
        s->tx_messages = u.tx_messages;
        s->rx_overrun = u.rx_overrun;
        s->rx_framing = u.rx_framing;
        s->rx_noise = u.rx_noise;
        s->rx_parity = u.rx_parity;
        s->rx_dropped = u.rx_dropped;
        s->tx_dropped = u.tx_dropped;
        break;
    }
    case MIDI_PORT_USB:
#if HAL_USB_MIDI
    {
        hal_usb_midi_stats_t u;
        hal_usb_midi_get_stats(&u);
        s->rx_bytes = u.rx_bytes;
        s->tx_bytes = u.tx_bytes;
        s->rx_packets = u.rx_packets;
        s->tx_packets = u.tx_packets;
        s->rx_messages = u.rx_messages;
        s->tx_messages = u.tx_messages;
        s->rx_dropped = u.rx_dropped;
        s->tx_dropped = u.tx_dropped;
        s->rx_malformed = u.rx_malformed;
        break;
    }
#else
        break;
#endif
    default:
        break;
    }
}
