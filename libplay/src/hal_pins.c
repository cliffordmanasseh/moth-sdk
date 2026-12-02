/* SPDX-License-Identifier: MIT */
/* libplay: hal_pins -- pin-ownership guard for PORTx_PCR writes.
 * Rules: board-owned pins are pre-claimed; a driver calls pin_claim()
 *        before writing a PCR and must not write it when the claim fails
 * Public API: pin_claim(), hal_pin_fault, hal_pin_fault_count (play_hal.h)
 *
 * Remuxing PD2-5/PD7 takes the SDRAM bus down and PE0-5 the SD card, so a
 * stray PCR write is caught here instead of as a hang somewhere else.
 */
#include "play_hal.h"

typedef struct {
    uint8_t port;       /* 0 = PORTA ... 4 = PORTE */
    uint8_t first;      /* first owned pin, inclusive */
    uint8_t last;       /* last owned pin, inclusive */
    uint8_t owner;      /* hal_pin_owner */
} pin_range;

static const pin_range reserved_pins[] = {
    /* SDRAM/FlexBus, ALT5. */
    {1, 0, 4, HAL_PIN_SDRAM},       /* PB0-PB4   */
    {1, 6, 11, HAL_PIN_SDRAM},      /* PB6-PB11  */
    {1, 16, 18, HAL_PIN_SDRAM},     /* PB16-PB18 */
    {1, 20, 23, HAL_PIN_SDRAM},     /* PB20-PB23 */
    {2, 0, 10, HAL_PIN_SDRAM},      /* PC0-PC10  */
    {2, 12, 17, HAL_PIN_SDRAM},     /* PC12-PC17 */
    {3, 2, 5, HAL_PIN_SDRAM},       /* PD2-PD5   */
    {3, 7, 7, HAL_PIN_SDRAM},       /* PD7       */
    /* SDHC, ALT4 (hal_sd.c). */
    {4, 0, 5, HAL_PIN_SDHC},        /* PE0-PE5   */
    /* SPI0 ALT2, WS2812. */
    {0, 15, 17, HAL_PIN_SPI0},      /* PA15-PA17 */
    /* SPI2 ALT2, EVE. */
    {3, 12, 14, HAL_PIN_SPI2},      /* PD12-PD14 */
    /* EVE control lines. */
    {3, 15, 15, HAL_PIN_EVE_CS},    /* PD15      */
    {3, 11, 11, HAL_PIN_EVE_PDN},   /* PD11      */
    /* TFT control lines. */
    {1, 19, 19, HAL_PIN_TFT},       /* PB19      */
    {2, 18, 18, HAL_PIN_TFT},       /* PC18      */
    {3, 10, 10, HAL_PIN_TFT},       /* PD10      */
    /* Audio amplifier. */
    {0, 5, 5, HAL_PIN_AUDIO_AMP},   /* PA5       */
    {4, 28, 28, HAL_PIN_AUDIO_AMP}, /* PE28      */
    /* I2C0: PTD8 SCL / PTD9 SDA (owned by the I2C driver). */
    {3, 8, 8, HAL_PIN_I2C0},        /* PD8  SCL */
    {3, 9, 9, HAL_PIN_I2C0},        /* PD9  SDA */
    /* I2C2: PTA14 SCL / PTA11 SDA. */
    {0, 14, 14, HAL_PIN_I2C2},      /* PA14 SCL */
    {0, 11, 11, HAL_PIN_I2C2},      /* PA11 SDA */
    /* TCA8418 interrupt pins. */
    {4, 26, 27, HAL_PIN_KEYPAD_IRQ},/* PE26/PE27 */
};

#define PIN_PORTS 5u
#define PIN_COUNT 32u

/* Owner of each pin once claimed, seeded from reserved_pins on first use. */
static uint8_t pin_owner[PIN_PORTS][PIN_COUNT];
static bool pin_owner_seeded;

volatile uint32_t hal_pin_fault;
volatile uint32_t hal_pin_fault_count;

static void pin_owner_seed(void)
{
    if (pin_owner_seeded) return;
    pin_owner_seeded = true;
    for (unsigned i = 0; i < sizeof reserved_pins / sizeof reserved_pins[0]; i++) {
        const pin_range *r = &reserved_pins[i];
        if (r->port >= PIN_PORTS) continue;
        unsigned last = (r->last < PIN_COUNT) ? r->last : PIN_COUNT - 1u;
        for (unsigned p = r->first; p <= last; p++)
            pin_owner[r->port][p] = r->owner;
    }
}

static void pin_fault(uint8_t port, uint8_t pin, uint8_t owner, uint8_t prev)
{
    hal_pin_fault_count++;
    if (hal_pin_fault == 0)
        hal_pin_fault = 0x80000000u | ((uint32_t)port << 24) |
                        ((uint32_t)pin << 16) | ((uint32_t)prev << 8) | owner;
}

/* Claim one pin before writing its PCR.  Returns false when the pin belongs
 * to a different owner; the caller must not write the PCR then.  The first
 * conflict is kept in hal_pin_fault.  Same-owner re-claims are idempotent so
 * the I2C driver can re-use its own pins for bus recovery. */
bool pin_claim(uint8_t port, uint8_t pin, uint8_t owner)
{
    pin_owner_seed();

    if (port >= PIN_PORTS || pin >= PIN_COUNT || owner == HAL_PIN_FREE) {
        pin_fault(port, pin, owner, HAL_PIN_FREE);
        return false;
    }

    uint8_t prev = pin_owner[port][pin];
    if (prev != HAL_PIN_FREE) {
        if (prev == owner) return true;
        pin_fault(port, pin, owner, prev);
        return false;
    }

    pin_owner[port][pin] = owner;
    return true;
}
