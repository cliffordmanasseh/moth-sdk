/* SPDX-License-Identifier: MIT */
/* libplay: hal_keypad
 * Rules: both TCA8418 chips are at 0x34 on separate buses; drain the FIFO and
 *        clear INT_STAT; PE26/PE27 are the falling-edge INT pins
 * Public API: hal_keypad_init(), hal_keypad_poll(), hal_keypad_get_status()
 */
/* hal_keypad.c -- TCA8418 keypad driver for the Play's two 8x20 halves.
 *
 * Initialises TCA8418 registers 0x1D/0x1E/0x1F/0x01/0x02, reads 0x03 (event
 * count) and 0x04 per event, maps through left/I2C0 or right/I2C2 scancode
 * tables, and clears 0x02=0x0F.  Arms PE26/PE27 as GPIO inputs with pull-up
 * and IRQC 0xA (falling edge) and installs the PORTE vector.
 *
 * The PORTE ISR only records which chip asserted; hal_keypad_poll() does the
 * I2C drain in the main loop with a hard 1 ms budget so a stuck bus cannot
 * stall the caller.  The I2C driver bounds every wait and bus recovery as well.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "mk66_regs.h"
#include "hal_i2c.h"
#include "hal_keypad.h"
#include "hal_keypad_map.h"

#define TCA_ADDR 0x34u

/* PE26/PE27: GPIO input, pull-up, IRQC=0xA (falling edge).
 * 0x010A0103 = ISF(1) | IRQC 0xA | MUX 1 | PULLEN | PS. */
#define KEYPAD_INT_PCR  0x010A0103u
#define KEYPAD_INT_BIT0 (1u << 26)
#define KEYPAD_INT_BIT1 (1u << 27)
#define KEYPAD_INT_MASK (KEYPAD_INT_BIT0 | KEYPAD_INT_BIT1)

#define KEYPAD_POLL_US   1000u
#define KEYPAD_RETRY_MS  10u

/* The host simulator compiles this file against fake I2C and fake events;
 * it must not touch the MK66 PORTE/DWT addresses. */
#if defined(__arm__) || defined(__thumb__)
#define KEYPAD_HW 1
#else
#define KEYPAD_HW 0
#endif

#define DWT_CTRL   (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)

static const uint8_t init_seq[][2] = {
    { 0x1D, 0xFF },   /* KP_GPIO1 */
    { 0x1E, 0xFF },   /* KP_GPIO2 */
    { 0x1F, 0x03 },   /* KP_GPIO3 */
    { 0x01, 0xB9 },   /* CFG: AI | KE_IEN | INT_CFG | OVR_FLOW_M | K_LCK_EN */
    { 0x02, 0x0F },   /* INT_STAT: clear all */
};

static hal_keypad_status_t kp;
static volatile uint32_t keypad_irq_count;
static volatile uint32_t keypad_irq_pending;
static uint32_t keypad_retry_at_ms[2];
static int keypad_irq_armed;

static int poll_expired(uint32_t t0)
{
#if KEYPAD_HW
    if ((DWT_CTRL & 1u) == 0) return 0;
    return (uint32_t)(DWT_CYCCNT - t0) >= KEYPAD_POLL_US * 180u;
#else
    (void)t0;
    return 0;
#endif
}

static uint32_t poll_elapsed_us(uint32_t t0)
{
#if KEYPAD_HW
    if ((DWT_CTRL & 1u) == 0) return 0;
    return (uint32_t)(DWT_CYCCNT - t0) / 180u;
#else
    (void)t0;
    return 0;
#endif
}

/* hardware + PORTE: GPIO input, pull-up, falling edge, PORTE vector. */
static void keypad_int_config(void)
{
#if KEYPAD_HW
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTE_MASK;

    if (!pin_claim(4, 26, HAL_PIN_KEYPAD_IRQ) ||
        !pin_claim(4, 27, HAL_PIN_KEYPAD_IRQ)) {
        kp.errors++;
        kp.last_error = hal_debug_i2c[2];
        return;
    }

    GPIOE->GPIOE_PDDR &= ~KEYPAD_INT_MASK;
    PORTE->PORTE_PCR26 = KEYPAD_INT_PCR;   /* ISF=1 clears any stale flag */
    PORTE->PORTE_PCR27 = KEYPAD_INT_PCR;

    NVIC->NVICICPR1 = 1u << 31;            /* IRQ63 (PORTE) not pending */
    NVIC->NVICIP63 = 0x80;                 /* default IRQ63 priority         */
    NVIC->NVICISER1 = 1u << 31;            /* enable IRQ63                */
#endif
    keypad_irq_armed = 1;
}

