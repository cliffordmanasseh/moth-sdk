/* SPDX-License-Identifier: MIT */
/* hal_midi_uart.h -- UART4 DIN MIDI driver (the only UART4 register owner).
 *
 * Sets C3=0x10 (TXINV) because the DIN MIDI TX line is inverted in the UART.
 *
 * RX: the IRQ pushes bytes into a 512-byte ring; hal_midi_uart_poll() feeds
 * them to the shared midi_parser_t.  TX: hal_midi_uart_send() encodes a
 * message and pushes it into a 512-byte ring; the IRQ sends from the ring on
 * TDRE and clears TIE when the ring is empty.
 *
 * The SysEx pointer in a message returned by hal_midi_uart_poll() points into
 * the driver's parser buffer; consume it before the next poll.
 */
#pragma once

#include <stdint.h>
#include "midi.h"

#define HAL_MIDI_UART_RX_RING 512u
#define HAL_MIDI_UART_TX_RING 512u

typedef struct {
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_messages;
    uint32_t tx_messages;
    uint32_t rx_overrun;    /* S1.OR  */
    uint32_t rx_framing;    /* S1.FE  */
    uint32_t rx_noise;      /* S1.NF  */
    uint32_t rx_parity;     /* S1.PF  */
    uint32_t rx_dropped;    /* software RX ring full */
    uint32_t tx_dropped;    /* software TX ring full */
} hal_midi_uart_stats_t;

void hal_midi_uart_init(void);
void hal_midi_uart_handler(void);       /* IRQ66, installed in the RAM table */
int  hal_midi_uart_send(const midi_msg_t *m);  /* 0, or -1 if TX is full */
int  hal_midi_uart_poll(midi_msg_t *out);      /* 1 if a message was read */
void hal_midi_uart_stats(hal_midi_uart_stats_t *s);
uint32_t hal_midi_uart_last_clock_us(void);  /* RX time of the last F8 */
uint32_t hal_midi_uart_clock_count(void);    /* F8 count since init */
