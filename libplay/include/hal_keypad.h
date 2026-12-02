/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* TCA8418 keypad driver.  The two chips are at 0x34 on I2C0 (left) and
 * I2C2 (right); their open-drain INT outputs are PE26/PE27, active low.
 * The PORTE falling-edge interrupt only sets a flag: the main loop calls
 * hal_keypad_poll(), which drains the FIFO with a hard 1 ms budget. */
void hal_keypad_init(void);
int  hal_keypad_poll(void);   /* number of pad events pushed */

typedef struct {
    uint32_t ready;          /* 1 = both chips answered with CFG 0xB9       */
    uint32_t polls;          /* hal_keypad_poll() calls                     */
    uint32_t irqs;           /* PE26/PE27 falling edges seen                */
    uint32_t events;         /* valid pad events pushed                     */
    uint32_t errors;         /* I2C transactions that failed                */
    uint32_t recoveries;     /* bus recoveries performed by hal_i2c.c       */
    uint32_t deadline_hits;  /* polls stopped by the 1 ms budget            */
    uint32_t last_error;     /* hal_debug_i2c[2] at the last error           */
    uint32_t last_poll_us;   /* duration of the last poll                   */
    uint32_t max_poll_us;    /* worst poll duration                         */
    uint32_t int_state;      /* last GPIOE PDIR bits 26/27                  */
    uint32_t cfg[2];         /* CFG readback per chip (0xB9 expected)       */
} hal_keypad_status_t;

void hal_keypad_get_status(hal_keypad_status_t *out);
void hal_keypad_clear_status(void);

/* PORTE IRQ63 vector target (startup.c).  Only sets the pending flag. */
void hal_porte_handler(void);
