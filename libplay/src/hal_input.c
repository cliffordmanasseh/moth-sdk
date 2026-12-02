/* SPDX-License-Identifier: MIT */
/* libplay: hal_input -- panel event queue.
 * Rules: one producer context at a time (the 1 kHz SysTick tick and the
 *        drivers it calls), one consumer (the app main loop)
 * Public API: hal_input_init(), hal_input_tick(), hal_input_poll(),
 *             hal_input_push() (play_hal.h)
 *
 * The tick scans the button mux one channel per call; the keypad driver
 * pushes pad events from hal_keypad_poll().  Events go into a lock-free
 * single-producer / single-consumer ring that the app drains at its leisure.
 * The tick never runs from the audio callback.
 */
#include "play_hal.h"
#include "hal_keypad.h"
#include "hal_buttons_mux.h"

#define Q_MASK 63
static hal_event q[Q_MASK + 1];
static volatile uint8_t q_head, q_tail;
static uint16_t ev_tick;

bool hal_input_poll(hal_event *ev)
{
    if (q_tail == q_head) return false;
    *ev = q[q_tail];
    q_tail = (uint8_t)((q_tail + 1) & Q_MASK);
    return true;
}

void hal_input_push(uint8_t type, uint8_t id, int16_t value)
{
    uint8_t next = (uint8_t)((q_head + 1) & Q_MASK);
    if (next == q_tail) return;               /* drop on overflow, never block */
    q[q_head].tick  = ev_tick;
    q[q_head].type  = type;
    q[q_head].id    = id;
    q[q_head].value = value;
    q_head = next;
}

void hal_input_init(void)
{
    q_head = q_tail = 0;
    ev_tick = 0;
    hal_keypad_init();
}

/* Called from the 1 kHz SysTick handler. */
void hal_input_tick(void)
{
    ev_tick++;
    (void)hal_buttons_mux_poll();   /* one mux channel per 1 ms tick */
}
