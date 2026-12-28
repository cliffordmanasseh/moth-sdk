/* SPDX-License-Identifier: MIT */
/* libplay: hal_encoder
 *
 * Rules: PTA12/PTA13 are GPIO inputs; no ADC ownership
 * Public API: hal_encoder_init(), hal_encoder_reset(), hal_encoder_poll(),
 *             hal_encoder_detents(), hal_encoder_direction(),
 *             hal_encoder_raw()
 */
/* hal_encoder.c -- the main encoder's digital quadrature decoder.
 *
 * Samples PTA12 and PTA13 as GPIO inputs using the quadrature state machine
 * (encoder_quad_step(), seeded from the resting pin state so the first CW
 * detent and contact bounce are handled cleanly).  hal_encoder_tick() lets
 * the 1 kHz SysTick sample without consuming hal_encoder_poll()'s reported
 * edge delta.
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_encoder.h"
#include "encoder_core.h"

#define ENC_PIN_A 12u          /* PTA12, Teensy pin 3 */
#define ENC_PIN_B 13u          /* PTA13, Teensy pin 4 */

static encoder_quad_t quad;
static volatile uint8_t last_a, last_b;
static volatile int32_t count;
static int32_t reported;
static int last_dir;
static volatile int enc_ready;

static int pin_a(void) { return (int)((GPIOA->GPIOA_PDIR >> ENC_PIN_A) & 1u); }
static int pin_b(void) { return (int)((GPIOA->GPIOA_PDIR >> ENC_PIN_B) & 1u); }

static inline uint32_t enc_lock(void)
{
#if defined(__arm__) || defined(__thumb__)
    uint32_t pm;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    return pm;
#else
    return 0;
#endif
}

static inline void enc_unlock(uint32_t pm)
{
#if defined(__arm__) || defined(__thumb__)
    __asm volatile("msr primask, %0" :: "r"(pm) : "memory");
#else
    (void)pm;
#endif
}

static void encoder_sample(void)
{
    uint32_t pm = enc_lock();
    int a = pin_a();
    int b = pin_b();

    if (a != last_a || b != last_b) {
        last_a = (uint8_t)a;
        last_b = (uint8_t)b;
        /* Negate encoder_quad_step() so CW/CCW match the verified polarity of
         * encoder_quad_history_step() (00->10->11->01->00 = +1). */
        count -= encoder_quad_step(&quad, a, b);
    }
    enc_unlock(pm);
}

void hal_encoder_reset(void)
{
    uint32_t pm = enc_lock();
    uint8_t a = (uint8_t)pin_a();
    uint8_t b = (uint8_t)pin_b();
    last_a = a;
    last_b = b;
    encoder_quad_reset(&quad);
    quad.last = (uint8_t)((a ? 2u : 0u) | (b ? 1u : 0u));
    count = 0;
    reported = 0;
    last_dir = 0;
    enc_unlock(pm);
}

void hal_encoder_init(void)
{
    /* GPIO input, no pull (PCR=0x100). */
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTA_MASK;
    PORTA->PORTA_PCR12 = 0x100u;
    PORTA->PORTA_PCR13 = 0x100u;
    GPIOA->GPIOA_PDDR &= ~((1u << ENC_PIN_A) | (1u << ENC_PIN_B));
    hal_encoder_reset();
    enc_ready = 1;
}

/* Sample-only entry point called from the 1 kHz SysTick (hal_input_tick()).
 * Does not touch `reported`, preserving hal_encoder_poll()'s return contract. */
void hal_encoder_tick(void)
{
    if (!enc_ready) return;
    encoder_sample();
}

int hal_encoder_poll(void)
{
    encoder_sample();

    int32_t c = count;
    int32_t delta = c - reported;
    if (delta == 0) return 0;
    reported = c;
    last_dir = delta > 0 ? 1 : -1;
    return last_dir;
}

int hal_encoder_detents(void) { return (int)count; }
int hal_encoder_direction(void) { return last_dir; }

uint16_t hal_encoder_raw(int axis)
{
    if (axis == 0) return (uint16_t)last_a;
    if (axis == 1) return (uint16_t)last_b;
    return 0;
}
