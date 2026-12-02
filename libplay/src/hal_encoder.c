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
 * Polls PTA12 and PTA13 as GPIO inputs and runs a 4-bit history quadrature
 * state machine (comparing the combined 16-bit history with 0x0309 and 0x0C09).
 * The analog PTB5/PTC11 channels belong to the 15-slot knob mux, not this
 * encoder.
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_encoder.h"
#include "encoder_core.h"

#define ENC_PIN_A 12u          /* PTA12, Teensy pin 3 */
#define ENC_PIN_B 13u          /* PTA13, Teensy pin 4 */

static uint8_t hist_a, hist_b;
static uint8_t last_a, last_b;
static int32_t count;
static int32_t reported;
static int last_dir;

static int pin_a(void) { return (int)((GPIOA->GPIOA_PDIR >> ENC_PIN_A) & 1u); }
static int pin_b(void) { return (int)((GPIOA->GPIOA_PDIR >> ENC_PIN_B) & 1u); }

void hal_encoder_reset(void)
{
    hist_a = hist_b = 0;
    last_a = (uint8_t)pin_a();
    last_b = (uint8_t)pin_b();
    count = 0;
    reported = 0;
    last_dir = 0;
}

void hal_encoder_init(void)
{
    /* GPIO input, no pull (PCR=0x100). */
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTA_MASK;
    PORTA->PORTA_PCR12 = 0x100u;
    PORTA->PORTA_PCR13 = 0x100u;
    GPIOA->GPIOA_PDDR &= ~((1u << ENC_PIN_A) | (1u << ENC_PIN_B));
    hal_encoder_reset();
}

int hal_encoder_poll(void)
{
    int a = pin_a();
    int b = pin_b();

    if (a != last_a || b != last_b) {
        last_a = (uint8_t)a;
        last_b = (uint8_t)b;
        count += encoder_quad_history_step(&hist_a, &hist_b, a, b);
    }

    int32_t delta = count - reported;
    if (delta == 0) return 0;
    reported = count;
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
