/* SPDX-License-Identifier: MIT */
/* libplay: hal_clock
 * Rules: one clock owner; USB source and app gates match the hardware snapshot
 * Public API: hal_clock_init(), hal_clock_app_init(), hal_systick_init(), hal_init()
 */
/* hal_clock.c -- MK66F18 clock, PLL, and watchdog initialization.
 *
 * Configures the 180 MHz PEE system clock from the external crystal,
 * sets conservative initial SIM clock gates, and initializes SysTick at 1 kHz.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "mk66_regs.h"

/* OSC0 control register (MK66F18 Reference Manual). */
#define OSC0_CR    (*(volatile uint8_t  *)0x40065000)

/* Core cycle counter: the SysTick cost and the I2C/keypad deadlines read it.
 * Enable it once here so every app has a usable microsecond/cycle clock even
 * before hal_timer_init() runs. */
#define DWT_DEMCR   (*(volatile uint32_t *)0xE000EDFCu)
#define DWT_CTRL    (*(volatile uint32_t *)0xE0001000u)

/* True if the watchdog is still armed after the disable attempt; the tick then
 * keeps it fed instead of letting the board reset under us. */
static bool wdog_still_armed;

static inline void wdt_disable(void)
{
    /* The unlock key sequence goes to WDOG_UNLOCK (+0x0E), NOT to
     * WDOG_REFRESH (+0x0C).  While the module is locked, writes to STCTRLH are
     * silently ignored -- so writing the keys to the wrong register leaves the
     * watchdog armed from reset (WDOGEN=1, ~1 s, reset on timeout) and the
     * board reboots about once a second while appearing to run.
     * Keys must reach STCTRLH within 64 bus cycles: keep these three writes
     * adjacent and volatile. */
    WDOG->WDOG_UNLOCK = 0xC520;
    WDOG->WDOG_UNLOCK = 0xD928;
    WDOG->WDOG_STCTRLH = 0x0010;   /* ALLOWUPDATE set, WDOGEN clear */
    wdog_still_armed = (WDOG->WDOG_STCTRLH & 0x0001) != 0;
}

static inline void wdt_feed(void)
{
    /* Kinetis refresh sequence, not a single magic word. */
    WDOG->WDOG_REFRESH = 0xA602;
    WDOG->WDOG_REFRESH = 0xB480;
}

/* Wait indefinitely for OSCINIT/PLLVS/LOCK: continuing with an unlocked or
 * unready PLL leaves USB and SPI2 broken on hardware.  Keep the watchdog fed
 * while waiting so a long crystal/PLL lock does not trigger a WDOG reset. */
#define WAIT_UNTIL(cond) do { \
    uint32_t _guard = 0; \
    while (!(cond)) { \
        if ((++_guard & 0x3FFu) == 0) wdt_feed(); \
    } \
} while (0)

static inline void fpu_enable(void)
{
    /* SCB_CPACR = 0xF00000 (full access to CP10/CP11) */
    SystemControl->SCB_CPACR = 0xF00000;
    __asm volatile("dsb\n isb\n");
}

