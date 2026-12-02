/* SPDX-License-Identifier: MIT */
/* libplay: hal_midi_uart
 * Rules: UART4 registers only in this file; C3=0x10 TXINV; RX/TX rings;
 *        OR/FE/NF/PF counters
 * Public API: hal_midi_uart_init(), hal_midi_uart_handler(),
 *             hal_midi_uart_send(), hal_midi_uart_poll(),
 *             hal_midi_uart_stats()
 */
/* hal_midi_uart.c -- UART4 DIN MIDI driver.
 *
 * Configuration:
 *   PE24 PCR = 0x344, PE25 PCR = 0x313, SIM_SCGC1.UART4, BDH=0, BDL=0xB4
 *   (31250 baud at 90 MHz, OSR=16), C4=0, C1=0, PFIFO=0, C2=0x2C (RE|TE|RIE),
 *   C3=0x10 (TXINV), IRQ66.
 *   ISR handles RDRF into the RX ring and TDRE from the TX ring while TIE is
 *   set, clearing TIE when the ring is empty.
 *
 * The startup code copies the vector table to SRAM at 0x1FFF0600 and points
 * VTOR there, allowing this handler to be installed dynamically at runtime.
 *
 * S1 error flags: per the K66F18 Reference Manual UART S1 section, reading S1
 * with a flag set and then reading D clears OR/NF/FE/PF.  This driver also
 * counts those error events for diagnostics.
 */
#include "play_hal.h"
#include "hal_midi_uart.h"

#include <string.h>

#include "mk66_regs.h"
#include "hal_timer.h"

#define MIDI_UART_VECTOR ((volatile uint32_t *)0x1FFF0600u)
#define MIDI_UART_IRQ66_INDEX (16u + 66u)

static volatile uint8_t rx_ring[HAL_MIDI_UART_RX_RING];
static volatile uint16_t rx_head;
static volatile uint16_t rx_tail;
static volatile uint8_t tx_ring[HAL_MIDI_UART_TX_RING];
static volatile uint16_t tx_head;
static volatile uint16_t tx_tail;

static midi_parser_t parser;
static midi_encoder_t tx_encoder;
static hal_midi_uart_stats_t stats;
static volatile uint32_t last_clock_us;
static volatile uint32_t clock_count;

static inline void irq_disable(void)
{
    __asm volatile ("cpsid i" ::: "memory");
}

static inline void irq_enable(void)
{
    __asm volatile ("cpsie i" ::: "memory");
}

static inline uint16_t ring_next(uint16_t i, uint16_t size)
{
    return (uint16_t)((i + 1u) & (uint16_t)(size - 1u));
}

void hal_midi_uart_init(void)
{
    irq_disable();

    SIM->SIM_SCGC1 |= SIM_SIM_SCGC1_UART4_MASK;
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTE_MASK;

    /* hardware: PE24 TX 0x344, PE25 RX 0x313. */
    PORTE->PORTE_PCR24 = 0x00000344u;
    PORTE->PORTE_PCR25 = 0x00000313u;

    UART4->UART4_C2 = 0;                /* disable while programming */
    UART4->UART4_C1 = 0;                /* 8N1 */
    UART4->UART4_BDH = 0;
    UART4->UART4_BDL = 0xB4;            /* 31250 at 90 MHz, OSR=16 */
    UART4->UART4_C4 = 0;
    UART4->UART4_C3 = 0x10;             /* TXINV, hardware */
    UART4->UART4_PFIFO = 0;
    UART4->UART4_C2 = 0x2C;             /* RE | TE | RIE */

    NVIC->NVICIP66 = 0x40;              /* IRQ66 priority */
    MIDI_UART_VECTOR[MIDI_UART_IRQ66_INDEX] = (uint32_t)hal_midi_uart_handler;
    NVIC->NVICISER2 = 1u << 2;          /* IRQ66 */

    rx_head = rx_tail = 0;
    tx_head = tx_tail = 0;
    memset(&stats, 0, sizeof(stats));
    midi_parser_init(&parser);
    midi_encoder_init(&tx_encoder, false);

    irq_enable();
}