void hal_porte_handler(void)
{
    uint32_t irq_t0 = HAL_DWT_CYCCNT;
#if KEYPAD_HW
    uint32_t flags = PORTE->PORTE_ISFR;
    /* Clear only the two keypad flags.  Any other PORTE pin is not ours; if
     * it fires, the handler will re-enter rather than silently swallow it. */
    PORTE->PORTE_ISFR = flags & KEYPAD_INT_MASK;   /* write-1-to-clear */
    if (flags & KEYPAD_INT_MASK) {
        keypad_irq_pending |= (flags & KEYPAD_INT_MASK);
        keypad_irq_count++;
    }
#endif
    hal_irq_cost_add(HAL_IRQ_PORTE, HAL_DWT_CYCCNT - irq_t0);
}

void hal_keypad_init(void)
{
    hal_i2c_init();
    kp.ready = 0;
    kp.cfg[0] = kp.cfg[1] = 0;
    keypad_irq_pending = 0;
    keypad_retry_at_ms[0] = 0;
    keypad_retry_at_ms[1] = 0;

    keypad_int_config();

    for (uint8_t chip = 0; chip < 2; chip++) {
        uint8_t bus = (chip == 0) ? 0 : 2;
        int ok = 0;

        /* Bounded: at most three full register writes + a CFG readback. */
        for (int attempt = 0; attempt < 3 && !ok; attempt++) {
            int err = 0;
            for (unsigned i = 0; i < sizeof init_seq / sizeof init_seq[0]; i++) {
                if (hal_i2c_write_reg(bus, TCA_ADDR,
                                      init_seq[i][0], init_seq[i][1]) != 0)
                    err++;
            }
            uint8_t cfg = 0;
            if (hal_i2c_read_reg(bus, TCA_ADDR, 0x01, &cfg) != 0)
                err++;
            kp.cfg[chip] = cfg;
            if (err == 0 && cfg == 0xB9)
                ok = 1;
        }

        if (!ok) {
            kp.errors++;
            kp.last_error = hal_debug_i2c[2];
        } else {
            kp.ready++;
        }

        /* Clear INT_STAT after configuration. */
        (void)hal_i2c_write_reg(bus, TCA_ADDR, 0x02, 0x0F);
    }

    kp.ready = (kp.ready == 2) ? 1u : 0u;
    kp.recoveries = hal_debug_i2c[1];
}

/* Drain one chip until its event count is zero or the 1 ms budget expires.
 * Returns 0 = fully drained and INT_STAT cleared, 1 = deadline hit (leave
 * INT_STAT set so the next poll continues), -1 = I2C error. */
static int keypad_drain(uint8_t chip, int *events, uint32_t t0)
{
    uint8_t bus = (chip == 0) ? 0 : 2;

    for (;;) {
        if (poll_expired(t0)) {
            kp.deadline_hits++;
            return 1;
        }

        uint8_t cnt = 0;
        if (hal_i2c_read_reg(bus, TCA_ADDR, 0x03, &cnt) != 0)
            return -1;

        int n = cnt & 0x0F;
        if (n == 0)
            break;
        if (n > 21)
            n = 21;

        int empty = 0;
        for (int i = 0; i < n; i++) {
            if (poll_expired(t0)) {
                kp.deadline_hits++;
                return 1;
            }

            uint8_t ev = 0;
            if (hal_i2c_read_reg(bus, TCA_ADDR, 0x04, &ev) != 0)
                return -1;
            if (ev == 0) {
                empty = 1;             /* empty despite the count: stop */
                break;
            }

            uint8_t code = ev & 0x7F;
            uint8_t pressed = (ev & 0x80) ? 1 : 0;
            uint16_t pad;

            if (hal_keypad_decode(chip, code, pressed, &pad)) {
                hal_input_push(HAL_EV_PAD, (uint8_t)pad, pressed ? 1 : 0);
                (*events)++;
            }
        }
        if (empty)
            break;
    }

    /* Clear INT_STAT only after the FIFO is empty.  If the budget ran out
     * above, INT stays asserted and the next poll resumes the drain. */
    if (hal_i2c_write_reg(bus, TCA_ADDR, 0x02, 0x0F) != 0)
        return -1;
    return 0;
}