void hal_clock_init(void)
{
    wdt_disable();
    wdt_feed();          /* keep it alive if the bootloader left it armed */
    fpu_enable();

    /* DWT CYCCNT at 180 MHz: 180 cycles/us.  Free-running from here on;
     * nothing resets it. */
    DWT_DEMCR |= 0x01000000u;            /* TRCENA */
    DWT_CTRL |= 1u;                      /* CYCCNTENA */

    /* Enable core peripheral clock gates first; remaining application gates
     * are enabled in hal_clock_app_init() after the PLL is locked. */
    SIM->SIM_SCGC3 = 0x0B000000;
    SIM->SIM_SCGC5 = 0x00043F82;
    SIM->SIM_SCGC6 = 0x2B000001;

    /* Flash wait states (LMEM_PCCCR: 3 wait states, cache on) */
    LMEM->LMEM_PCCCR = 0x85000003;

    /* RTC/PMC power sequence before the high-voltage handshake.  RTC_CR/RTC_SR
     * are 32-bit registers: a byte write to RTC_SR can fault on Kinetis, so
     * clear SR only when OSCE is off using a 32-bit write before enabling. */
    {
        volatile uint32_t *rtc_cr = (volatile uint32_t *)0x4003D010u;
        volatile uint32_t *rtc_sr = (volatile uint32_t *)0x4003D014u;
        if ((*rtc_cr & 0x100u) == 0) {
            *rtc_sr = 0;
            *rtc_cr = 0x1500u;
        }
        volatile uint8_t *regsc = (volatile uint8_t *)0x4007D002u; /* PMC_REGSC */
        if (*regsc & 0x08u) *regsc |= 0x08u;                       /* ACKISO */
    }

    SMC->SMC_PMPROT = 0xAA;

    /* OSC_CR = 0x8A enables the external reference (ERCLKEN, bit 7).
     * C2.EREFS0 (bit 2) is set below, so the crystal is started and
     * MCG_S.OSCINIT0 (bit 1) indicates readiness. */
    OSC0_CR = 0x8A;
    MCG->MCG_C2 = 0x24;                   /* EREFS0, RANGE */
    MCG->MCG_C1 = 0xA0;                   /* CLKS=10 ext ref, IREFS=0 */
    WAIT_UNTIL(MCG->MCG_S & 0x02);           /* OSCINIT0 */
    WAIT_UNTIL(!(MCG->MCG_S & 0x10));        /* IREFST clear (bit 4) */
    WAIT_UNTIL((MCG->MCG_S & 0x0C) == 0x08); /* CLKS */

    /* Switch the core supply to HSRUN mode so the PLL can run above 120 MHz. */
    SMC->SMC_PMCTRL = 0x60;
    WAIT_UNTIL(SMC->SMC_PMSTAT == 0x80);

    /* PLL: PRDIV=1, VDIV=29, PLL selected */
    MCG->MCG_C5 = 0x01;
    MCG->MCG_C6 = 0x5D;
    WAIT_UNTIL(MCG->MCG_S & 0x20);   /* PLLVS */
    WAIT_UNTIL(MCG->MCG_S & 0x40);   /* LOCK  */

    /* Bus/flash dividers, then switch MCGOUT to the PLL */
    SIM->SIM_CLKDIV1 = 0x01060000;
    SIM->SIM_CLKDIV2 = 0x00000000;
    MCG->MCG_C1 = 0x20;                   /* CLKS=PLL, IREFS=0 ext ref */
    WAIT_UNTIL((MCG->MCG_S & 0x0C) == 0x0C);
    /* Core 180 MHz, bus 90 MHz, FlexBus 90 MHz, flash ~25.7 MHz
     * (OUTDIV1..4 = 0, 1, 1, 6); USB clocked from the PLL. */
    SIM->SIM_CLKDIV1 = 0x01160000;
    SIM->SIM_SOPT2 = 0x020710C0;

}

/* Application-time clock gates (FlexBus, eDMA, ...), applied after USB init. */
void hal_clock_app_init(void)
{
    SIM->SIM_SCGC3 |= 0x00021000;
    SIM->SIM_SCGC6 |= 0x40009002;
    SIM->SIM_SCGC7 |= 0x0000000F;
    SIM->SIM_SOPT2 |= 0x00000300;      /* FBSL=3 */
}

/* SysTick at 1 kHz (180 MHz / 180000 = 1 kHz; RVR = 180000 - 1 = 0x2BF1F). */
void hal_systick_init(void)
{
    SysTick->SYST_RVR = 179999;
    SysTick->SYST_CVR = 0;
    SysTick->SYST_CSR = 0x7;              /* ENABLE | TICKINT | CLKSRC(core) */
    SystemControl->SCB_SHPR3 = 0x20200000;
    __asm volatile("cpsie i");
}

static volatile uint32_t tick_ms;
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)

static uint32_t systick_cost_sum, systick_cost_max, systick_cost_n;

