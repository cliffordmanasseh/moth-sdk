/* SPDX-License-Identifier: MIT */
/* libplay: hal_sdram
 * Rules: SDRAM owns ALT5 on PORTB/C/D; never remux PD2-PD5/PD7
 * Public API: hal_sdram_init()
 */
/* hal_sdram.c -- initialise the MK66 SDRAM controller (32 MiB at 0x70000000).
 *
 * Configures two 16 MiB 16-bit SDRAM blocks at 90 MHz bus clock per the
 * MK66F18 Reference Manual:
 *   - CTRL: RC = 0x156, RTIM = 1 (6 clocks) -> 0x0256
 *   - AC[0..1]: BA = block base >> 18, CASL = 3, CBM = 3, PS = 2 -> 0x70003320 / 0x71003320
 *   - CM[0..1]: V = 1, BAM = 0x3F (16 MiB per block) -> 0x00FC0001
 *   - Per-block init sequence: precharge (IP), refresh (RE), mode register set (IMRS).
 *
 * Also configures FlexBus arbitration (FB_CSPMCR groups 2..5 -> 2) and
 * raises SIM_SOPT2.FBSL to 3 for external-bus access.
 */
#include "play_hal.h"
#include "mk66_regs.h"

#define SDRAM_BASE      0x4000F000u
#define SDRAM_CTRL      (*(volatile uint16_t *)(SDRAM_BASE + 0x42))
#define SDRAM_AC(n)     (*(volatile uint32_t *)(SDRAM_BASE + 0x48 + (n) * 8))
#define SDRAM_CM(n)     (*(volatile uint32_t *)(SDRAM_BASE + 0x4C + (n) * 8))

#define SDRAM_CTRL_RC_342_RTIM_6   0x0256u
#define SDRAM_AC_BASE0             0x70003320u  /* BA=0x1C00, CASL=3, CBM=3, PS=2 */
#define SDRAM_AC_BASE1             0x71003320u  /* BA=0x1C40 */
#define SDRAM_CM_16M               0x00FC0001u  /* V=1, BAM=0x3F */

#define SDRAM_AC_IP                0x00000008u  /* initiate precharge-all */
#define SDRAM_AC_IMRS              0x00000040u  /* initiate mode-register-set */
#define SDRAM_AC_RE                0x00008000u  /* refresh enable */

#define SIM_SOPT2_FBSL_3           0x00000300u
#define SIM_SOPT2_CLKOUTSEL_MASK   0x000000E0u

#define FB_CSPMCR                  (*(volatile uint32_t *)0x4000C060u)
#define FB_CSPMCR_GROUP_MASK       0x0FF0F000u  /* groups 2..5 */
#define FB_CSPMCR_GROUP_2          0x02222000u

static inline void sdram_dummy_write(uint32_t addr, uint8_t value)
{
    /* The controller turns the next access to the block into the command
     * that IP/IMRS requested.  It must be a real write, not a read. */
    *(volatile uint8_t *)addr = value;
}

/* Mux the SDRAM/FlexBus pins on PORTB/C/D (0x4004A000/B000/C000) to ALT5. */
static void sdram_pins_init_all(void)
{
    static const uint8_t off_b[] = {
        0x00, 0x04, 0x08, 0x0C, 0x10, 0x18, 0x1C, 0x20,
        0x24, 0x28, 0x2C, 0x40, 0x44, 0x48, 0x50, 0x54,
        0x58, 0x5C,
    };
    static const uint8_t off_c[] = {
        0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C,
        0x20, 0x24, 0x28, 0x30, 0x34, 0x38, 0x3C, 0x40,
        0x44,
    };
    static const uint8_t off_d[] = { 0x08, 0x0C, 0x10, 0x14, 0x1C };

    volatile uint32_t *pb = (volatile uint32_t *)0x4004A000u;
    volatile uint32_t *pc = (volatile uint32_t *)0x4004B000u;
    volatile uint32_t *pd = (volatile uint32_t *)0x4004C000u;
    for (unsigned i = 0; i < sizeof off_b; i++) pb[off_b[i] / 4] = 0x500u;
    for (unsigned i = 0; i < sizeof off_c; i++) pc[off_c[i] / 4] = 0x500u;
    for (unsigned i = 0; i < sizeof off_d; i++) pd[off_d[i] / 4] = 0x500u;
}

void hal_sdram_init(void)
{
    /* hal_clock_init() already set SIM_SCGC7.SDRAMC, but make this routine
     * independently correct if it is called on its own. */
    SIM->SIM_SCGC7 |= SIM_SIM_SCGC7_SDRAMC_MASK;

    /* CLKDIV1 bit 20, a short settle, then the PORT mux. */
    SIM->SIM_CLKDIV1 |= 0x00100000u;
    for (volatile int i = 0; i < 2000000; i++) { }
    sdram_pins_init_all();

    /* SIM_SOPT2 = (SOPT2 & ~CLKOUTSEL) | FBSL(3). */
    SIM->SIM_SOPT2 = (SIM->SIM_SOPT2 & ~SIM_SOPT2_CLKOUTSEL_MASK) |
                     SIM_SOPT2_FBSL_3;

    /* FlexBus arbitration groups 2..5 -> 2. */
    FB_CSPMCR = (FB_CSPMCR & ~FB_CSPMCR_GROUP_MASK) | FB_CSPMCR_GROUP_2;

    /* Controller timing and the two 16 MiB windows. */
    SDRAM_CTRL = SDRAM_CTRL_RC_342_RTIM_6;
    SDRAM_AC(0) = SDRAM_AC_BASE0;
    SDRAM_CM(0) = SDRAM_CM_16M;
    SDRAM_AC(1) = SDRAM_AC_BASE1;
    SDRAM_CM(1) = SDRAM_CM_16M;

    /* Precharge, wait tRP, mode-register-set, refresh.
     * The dummy writes are the command triggers; keep the order. */
    SDRAM_AC(0) |= SDRAM_AC_IP;
    sdram_dummy_write(0x70000000u, 0xAAu);
    SDRAM_AC(0) |= SDRAM_AC_RE;
    for (volatile int i = 0; i < 125; i++) { }
    SDRAM_AC(0) |= SDRAM_AC_IMRS;
    sdram_dummy_write(0x70001800u, 0xAAu);

    SDRAM_AC(1) |= SDRAM_AC_IP;
    sdram_dummy_write(0x71000000u, 0xAAu);
    SDRAM_AC(1) |= SDRAM_AC_RE;
    for (volatile int i = 0; i < 125; i++) { }
    SDRAM_AC(1) |= SDRAM_AC_IMRS;
    sdram_dummy_write(0x71001800u, 0xAAu);
}