void hal_midi_uart_handler(void)
{
    uint32_t irq_t0 = HAL_DWT_CYCCNT;
    uint8_t s1 = UART4->UART4_S1;

    if (s1 & UART4_UART4_S1_RDRF_MASK) {
        uint8_t b = UART4->UART4_D;
        if (b == 0xF8u) {
            last_clock_us = (uint32_t)hal_micros();
            clock_count++;
        }

        if (s1 & UART4_UART4_S1_OR_MASK) {
            stats.rx_overrun++;
        }
        if (s1 & UART4_UART4_S1_NF_MASK) {
            stats.rx_noise++;
        }
        if (s1 & UART4_UART4_S1_FE_MASK) {
            stats.rx_framing++;
        }
        if (s1 & UART4_UART4_S1_PF_MASK) {
            stats.rx_parity++;
        }
        stats.rx_bytes++;

        uint16_t next = ring_next(rx_head, HAL_MIDI_UART_RX_RING);
        if (next != rx_tail) {
            rx_ring[rx_head] = b;
            rx_head = next;
        } else {
            stats.rx_dropped++;
        }
    }

    if ((UART4->UART4_C2 & UART4_UART4_C2_TIE_MASK) &&
        (s1 & UART4_UART4_S1_TDRE_MASK)) {
        if (tx_tail != tx_head) {
            UART4->UART4_D = tx_ring[tx_tail];
            tx_tail = ring_next(tx_tail, HAL_MIDI_UART_TX_RING);
            stats.tx_bytes++;
        } else {
            UART4->UART4_C2 &= (uint8_t)~UART4_UART4_C2_TIE_MASK;
        }
    }
    hal_irq_cost_add(HAL_IRQ_UART4, HAL_DWT_CYCCNT - irq_t0);
}

int hal_midi_uart_send(const midi_msg_t *m)
{
    if (m == NULL) {
        return -1;
    }

    uint8_t buf[3];
    const uint8_t *data;
    int len;

    if (m->type == MIDI_MSG_SYSEX) {
        if (m->sysex == NULL || m->sysex_len < 2) {
            return -1;
        }
        data = m->sysex;
        len = (int)m->sysex_len;
    } else {
        len = midi_encode(&tx_encoder, m, buf, sizeof(buf));
        if (len <= 0) {
            return -1;
        }
        data = buf;
    }

    irq_disable();
    uint16_t head = tx_head;
    uint16_t tail = tx_tail;
    uint16_t space = (uint16_t)((uint16_t)(tail - head - 1u) &
                                (uint16_t)(HAL_MIDI_UART_TX_RING - 1u));
    if ((uint16_t)len > space) {
        irq_enable();
        stats.tx_dropped++;
        return -1;
    }
    for (int i = 0; i < len; i++) {
        tx_ring[head] = data[i];
        head = ring_next(head, HAL_MIDI_UART_TX_RING);
    }
    tx_head = head;
    UART4->UART4_C2 |= (uint8_t)UART4_UART4_C2_TIE_MASK;
    irq_enable();

    stats.tx_messages++;
    return 0;
}

int hal_midi_uart_poll(midi_msg_t *out)
{
    if (out == NULL) {
        return 0;
    }
    while (rx_tail != rx_head) {
        uint8_t b = rx_ring[rx_tail];
        rx_tail = ring_next(rx_tail, HAL_MIDI_UART_RX_RING);
        if (midi_parser_feed(&parser, b, out)) {
            stats.rx_messages++;
            return 1;
        }
    }
    return 0;
}

uint32_t hal_midi_uart_last_clock_us(void)
{
    return last_clock_us;
}

uint32_t hal_midi_uart_clock_count(void)
{
    return clock_count;
}

void hal_midi_uart_stats(hal_midi_uart_stats_t *s)
{
    if (s == NULL) {
        return;
    }
    irq_disable();
    *s = stats;
    irq_enable();
}
