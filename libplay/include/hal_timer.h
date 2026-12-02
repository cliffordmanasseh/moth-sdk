/* SPDX-License-Identifier: MIT */
/* libplay: hal_timer -- application timebase.
 * Rules: PIT0 is a 10 kHz app tick (callback from IRQ48); hal_micros() is
 *        SysTick-based; DWT CYCCNT is free-running and never reset
 * Public API: hal_timer_init(), hal_timer_set_callback(), hal_timer_ticks(),
 *             hal_timer_cycles(), hal_micros(), hal_deadline_*()
 */
#pragma once

#include <stdint.h>

void hal_timer_init(void);
void hal_timer_set_callback(void (*cb)(void));
uint32_t hal_timer_ticks(void);
uint32_t hal_timer_cycles(void);
uint64_t hal_micros(void);

/* Interrupt-independent deadline on DWT_CYCCNT (180 MHz, 23.8 s wrap).
 * Timeouts up to 3 s are safe; the unsigned difference handles one wrap. */
typedef struct {
    uint32_t start;
    uint32_t cycles;
} hal_deadline_t;

void     hal_deadline_start(hal_deadline_t *d, uint32_t timeout_us);
int      hal_deadline_expired(const hal_deadline_t *d);
uint32_t hal_deadline_elapsed_us(const hal_deadline_t *d);