int hal_keypad_poll(void)
{
#if KEYPAD_HW
    uint32_t t0 = DWT_CYCCNT;
#else
    uint32_t t0 = 0;
#endif
    int events = 0;

    kp.polls++;
    if (!keypad_irq_armed)
        return 0;

    /* Back off only the chip whose independent I2C bus errored. */
    uint32_t now = hal_millis();
    uint32_t active_mask = 0;
    if ((int32_t)(now - keypad_retry_at_ms[0]) >= 0)
        active_mask |= KEYPAD_INT_BIT0;
    if ((int32_t)(now - keypad_retry_at_ms[1]) >= 0)
        active_mask |= KEYPAD_INT_BIT1;
    if (active_mask == 0)
        return 0;

    /* Clear only the active chips' pending flags so a backed-off chip does
     * not lose a latched falling-edge hint before its backoff expires. */
#if KEYPAD_HW
    uint32_t primask;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(primask) :: "memory");
#endif
    uint32_t pend = keypad_irq_pending & active_mask;
    keypad_irq_pending &= ~active_mask;
#if KEYPAD_HW
    __asm volatile("msr primask, %0" :: "r"(primask) : "memory");
#endif

#if KEYPAD_HW
    uint32_t pins = GPIOE->GPIOE_PDIR;
#else
    uint32_t pins = 0;                     /* sim: treat both INTs as low */
#endif
    kp.int_state = pins & KEYPAD_INT_MASK;

    /* 150 us per I2C wait: a 400 kHz byte is ~23 us, and a worst-case
     * failed transaction still fits inside the 1 ms poll budget. */
    uint32_t old_timeout = hal_i2c_get_timeout_us();
    hal_i2c_set_timeout_us(150);

    for (uint8_t chip = 0; chip < 2; chip++) {
        uint32_t bit = (chip == 0) ? KEYPAD_INT_BIT0 : KEYPAD_INT_BIT1;
        if ((active_mask & bit) == 0)
            continue;

        /* INT is active low.  The ISR flag covers a pulse that arrived and
         * was already released before this pass. */
        if ((pins & bit) != 0 && (pend & bit) == 0)
            continue;

        int rc = keypad_drain(chip, &events, t0);
        if (rc < 0) {
            kp.errors++;
            kp.last_error = hal_debug_i2c[2];
            keypad_retry_at_ms[chip] = now + KEYPAD_RETRY_MS;
            continue;
        }
        if (rc == 1)
            break;
    }

    hal_i2c_set_timeout_us(old_timeout);

    kp.events += (uint32_t)events;
    kp.recoveries = hal_debug_i2c[1];
    uint32_t us = poll_elapsed_us(t0);
    kp.last_poll_us = us;
    if (us > kp.max_poll_us)
        kp.max_poll_us = us;

    return events;
}

void hal_keypad_get_status(hal_keypad_status_t *out)
{
    if (!out)
        return;
    *out = kp;
    out->irqs = keypad_irq_count;
    out->recoveries = hal_debug_i2c[1];
#if KEYPAD_HW
    out->int_state = GPIOE->GPIOE_PDIR & KEYPAD_INT_MASK;
#else
    out->int_state = 0;
#endif
}

void hal_keypad_clear_status(void)
{
    uint32_t ready = kp.ready;
    uint32_t cfg0 = kp.cfg[0], cfg1 = kp.cfg[1];

    kp.polls = kp.irqs = kp.events = kp.errors = 0;
    kp.recoveries = kp.deadline_hits = kp.last_error = 0;
    kp.last_poll_us = kp.max_poll_us = kp.int_state = 0;
    kp.ready = ready;
    kp.cfg[0] = cfg0;
    kp.cfg[1] = cfg1;

    keypad_irq_count = 0;
    keypad_irq_pending = 0;
}
