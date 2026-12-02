/* SPDX-License-Identifier: MIT */
/* libplay: hal_buttons_mux
 *
 * Rules: PTA25-28 select, PTA29 read; channel 6 is the encoder push
 * Public API: hal_buttons_mux_init(), hal_buttons_mux_poll()
 */
/* hal_buttons_mux.c -- one owner for the PTA25..PTA28 mux.
 *
 * The 12-channel function-button mux and the 15-slot knob mux share
 * PTA25..PTA28.  The 1 ms tick is the single writer:
 *
 *   tick N:  read the code selected at N-1 (button line PTA29 + the knob ADC
 *            result that was started at N-1), then select the next code and
 *            start its ADC conversion.
 *
 * No COCO wait and no mux-settle busy-wait exist in the tick.  The ADC result
 * is read one tick later; if it is not ready, the tick keeps the mux on that
 * code and checks again (a bounded non-blocking retry, never a spin).
 *
 * select_table maps button channel -> 4-bit mux code.  The knob mux
 * uses the raw code 0..14 as its slot.  A 15-code walk therefore covers all
 * 12 button channels and all 15 knob slots; codes with no button channel skip
 * only the PTA29 sample.
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_buttons_mux.h"
#include "hal_knobs.h"
#include "hal_knobs15.h"

#define BTN_CHANNELS 12
#define MUX_CODES    15

static const uint8_t select_table[BTN_CHANNELS] = {
    2, 3, 4, 5, 11, 6, 12, 7, 8, 9, 10, 13
};

/* Physical mux channel names. */
static const char *const channel_names[BTN_CHANNELS] = {
    "screen1", "right1", "right2", "screen2", "right3", "right4",
    "encoder_push", "screen3", "screen4", "screen5", "right6", "right5"
};

/* Inverse of select_table: raw code -> button channel, 0xFF = no button. */
static uint8_t button_for_code[16];

static uint8_t last_raw[BTN_CHANNELS];
static uint8_t stable[BTN_CHANNELS];
static uint8_t debounce[BTN_CHANNELS];
static uint32_t last_scan_ms;
static int mux_ready;

/* Pipeline state.  pending_code is the code whose mux is selected and whose
 * ADC conversion is in flight; scan_code/scan_axis are the next ones. */
static uint8_t scan_code;
static uint8_t scan_axis;       /* 0 = A (logical 50), 1 = B (logical 38) */
static uint8_t pending_code;
static uint8_t pending_axis;
static int pending_valid;
static uint8_t adc_wait_ticks;
static volatile uint32_t adc_timeouts;
static volatile int mux_test_lock;   /* interactive settle check owns the mux */

static void build_button_for_code(void)
{
    for (int i = 0; i < 16; i++)
        button_for_code[i] = 0xFF;
    for (int ch = 0; ch < BTN_CHANNELS; ch++)
        button_for_code[select_table[ch] & 0x0F] = (uint8_t)ch;
}

/* Raw 4-bit code on PTA25..PTA28.  No delay: the next tick is the settle. */
static void mux_select_code(uint8_t code)
{
    uint32_t v = GPIOA->GPIOA_PDOR;
    v &= ~(0xFu << 25);
    v |= ((uint32_t)(code & 0x0Fu) << 25);
    GPIOA->GPIOA_PDOR = v;
}

void hal_buttons_mux_init(void)
{
    mux_ready = 0;
    for (uint8_t p = 25; p <= 29; p++)
        if (!pin_claim(0, p, HAL_PIN_CONTROLS))
            return;                 /* never write a PCR we do not own */

    /* Select lines: GPIO outputs. */
    PORTA->PORTA_PCR25 = 0x00000103u;
    PORTA->PORTA_PCR26 = 0x00000103u;
    PORTA->PORTA_PCR27 = 0x00000103u;
    PORTA->PORTA_PCR28 = 0x00000103u;
    GPIOA->GPIOA_PDDR |= (1u << 25) | (1u << 26) | (1u << 27) | (1u << 28);
    GPIOA->GPIOA_PCOR = (1u << 25) | (1u << 26) | (1u << 27) | (1u << 28);
    GPIOA->GPIOA_PSOR = (1u << 25) | (1u << 26) | (1u << 27) | (1u << 28);

    /* Read line: GPIO input with pull-up. */
    PORTA->PORTA_PCR29 = 0x00000103u;
    GPIOA->GPIOA_PDDR &= ~(1u << 29);

    build_button_for_code();
    for (uint8_t i = 0; i < BTN_CHANNELS; i++) {
        last_raw[i] = 0;      /* released */
        stable[i] = 0;
        debounce[i] = 0;
    }
    last_scan_ms = hal_millis();

    /* The tick owns the ADC as well; this also resets the 15-slot state. */
    hal_knobs_init();

    scan_code = 1;
    scan_axis = 1;
    pending_code = 0;
    pending_axis = 0;
    pending_valid = 0;
    adc_wait_ticks = 0;
    adc_timeouts = 0;

    mux_select_code(0);
    if (hal_knobs_adc_start(HAL_KNOBS15_ADC_A) == 0)
        pending_valid = 1;

    mux_ready = 1;
}

