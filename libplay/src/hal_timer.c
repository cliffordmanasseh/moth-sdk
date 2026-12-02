/* SPDX-License-Identifier: MIT */
/* libplay: hal_timer -- application timebase.
 * Rules: PIT0 is a 10 kHz app tick; microseconds come from
 *        tick_ms + SysTick->VAL; DWT CYCCNT is free-running and never reset;
 *        no other module writes PIT0
 * Public API: hal_timer_init(), hal_timer_set_callback(), hal_timer_ticks(),
 *             hal_timer_cycles(), hal_micros(), hal_deadline_*()
 *
 * Keeps the 1 kHz SysTick millis (tick_ms + SysTick->VAL at 180 MHz) as the
 * microsecond timebase and adds a PIT0 10 kHz tick with an app callback.
 * Microseconds use SysTick rather than DWT_CYCCNT because DWT_CYCCNT is
 * free-running and its phase at a SysTick boundary is arbitrary.
 *
 * PIT0: bus clock 90 MHz, LDVAL=8999 -> 10 kHz, IRQ48.
 * DWT:  180 MHz core -> 180 cycles/us.
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_timer.h"

#define TIMER_VECTOR ((volatile uint32_t *)0x1FFF0600u)
#define TIMER_PIT0_INDEX (16u + 48u)

#define DWT_DEMCR   (*(volatile uint32_t *)0xE000EDFCu)
#define DWT_CTRL    (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT  (*(volatile uint32_t *)0xE0001004u)

static volatile uint32_t tick_count;
static void (*tick_callback)(void);

static uint32_t micros_last_dwt;
static uint64_t micros_shadow;
static int micros_shadow_valid;

static void dwt_enable(void)
{
    DWT_DEMCR |= 0x01000000u;            /* TRCENA */
    DWT_CTRL |= 1u;                      /* CYCCNTENA */
}

void hal_timer_handler(void)
{
    PIT->PIT_TFLG0 = 1u;                 /* write-1-to-clear */
    tick_count++;
    if (tick_callback) tick_callback();
}

void hal_timer_init(void)
{
    /* Free-running core cycle counter; not reset, deadlines may be live. */
    dwt_enable();

    SIM->SIM_SCGC6 |= SIM_SIM_SCGC6_PIT_MASK;
    PIT->PIT_MCR = 0;                    /* enable the PIT module */
    PIT->PIT_LDVAL0 = 9000u - 1u;        /* 10 kHz at the 90 MHz bus clock */
    PIT->PIT_TFLG0 = 1u;
    PIT->PIT_TCTRL0 = 0x3u;              /* TEN | TIE */

    TIMER_VECTOR[TIMER_PIT0_INDEX] = (uint32_t)hal_timer_handler;
    NVIC->NVICIP48 = 0x40;
    NVIC->NVICISER1 = 1u << 16;          /* IRQ48 */

    tick_count = 0;
    tick_callback = 0;
}

void hal_timer_set_callback(void (*cb)(void))
{
    tick_callback = cb;
}

uint32_t hal_timer_ticks(void)
{
    return tick_count;
}

uint32_t hal_timer_cycles(void)
{
    return DWT_CYCCNT;
}

/* Read tick_ms with interrupts masked, then use SysTick->VAL for the
 * sub-millisecond part.  If a SysTick is pending and VAL is past the guard,
 * count the tick that the handler has not run yet.  180000 cycles = 1 ms at
 * 180 MHz. */
uint64_t hal_micros(void)
{
    uint32_t primask;
    __asm volatile ("mrs %0, primask" : "=r"(primask));
    __asm volatile ("cpsid i" ::: "memory");

    if ((DWT_CTRL & 1u) == 0) dwt_enable();

    uint32_t ms = hal_millis();
    uint32_t val = SysTick->SYST_CVR;
    if ((SystemControl->SCB_ICSR & (1u << 26)) && val > 0x32u)
        ms++;

    uint32_t cycles = 179999u - val;
    uint64_t now = (uint64_t)ms * 1000u + cycles / 180u;

    /* The SysTick-based value freezes when interrupts are masked.  Keep a
     * DWT-integrated shadow so the result is monotonic in that case too. */
    uint32_t dwt = DWT_CYCCNT;
    if (!micros_shadow_valid) {
        micros_shadow = now;
        micros_shadow_valid = 1;
    } else {
        uint32_t d = dwt - micros_last_dwt;
        micros_shadow += d / 180u;
        if (now > micros_shadow) micros_shadow = now;
    }
    micros_last_dwt = dwt;

    uint64_t result = now > micros_shadow ? now : micros_shadow;
    __asm volatile ("msr primask, %0" :: "r"(primask) : "memory");
    return result;
}

void hal_deadline_start(hal_deadline_t *d, uint32_t timeout_us)
{
    if ((DWT_CTRL & 1u) == 0) dwt_enable();
    d->start = DWT_CYCCNT;
    d->cycles = timeout_us * 180u;
}

int hal_deadline_expired(const hal_deadline_t *d)
{
    return (uint32_t)(DWT_CYCCNT - d->start) >= d->cycles;
}

uint32_t hal_deadline_elapsed_us(const hal_deadline_t *d)
{
    return (uint32_t)(DWT_CYCCNT - d->start) / 180u;
}