typedef struct {
    volatile uint32_t count;
    volatile uint32_t sum;
    volatile uint32_t max;
    uint32_t last_count;
    uint32_t last_ms;
    uint32_t rate;
} irq_cost_rec_t;

static irq_cost_rec_t irq_cost[HAL_IRQ_COUNT];

void hal_systick_handler(void)
{
    uint32_t t0 = DWT_CYCCNT;
    tick_ms++;
    if (wdog_still_armed) wdt_feed();   /* safety net, see wdt_disable() */
    hal_input_tick();          /* the panel is scanned here, never in audio  */
    uint32_t dt = DWT_CYCCNT - t0;
    systick_cost_sum += dt;
    if (dt > systick_cost_max) systick_cost_max = dt;
    systick_cost_n++;
    hal_irq_cost_add(HAL_IRQ_SYSTICK, dt);
}
uint32_t hal_millis(void) { return tick_ms; }

void hal_systick_cost(uint32_t *mean, uint32_t *max, uint32_t *n)
{
    if (mean) *mean = systick_cost_n ? systick_cost_sum / systick_cost_n : 0;
    if (max) *max = systick_cost_max;
    if (n) *n = systick_cost_n;
}

void hal_systick_cost_reset(void)
{
    systick_cost_sum = 0;
    systick_cost_max = 0;
    systick_cost_n = 0;
}

void hal_irq_cost_add(uint32_t id, uint32_t cycles)
{
    if (id >= HAL_IRQ_COUNT) return;
    irq_cost[id].count++;
    irq_cost[id].sum += cycles;
    if (cycles > irq_cost[id].max) irq_cost[id].max = cycles;
}

void hal_irq_cost_get(uint32_t id, hal_irq_cost_t *out)
{
    if (id >= HAL_IRQ_COUNT || !out) return;
    irq_cost_rec_t *r = &irq_cost[id];
    uint32_t now = hal_millis();
    uint32_t elapsed = now - r->last_ms;
    if (elapsed >= 500u) {
        r->rate = ((r->count - r->last_count) * 1000u) / elapsed;
        r->last_count = r->count;
        r->last_ms = now;
    }
    out->count = r->count;
    out->rate = r->rate;
    out->sum = r->sum;
    out->mean = r->count ? r->sum / r->count : 0;
    out->max = r->max;
}

void hal_irq_cost_reset(void)
{
    for (int i = 0; i < HAL_IRQ_COUNT; i++) {
        irq_cost[i].count = 0;
        irq_cost[i].sum = 0;
        irq_cost[i].max = 0;
        irq_cost[i].last_count = 0;
        irq_cost[i].last_ms = hal_millis();
        irq_cost[i].rate = 0;
    }
}

void hal_init(void)
{
    /* Bring-up order.  The stage after each layer is exposed over USB
     * (vendor request 0x42), so a later hang still shows where it stopped.
     * The LED chain is left to the app (hal_leds_init()); the early
     * bring-up LED stage markers and the ~275 ms settle loop before the
     * app gates are gone. */
    hal_debug_stage = 0x10; hal_debug_sub = 0;
    hal_clock_init();

    hal_debug_stage = 0x11;             /* inside USB init */
    hal_usb_init();
    __asm volatile ("cpsie i" ::: "memory");
    hal_debug_stage = 0x12;             /* USB done */

    hal_clock_app_init();
    hal_debug_stage = 0x14;             /* app gates done */

    hal_debug_stage = 0x15;             /* inside SDRAM init */
    hal_sdram_init();
    hal_debug_stage = 0x16;             /* SDRAM done */

    hal_debug_stage = 0x19;             /* inside input init */
    hal_input_init();
    hal_debug_stage = 0x1A;             /* input done */
    hal_debug_stage = 0x1B;             /* inside SysTick init */
    hal_systick_init();
    hal_irq_priority_init();            /* hardware default + our overrides */
    hal_debug_stage = 0x1C;             /* init complete */
}

/* Record a fault in the boot record and halt (see hal_boot_fault()). */
void hal_panic(void)
{
    hal_boot_fault();
}
