/* SPDX-License-Identifier: MIT */
/* libplay: hal_knobs -- ADC access for the knobs and muxed analog inputs.
 * Rules: ADC0/ADC1 registers only here; raw values only, no model calls
 * Public API: hal_knobs_init(), hal_knobs_adc(), hal_knobs_adc_start/
 *             _ready/_result(); mapping helpers in hal_knobs_map.c
 */
/* ADC setup: VREF TRM/SC 0x60/0xE1, CFG1=0x5D, CFG2=0x12, SC2=0, SC3 calibration.
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_knobs.h"
#include "hal_knobs15.h"

#define ADC0_BASE_ADDR 0x4003B000u
#define ADC1_BASE_ADDR 0x400BB000u
#define VREF_BASE_ADDR 0x40074000u

/* Logical-to-physical ADC channel map (0x4E entries, 0xFF = unused). */
static const uint8_t adc_map[0x4E] = {
    0x05, 0x0E, 0x08, 0x09, 0x0D, 0x0C, 0x06, 0x07,
    0x0F, 0x04, 0x03, 0x93, 0x8E, 0x8F, 0x05, 0x0E,
    0x08, 0x09, 0x0D, 0x0C, 0x06, 0x07, 0x0F, 0x04,
    0x03, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x8E,
    0x8F, 0x11, 0x12, 0x84, 0x85, 0x86, 0x87, 0x91,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x8A, 0x8B, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x03, 0x93, 0x17, 0x97, 0x01, 0x81, 0x1A, 0x92,
    0x16, 0x13, 0x80, 0xFF, 0xFF, 0x0A,
};

/* One conversion in flight.  The 1 ms tick starts the next channel and reads
 * the previous result; nothing in the tick waits for COCO. */
static volatile uint32_t *adc_pending;
static int adc_pending_valid;

void hal_knobs_init(void)
{
    SIM->SIM_SCGC6 |= SIM_SIM_SCGC6_ADC0_MASK;
    SIM->SIM_SCGC3 |= SIM_SIM_SCGC3_ADC1_MASK;

    *(volatile uint8_t *)(VREF_BASE_ADDR + 0) = 0x60;
    *(volatile uint8_t *)(VREF_BASE_ADDR + 1) = 0xE1;

    volatile uint32_t *a0 = (volatile uint32_t *)ADC0_BASE_ADDR;
    volatile uint32_t *a1 = (volatile uint32_t *)ADC1_BASE_ADDR;
    a0[2] = 0x5D;   /* CFG1 */
    a0[3] = 0x12;   /* CFG2 */
    a1[2] = 0x5D;
    a1[3] = 0x12;
    a0[8] = 0;      /* SC2 */
    a1[8] = 0;
    a0[9] = 0;      /* SC3: no hardware averaging, no calibration */
    a1[9] = 0;

    hal_knobs15_init();
}

int hal_knobs_adc_start(uint8_t channel)
{
    if (channel >= (int)sizeof adc_map) return -1;
    uint8_t m = adc_map[channel];
    if (m == 0xFF) return -1;

    volatile uint32_t *adc = (m & 0x80)
        ? (volatile uint32_t *)ADC1_BASE_ADDR
        : (volatile uint32_t *)ADC0_BASE_ADDR;
    /* Bit 6 clear = B side (MUXSEL=1), bit 6 set = A side. */
    if (hal_knobs_adc_side(m)) adc[3] |= 0x10u;
    else                       adc[3] &= ~0x10u;

    adc_pending = adc;
    adc_pending_valid = 1;
    adc[0] = (uint32_t)(m & 0x3F);        /* SC1A: start conversion */
    return 0;
}

int hal_knobs_adc_ready(void)
{
    return adc_pending_valid && ((adc_pending[0] & 0x80u) != 0);
}

uint16_t hal_knobs_adc_result(void)
{
    if (!adc_pending_valid) return 0;
    adc_pending_valid = 0;
    /* ADC runs in 16-bit mode; shift right by 4 for the 12-bit knob range. */
    return (uint16_t)((adc_pending[4] & 0xFFFFu) >> 4);
}

uint16_t hal_knobs_adc(int channel)
{
    if (channel < 0 || channel >= (int)sizeof adc_map) return 0;
    if (hal_knobs_adc_start((uint8_t)channel) != 0) return 0;
    for (volatile int i = 0; i < 200000; i++) {
        if (hal_knobs_adc_ready()) break;        /* COCO */
    }
    return hal_knobs_adc_result();
}
