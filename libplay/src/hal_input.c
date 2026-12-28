/* SPDX-License-Identifier: MIT */
/* hal_input -- panel event queue.
 * Rules: multiple producers (1 kHz SysTick tick and main-loop keypad drain)
 *        are serialized with PRIMASK in hal_input_push(); one consumer
 *        (the app main loop) calls hal_input_poll().
 * Public API: hal_input_init(), hal_input_tick(), hal_input_poll(),
 *             hal_input_push() (play_hal.h)
 *
 * The tick scans the button mux one channel per call and samples the encoder
 * when hal_encoder.c is linked; the keypad driver pushes pad events from
 * hal_keypad_poll().  The tick never runs from the audio callback.
 */
#include "play_hal.h"
#include "hal_keypad.h"
#include "hal_buttons_mux.h"

/* Optional hook implemented by hal_encoder.c (not in LP_BASE_SRC). */
__attribute__((weak)) void hal_encoder_tick(void) { }

#define Q_MASK 63
static hal_event q[Q_MASK + 1];
static volatile uint8_t q_head, q_tail;
static volatile uint16_t ev_tick;

bool hal_input_poll(hal_event *ev)
{
    uint8_t t = q_tail;
    if (t == q_head) return false;
    *ev = q[t];
    __asm volatile("" ::: "memory");
    q_tail = (uint8_t)((t + 1u) & Q_MASK);
    return true;
}

void hal_input_push(uint8_t type, uint8_t id, int16_t value)
{
#if defined(__arm__) || defined(__thumb__)
    uint32_t primask;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(primask) :: "memory");
#endif
    uint8_t h = q_head;
    uint8_t next = (uint8_t)((h + 1u) & Q_MASK);
    if (next != q_tail) {                     /* drop on overflow, never block */
        q[h].tick  = ev_tick;
        q[h].type  = type;
        q[h].id    = id;
        q[h].value = value;
        __asm volatile("" ::: "memory");
        q_head = next;
    }
#if defined(__arm__) || defined(__thumb__)
    __asm volatile("msr primask, %0" :: "r"(primask) : "memory");
#endif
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
    hal_encoder_tick();             /* sample PTA12/PTA13 if linked */
}