const char *hal_buttons_mux_name(int channel)
{
    if (channel < 0 || channel >= BTN_CHANNELS) return "?";
    return channel_names[channel];
}

static int mux_button_sample(uint8_t ch)
{
    uint8_t raw = (uint8_t)(((GPIOA->GPIOA_PDIR >> 29) & 1u) ? 0 : 1);
    int events = 0;

    if (raw == last_raw[ch]) {
        if (debounce[ch] < 3) debounce[ch]++;
    } else {
        last_raw[ch] = raw;
        debounce[ch] = 0;
    }

    if (debounce[ch] >= 3 && stable[ch] != raw) {
        stable[ch] = raw;
        hal_input_push(HAL_EV_BUTTON, (uint8_t)(8 + ch), raw ? 1 : 0);
        events++;
    }
    return events;
}

int hal_buttons_mux_poll(void)
{
    if (!mux_ready || mux_test_lock) return 0;

    uint32_t now = hal_millis();
    if ((uint32_t)(now - last_scan_ms) < 1u) return 0;
    last_scan_ms = now;

    int events = 0;

    /* Read the code selected on the previous tick.  The ADC has had a full
     * millisecond; if COCO is not set yet, keep the mux on this code and
     * check again next tick.  Never spin here. */
    if (pending_valid) {
        if (!hal_knobs_adc_ready()) {
            if (++adc_wait_ticks < 3) {
                uint8_t ch = button_for_code[pending_code];
                if (ch != 0xFF) events += mux_button_sample(ch);
                return events;
            }
            adc_timeouts++;
        }

        uint16_t v = hal_knobs_adc_result();
        hal_knobs15_set_raw(pending_code, pending_axis, v);
        pending_valid = 0;
        adc_wait_ticks = 0;
    }

    /* The mux is still on pending_code; sample its button line now. */
    uint8_t ch = button_for_code[pending_code];
    if (ch != 0xFF) events += mux_button_sample(ch);

    /* Select the next code and start its conversion.  The result is read on
     * the next tick; the mux gets that tick to settle. */
    uint8_t next = scan_code;
    uint8_t axis = scan_axis;
    mux_select_code(next);
    pending_code = next;
    pending_axis = axis;
    pending_valid = 0;

    uint8_t adc_ch = axis ? HAL_KNOBS15_ADC_B : HAL_KNOBS15_ADC_A;
    if (hal_knobs_adc_start(adc_ch) == 0)
        pending_valid = 1;

    scan_code = (uint8_t)((next + 1u) % MUX_CODES);
    scan_axis = (uint8_t)(axis ^ 1u);

    return events;
}

uint32_t hal_buttons_mux_adc_timeouts(void)
{
    return adc_timeouts;
}

/* Interactive only: stop the pipeline, let the mux settle, take a blocking
 * reference read, then restart the pipeline at code 0/A.  The tick returns
 * early while mux_test_lock is set, so it cannot change PTA25..28 between the
 * select and the reference read. */
int hal_buttons_mux_settle_read(uint8_t code, int axis,
                                uint16_t *pipelined, uint16_t *settled)
{
    if (!mux_ready || code >= MUX_CODES) return -1;

    if (pipelined)
        *pipelined = hal_knobs15_get_raw(code, axis);

    mux_test_lock = 1;

    /* Let an in-flight tick finish and leave the mux alone. */
    uint32_t t0 = hal_millis();
    while ((uint32_t)(hal_millis() - t0) < 2u) { }

    mux_select_code(code);

    /* 5 ms settle after switching the mux code. */
    t0 = hal_millis();
    while ((uint32_t)(hal_millis() - t0) < 5u) { }

    uint16_t v = hal_knobs_adc(axis ? HAL_KNOBS15_ADC_B : HAL_KNOBS15_ADC_A);
    if (settled)
        *settled = v;

    /* Restart the normal pipeline at code 0, axis A. */
    mux_select_code(0);
    pending_code = 0;
    pending_axis = 0;
    pending_valid = 0;
    if (hal_knobs_adc_start(HAL_KNOBS15_ADC_A) == 0)
        pending_valid = 1;
    scan_code = 1;
    scan_axis = 1;
    adc_wait_ticks = 0;
    mux_test_lock = 0;
    return 0;
}
