/* SPDX-License-Identifier: MIT */
/* libplay: hal_sd -- SD card over the eSDHC, polled PIO block transfers.
 * Rules: 375 kHz default clock; read then clear BRR;
 *        write CMD24 then clear BWR
 * Public API: hal_sd_init(), hal_sd_read_block(), hal_sd_write_block(),
 *             hal_sd_ready(), resumable writes (play_hal.h)
 *
 * Written against the MK66F18 eSDHC register map and the SD physical-layer
 * specification.
 *
 * Block length is always 512 bytes, set with CMD16 rather than parsed from
 * the CSD.  SDSC cards are byte-addressed and SDHC/SDXC block-addressed; the
 * address is converted per card type after ACMD41.
 */
#include "mk66_regs.h"
#include "play_hal.h"
#include "hal_debug.h"
#include "hal_timer.h"
#include <string.h>

#define SDHC ((SDHC_Type *)SDHC_BASE)


/* XFERTYP fields (SVD) */
#define XF_BCEN    (1u << 1)
#define XF_AC12EN  (1u << 2)
#define XF_DTDSEL  (1u << 4)   /* 1 = read from card */
#define XF_MSBSEL  (1u << 5)   /* multi-block */
#define XF_DPSEL   (1u << 21)
#define XF_CMDINX(n) ((uint32_t)(n) << 24)
#define RSPTYP(t)  ((uint32_t)(t) << 16)
/* XFERTYP.RSPTYP: 0 none, 1 136-bit, 2 48-bit, 3 48-bit + busy. */
#define RSP_NONE 0
#define RSP_R1   2
#define RSP_R1B  3
#define RSP_R2   1
#define RSP_R3   2
#define RSP_R7   2

/* PRSSTAT / SYSCTL bits, this part's positions */
#define PRS_CIHB   (1u << 0)
#define PRS_CDIHB  (1u << 1)
#define PRS_SDSTB  (1u << 3)
#define PRS_DAT0   (1u << 24)      /* DLSL bit 0: DAT0 line level */
#define SYS_SDCLKEN (1u << 3)

#define IRQ_CC     (1u << 0)
#define IRQ_TC     (1u << 1)
#define IRQ_BRR    (1u << 5)
#define IRQ_BWR    (1u << 4)

/* Command-phase error flags (IRQSTAT bits 16..19): stop waiting as soon as
 * the eSDHC reports a timeout/CRC/end-bit/index error instead of spinning. */
#define SD_CMD_ERRORS (SDHC_SDHC_IRQSTAT_CTOE_MASK | \
                       SDHC_SDHC_IRQSTAT_CCE_MASK  | \
                       SDHC_SDHC_IRQSTAT_CEBE_MASK | \
                       SDHC_SDHC_IRQSTAT_CIE_MASK)

/* Data-phase errors that end a multi-block transfer.  AC12E is included for
 * CMD18's auto-CMD12; the single-block paths never set it. */
#define SD_IRQ_ERRORS (SDHC_SDHC_IRQSTAT_DTOE_MASK | \
                       SDHC_SDHC_IRQSTAT_DCE_MASK  | \
                       SDHC_SDHC_IRQSTAT_DEBE_MASK | \
                       SDHC_SDHC_IRQSTAT_AC12E_MASK)

volatile uint32_t hal_debug_sd[16];
volatile uint32_t hal_sd_dbg[16];
volatile uint32_t hal_sd_multi_use_acmd23 = 1;
volatile uint32_t hal_sd_multi_use_ac12 = 1;
volatile hal_sd_fail_t hal_sd_last_fail;
static uint32_t last_rsp[4];
static uint32_t block_len = 512;
static bool card_ok;
static bool card_sdhc;

/* Timeouts are computed from the actual SD clock, not a fixed loop count.
 * SD spec: command response 100 ms; read data 100 ms; write busy 250 ms
 * (500 ms for SDXC).  Add the block transfer time and margin. */
static uint32_t sd_clock_hz = 375000;
static uint32_t sd_block_us;
static uint32_t sd_cmd_timeout_us = 100000;
static uint32_t sd_read_timeout_us;
static uint32_t sd_write_timeout_us;
static uint32_t sd_busy_timeout_us;
static uint32_t sd_dtocv;

volatile uint32_t hal_sd_wbusy_last_us, hal_sd_wbusy_max_us, hal_sd_wbusy_over250;
volatile uint32_t hal_sd_rbusy_last_us, hal_sd_rbusy_max_us, hal_sd_rbusy_over100;
volatile uint32_t hal_sd_wbusy_hist[8];
volatile uint32_t hal_sd_writes, hal_sd_reads;

static uint32_t dtocv_for(uint32_t hz, uint32_t timeout_us)
{
    uint64_t ticks = (uint64_t)hz * timeout_us / 1000000u;
    uint32_t d = 0;
    while (d < 14 && ((uint64_t)1 << (13 + d)) < ticks) d++;
    return d;
}

static void sd_timeouts_update(void)
{
    sd_block_us = (512u * 8u * 1000000u + sd_clock_hz - 1u) / sd_clock_hz;
    sd_cmd_timeout_us = 100000;
    sd_read_timeout_us = 100000u + 2u * sd_block_us + 50000u;
    sd_write_timeout_us = 500000u + 2u * sd_block_us + 100000u;
    sd_busy_timeout_us = sd_write_timeout_us;
}

void hal_sd_stats_reset(void)
{
    hal_sd_wbusy_last_us = hal_sd_wbusy_max_us = hal_sd_wbusy_over250 = 0;
    hal_sd_rbusy_last_us = hal_sd_rbusy_max_us = hal_sd_rbusy_over100 = 0;
    hal_sd_writes = hal_sd_reads = 0;
    for (int i = 0; i < 8; i++) hal_sd_wbusy_hist[i] = 0;
    hal_sd_last_fail.irqstat = hal_sd_last_fail.prsstat = 0;
    hal_sd_last_fail.micros = hal_sd_last_fail.dwt_us = hal_sd_last_fail.loops = 0;
    hal_sd_last_fail.code = hal_sd_last_fail.block = hal_sd_last_fail.sub = 0;
}

void hal_sd_timing(hal_sd_timing_t *t)
{
    if (t == NULL) return;
    t->clock_hz = sd_clock_hz;
    t->block_us = sd_block_us;
    t->cmd_us = sd_cmd_timeout_us;
    t->read_us = sd_read_timeout_us;
    t->write_us = sd_write_timeout_us;
    t->busy_us = sd_busy_timeout_us;
    t->dtocv = sd_dtocv;
}

static void wbusy_stat(uint32_t us)
{
    hal_sd_wbusy_last_us = us;
    if (us > hal_sd_wbusy_max_us) hal_sd_wbusy_max_us = us;
    if (us > 250000u) hal_sd_wbusy_over250++;
    uint32_t b;
    if (us < 1000u) b = 0;
    else if (us < 5000u) b = 1;
    else if (us < 10000u) b = 2;
    else if (us < 25000u) b = 3;
    else if (us < 50000u) b = 4;
    else if (us < 100000u) b = 5;
    else if (us < 250000u) b = 6;
    else b = 7;
    hal_sd_wbusy_hist[b]++;
    hal_sd_writes++;
}

static int wait_bit_us(volatile uint32_t *reg, uint32_t bit, uint32_t timeout_us,
                       uint32_t *loops)
{
    hal_deadline_t d;
    hal_deadline_start(&d, timeout_us);
    uint32_t n = 0;
    for (;;) {
        if (*reg & bit) { if (loops) *loops = n; return 1; }
        if (hal_deadline_expired(&d)) { if (loops) *loops = n; return 0; }
        n++;
    }
}

static int wait_clear_us(volatile uint32_t *reg, uint32_t bit, uint32_t timeout_us,
                         uint32_t *loops)
{
    hal_deadline_t d;
    hal_deadline_start(&d, timeout_us);
    uint32_t n = 0;
    for (;;) {
        if (!(*reg & bit)) { if (loops) *loops = n; return 1; }
        if (hal_deadline_expired(&d)) { if (loops) *loops = n; return 0; }
        n++;
    }
}

static int wait_dat_idle(uint32_t *loops);

static void sd_fail(uint32_t code, uint32_t block, uint32_t sub,
                    uint32_t loops, uint64_t t0, const hal_deadline_t *dt)
{
    hal_sd_last_fail.irqstat = SDHC->SDHC_IRQSTAT;
    hal_sd_last_fail.prsstat = SDHC->SDHC_PRSSTAT;
    hal_sd_last_fail.micros = (uint32_t)(hal_micros() - t0);
    hal_sd_last_fail.dwt_us = hal_deadline_elapsed_us(dt);
    hal_sd_last_fail.loops = loops;
    hal_sd_last_fail.code = code;
    hal_sd_last_fail.block = block;
    hal_sd_last_fail.sub = sub;
}

static uint32_t card_rca;
static int last_cmd_err;

static void sd_reset_cmd(void)
{
    SDHC->SDHC_SYSCTL |= SDHC_SDHC_SYSCTL_RSTC_MASK;
    for (int i = 0; i < 200000 &&
         (SDHC->SDHC_SYSCTL & SDHC_SDHC_SYSCTL_RSTC_MASK); i++) ;
    SDHC->SDHC_IRQSTAT = IRQ_CC | SD_CMD_ERRORS;
}

volatile uint32_t hal_sd_init_cmd0, hal_sd_init_r7, hal_sd_init_cmd55;
volatile uint32_t hal_sd_init_ocr, hal_sd_init_rca, hal_sd_init_irq;
volatile uint32_t hal_sd_init_sub, hal_sd_init_rc;

/* Issue one command, wait for Command Complete (or a command error flag),
 * capture the response. */
static uint32_t cmd(uint32_t index, uint32_t arg, uint32_t rsptyp, uint32_t extra)
{
    uint64_t t0 = hal_micros();
    hal_deadline_t dt;
    hal_deadline_start(&dt, 0);
    uint32_t loops = 0;
    last_cmd_err = 0;

    /* Command Inhibit must clear before a command is allowed to start. */
    if (!wait_clear_us(&SDHC->SDHC_PRSSTAT, PRS_CIHB, sd_busy_timeout_us, &loops)) {
        last_cmd_err = 1;
        sd_fail(0xDEADu, 0, 0xC0u | index, loops, t0, &dt);
        return 0xDEADu;
    }

    /* Drop stale CC/TC/error bits from the previous command. */
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    SDHC->SDHC_CMDARG = arg;
    SDHC->SDHC_XFERTYP = XF_CMDINX(index) | RSPTYP(rsptyp) | extra;

    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_CC | SD_CMD_ERRORS,
                     sd_cmd_timeout_us, &loops) ||
        (SDHC->SDHC_IRQSTAT & SD_CMD_ERRORS)) {
        hal_debug_sd[10] = SDHC->SDHC_IRQSTAT;
        last_cmd_err = 1;
        sd_fail(0xDEADu, 0, 0xC0u | index, loops, t0, &dt);
        sd_reset_cmd();
        return 0xDEADu;
    }
    hal_debug_sd[10] = SDHC->SDHC_IRQSTAT;
    last_rsp[0] = SDHC->SDHC_CMDRSP0;
    last_rsp[1] = SDHC->SDHC_CMDRSP1;
    last_rsp[2] = SDHC->SDHC_CMDRSP2;
    last_rsp[3] = SDHC->SDHC_CMDRSP3;
    SDHC->SDHC_IRQSTAT = IRQ_CC;                  /* write-1-to-clear.
                                                   * Clearing TC here would
                                                   * steal the very bit a data
                                                   * command still has to see. */
    return last_rsp[0];
}

int hal_sd_set_clock(int fast)
{
    uint64_t t0 = hal_micros();
    hal_deadline_t dt;
    hal_deadline_start(&dt, 0);
    uint32_t loops = 0;

    /* SIM_SOPT2.SDHCSRC=00 selects the 180 MHz core/system clock:
     *   fast: SDCLKFS=0x01 (/2), DVS=0x3 (/4) -> 0x0000130 = 22.5 MHz
     *   slow: SDCLKFS=0x10 (/32), DVS=0xE (/15) -> 0x00010E0 = 375 kHz */
    sd_clock_hz = fast ? 22500000u : 375000u;
    sd_dtocv = dtocv_for(sd_clock_hz, 1500000u);
    sd_timeouts_update();

    SDHC->SDHC_SYSCTL &= ~SYS_SDCLKEN;
    uint32_t sys = SDHC->SDHC_SYSCTL & 0xFFF0000Fu;
    sys |= (fast ? 0x0000130u : 0x00010E0u);
    sys |= (sd_dtocv & 0xFu) << 16;
    SDHC->SDHC_SYSCTL = sys;
    if (!wait_bit_us(&SDHC->SDHC_PRSSTAT, PRS_SDSTB, sd_cmd_timeout_us, &loops)) {
        sd_fail(1, 0, 0xE0, loops, t0, &dt);
        return -1;
    }
    SDHC->SDHC_SYSCTL |= SYS_SDCLKEN;
    return 0;
}

int hal_sd_init(void)
{
    card_ok = false;
    uint64_t init_t0 = hal_micros();
    hal_deadline_t init_dt;
    hal_deadline_start(&init_dt, 0);
    hal_sd_init_rc = 0;
    hal_sd_init_cmd0 = hal_sd_init_r7 = hal_sd_init_cmd55 = 0xDEADu;
    hal_sd_init_ocr = hal_sd_init_rca = hal_sd_init_irq = 0xDEADu;

    /* Do not poll CINS: card-detect is not routed through SDHC on this board.
     * Grant SDHC bus master (master 5) access to MPU region 0 (harmless while
     * MPU_CESR.VLD=0). */
    *(volatile uint32_t *)0x4000D800u |= 0x0C000000u;

    SIM->SIM_SCGC3 |= SIM_SIM_SCGC3_SDHC_MASK;
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTE_MASK;

    /* PE0-PE5 as pulled-up GPIO inputs first, then card reset. */
    PORTE->PORTE_PCR0 = 0x00000103u;
    PORTE->PORTE_PCR1 = 0x00000103u;
    PORTE->PORTE_PCR2 = 0x00000103u;
    PORTE->PORTE_PCR3 = 0x00000103u;
    PORTE->PORTE_PCR4 = 0x00000103u;
    PORTE->PORTE_PCR5 = 0x00000103u;
    hal_debug_sub = 1;                                 /* GPIO pre-state */

    SDHC->SDHC_SYSCTL = 0x01000000u;                   /* RSTA */
    for (int i = 0; i < 200000 && (SDHC->SDHC_SYSCTL & 0x01000000u); i++) ;
    hal_debug_sub = 2;                                 /* card reset done */

    /* hardware: PE0-PE5 = ALT4 SDHC, except PE2 (SD clock) = 0x440. */
    PORTE->PORTE_PCR0 = 0x00000443u;
    PORTE->PORTE_PCR1 = 0x00000443u;
    PORTE->PORTE_PCR2 = 0x00000440u;
    PORTE->PORTE_PCR3 = 0x00000443u;
    PORTE->PORTE_PCR4 = 0x00000443u;
    PORTE->PORTE_PCR5 = 0x00000443u;

    /* PROCTL reset value 0x20 is EMODE=little-endian, DTW=1-bit, all
     * block-gap bits clear; IRQSTATEN enables command/transfer status bits. */
    SDHC->SDHC_PROCTL = 0x00000020u;
    SDHC->SDHC_IRQSTATEN = 0x117F000Bu;

    /* 400 kHz init clock: SDCLKFS=16, DVS=14, DTOCV=14. */
    SDHC->SDHC_SYSCTL &= ~SYS_SDCLKEN;
    SDHC->SDHC_SYSCTL = (SDHC->SDHC_SYSCTL & 0xFFF0000Fu) | 0x00010E0u |
                        0x000E0000u;
    if (!wait_bit_us(&SDHC->SDHC_PRSSTAT, PRS_SDSTB, sd_cmd_timeout_us, NULL)) {
        hal_sd_init_rc = (uint32_t)-2;
        sd_fail(2, 0, 0xE1, 0, init_t0, &init_dt);
        return -2;
    }
    SDHC->SDHC_SYSCTL |= SYS_SDCLKEN;
    sd_clock_hz = 375000u;
    sd_dtocv = 14u;
    sd_timeouts_update();
    sd_cmd_timeout_us = 1000000u;      /* ACMD41 power-up can take 1 s */

    /* hardware tail: INITA sends the 80 initialization clocks; the
     * bit clears itself when that is done. */
    SDHC->SDHC_SYSCTL |= SDHC_SDHC_SYSCTL_INITA_MASK;
    for (int i = 0; i < 200000 && (SDHC->SDHC_SYSCTL & SDHC_SDHC_SYSCTL_INITA_MASK); i++) ;

    /* RDWML=16: one BRR assertion per 16-word burst, 8 bursts per 512-byte
     * block.  This is the controller's reset value (WML reset 0x00100010);
     * RDWML=1 makes the BREN poll ambiguous and corrupts 6 MHz reads.  Keep
     * WRWML untouched. */
    SDHC->SDHC_WML = (SDHC->SDHC_WML & 0xFFFF0000u) | 16u;
    hal_debug_sub = 3;                                 /* 400 kHz clock stable */

    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    /* Initial IRQSTATEN; per-transfer value 0x117F0137 adds BRR before CMD17.
     * Polled, no NVIC. */
    SDHC->SDHC_IRQSTATEN = 0x117F000Bu;
    SDHC->SDHC_IRQSIGEN = 0;

    uint32_t c0 = 0xDEADu;
    for (int a = 0; a < 3; a++) {
        c0 = cmd(0, 0, RSP_NONE, 0);              /* GO_IDLE_STATE          */
        if (c0 != 0xDEADu) break;
    }
    hal_sd_init_cmd0 = c0;
    hal_debug_sub = 4;

    uint32_t r7 = 0xDEADu;
    for (int a = 0; a < 3; a++) {
        r7 = cmd(8, 0x000001AA, RSP_R7, 0);       /* SEND_IF_COND           */
        if (r7 != 0xDEADu) break;
    }
    hal_sd_init_r7 = r7;
    hal_debug_sd[0] = r7;
    hal_debug_sub = 5;

    /* ACMD41: app command, then the OCR exchange until the card says ready.
     * A command timeout retries the CMD55/CMD41 pair instead of failing on
     * the first miss. */
    int tries = 0, timeouts = 0;
    uint32_t ocr = 0;
    do {
        uint32_t cmd55 = cmd(55, 0, RSP_R1, 0);   /* APP_CMD                */
        hal_sd_init_cmd55 = cmd55;
        hal_debug_sd[1] = cmd55;
        if (cmd55 == 0xDEADu) {
            hal_sd_init_irq = hal_debug_sd[10];
            if (++timeouts > 5) {
                sd_cmd_timeout_us = 100000u;
                hal_sd_init_rc = (uint32_t)-4;
                return -4;
            }
            for (volatile int i = 0; i < 100000; i++) { }
            continue;
        }
        ocr = cmd(41, 0x40FF8000, RSP_R3, 0);     /* SD_SEND_OP_COND, HCS  */
        hal_sd_init_ocr = ocr;
        hal_debug_sd[2] = ocr;
        if (last_cmd_err) {
            hal_sd_init_irq = hal_debug_sd[10];
            if (++timeouts > 5) {
                sd_cmd_timeout_us = 100000u;
                hal_sd_init_rc = (uint32_t)-4;
                return -4;
            }
            for (volatile int i = 0; i < 100000; i++) { }
            continue;
        }
        if (ocr & 0x80000000u) break;
        /* Card power-up can take hundreds of ms. */
        for (volatile int i = 0; i < 100000; i++) { }
    } while (++tries < 1000);
    hal_sd_init_irq = hal_debug_sd[10];
    /* OCR bit31 is the power-up status: 0 = still busy, 1 = ready. */
    if (!(ocr & 0x80000000u)) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-5;
        sd_fail(5, 0, 0xE5, 0, init_t0, &init_dt);
        return -5;
    }
    hal_debug_sub = 6;                            /* ACMD41 ready */

    card_sdhc = (ocr & 0x40000000u) != 0;         /* CCS: block addressing  */
    (void)cmd(2, 0, RSP_R2, 0);                   /* ALL_SEND_CID           */
    if (last_cmd_err) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-6;
        return -6;
    }
    uint32_t rca_rsp = cmd(3, 0, RSP_R1, 0);      /* SEND_RELATIVE_ADDR     */
    uint32_t rca = rca_rsp & 0xFFFF0000u;         /* card-assigned RCA      */
    hal_sd_init_rca = rca_rsp;
    hal_debug_sd[3] = rca_rsp;
    if (last_cmd_err || rca == 0u) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-7;
        return -7;
    }
    card_rca = rca;
    (void)cmd(9, rca, RSP_R2, 0);                 /* SEND_CSD               */
    if (last_cmd_err) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-8;
        return -8;
    }
    (void)cmd(7, rca, RSP_R1, 0);                 /* SELECT_CARD            */
    if (last_cmd_err) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-9;
        return -9;
    }
    /* DAT0 must show not-busy after the select before the first data
     * command; the first access after power-up is the slow one. */
    uint32_t idle_loops = 0;
    if (!wait_dat_idle(&idle_loops)) {
        sd_cmd_timeout_us = 100000u;
        sd_fail(6, 0, 0xEB, idle_loops, init_t0, &init_dt);
        hal_sd_init_rc = (uint32_t)-6;
        return -6;
    }
    /* 4-bit bus: ACMD6 then PROCTL.DTW=4-bit. */
    (void)cmd(55, rca, RSP_R1, 0);                /* APP_CMD                */
    if (last_cmd_err) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-10;
        return -10;
    }
    (void)cmd(6, 2, RSP_R1, 0);                   /* SET_BUS_WIDTH 4-bit    */
    if (last_cmd_err) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-10;
        return -10;
    }
    SDHC->SDHC_PROCTL = 0x00000022u;              /* DTW=4-bit, EMODE=LE   */
    (void)cmd(16, 512, RSP_R1, 0);                /* SET_BLOCKLEN           */
    if (last_cmd_err) {
        sd_cmd_timeout_us = 100000u;
        hal_sd_init_rc = (uint32_t)-11;
        return -11;
    }
    block_len = 512;

    /* Keep initial 375 kHz clock unless the caller explicitly switches to
     * fast Default Speed via hal_sd_set_clock(1). */
    hal_debug_sub = 7;                            /* card selected, 375 kHz */
    sd_cmd_timeout_us = 100000;                   /* normal command timeout */

    hal_debug_sd[3] = SDHC->SDHC_PRSSTAT;
    hal_debug_sd[4] = SDHC->SDHC_SYSCTL;
    hal_debug_sd[5] = SDHC->SDHC_PROCTL;

    card_ok = true;
    hal_sd_init_rc = 0;
    return 0;
}

static void sd_reset_dat(void)
{
    SDHC->SDHC_SYSCTL |= (1u << 26);              /* RSTD */
    for (int i = 0; i < 200000 && (SDHC->SDHC_SYSCTL & (1u << 26)); i++) ;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
}

/* After a failed/aborted block, let the card finish and release DAT0
 * before the next CMD17.  CIHB/CDIHB clear and DLSL bit 0 (DAT0) high. */
static int wait_dat_idle(uint32_t *loops)
{
    hal_deadline_t d;
    hal_deadline_start(&d, sd_busy_timeout_us);
    uint32_t n = 0;
    for (;;) {
        uint32_t ps = SDHC->SDHC_PRSSTAT;
        if (!(ps & (PRS_CIHB | PRS_CDIHB)) && (ps & PRS_DAT0)) {
            if (loops) *loops = n;
            return 1;
        }
        if (hal_deadline_expired(&d)) {
            if (loops) *loops = n;
            return 0;
        }
        n++;
    }
}

int hal_sd_read_block(uint32_t block, void *dst)
{
    uint64_t t0 = hal_micros();
    hal_deadline_t dt;
    hal_deadline_start(&dt, 0);
    uint32_t loops = 0;

    if (!card_ok) { sd_fail(1, block, 0, 0, t0, &dt); return -1; }

    /* A previous block may have left the DAT state machine active. */
    if (SDHC->SDHC_PRSSTAT & 0x2u) sd_reset_dat();

    uint32_t *p = (uint32_t *)dst;
    uint32_t arg = card_sdhc ? block : (block * 512u);
    hal_debug_sd[4] = 0;
    hal_debug_sd[5] = 0;

    /* Wait for the command line, then clear every stale status bit. */
    if (!wait_clear_us(&SDHC->SDHC_PRSSTAT, PRS_CIHB, sd_busy_timeout_us, &loops)) {
        sd_fail(2, block, 0, loops, t0, &dt);
        return -2;
    }
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    SDHC->SDHC_BLKATTR = block_len | (1u << 16);      /* 512 bytes, 1 block */

    /* hardware per-transfer setup: IRQSTATEN adds BRR to the init
     * value.  This must be in place before CMD17 starts the data phase. */
    SDHC->SDHC_IRQSTATEN = 0x117F0137u;
    SDHC->SDHC_IRQSIGEN = 0;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;

    SDHC->SDHC_CMDARG = arg;
    SDHC->SDHC_XFERTYP = XF_CMDINX(17) | RSPTYP(RSP_R1) |
                         XF_DPSEL | XF_DTDSEL;        /* no DMA: PIO */
    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_CC | SD_CMD_ERRORS,
                     sd_cmd_timeout_us, &loops) ||
        (SDHC->SDHC_IRQSTAT & SD_CMD_ERRORS)) {
        hal_debug_sd[1] = 0;
        hal_debug_sd[2] = 0xE2;
        hal_debug_sd[3] = SDHC->SDHC_IRQSTAT;
        hal_debug_sd[4] = SDHC->SDHC_PROCTL;
        hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
        hal_debug_sd[6] = block;
        sd_fail(2, block, 0xE2, loops, t0, &dt);
        sd_reset_cmd();
        return -2;
    }

    hal_debug_sd[9] = SDHC->SDHC_CMDRSP0;         /* CMD17 R1 (not in USB reply) */
    uint64_t t_read = hal_micros();

    /* hardware order: wait for BRR, read the burst from DATPORT, and
     * only then write BRR back.  Clearing BRR before the reads loses the
     * condition once the FIFO holds more than one watermark. */
    int read_words = 0;
    hal_debug_sd[1] = 0;
    hal_debug_sd[2] = 0;
    hal_debug_sd[4] = SDHC->SDHC_PROCTL;
    hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
    hal_debug_sd[6] = block;
    while (read_words < 128) {
        int n = 128 - read_words;
        if (n > 16) n = 16;
        uint32_t st = 0;
        int ok = 0;
        hal_deadline_t db;
        hal_deadline_start(&db, sd_read_timeout_us);
        uint32_t nloops = 0;
        for (;;) {
            st = SDHC->SDHC_IRQSTAT;
            if (st & (SDHC_SDHC_IRQSTAT_DTOE_MASK |
                      SDHC_SDHC_IRQSTAT_DCE_MASK |
                      SDHC_SDHC_IRQSTAT_DEBE_MASK)) {
                hal_debug_sd[1] = (uint32_t)read_words;
                hal_debug_sd[2] = 0xE3;
                hal_debug_sd[3] = st;
                hal_debug_sd[4] = SDHC->SDHC_PROCTL;
                hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
                sd_fail(3, block, 0xE3, nloops, t0, &dt);
                sd_reset_dat();
                wait_dat_idle(NULL);
                return -3;
            }
            if (st & IRQ_BRR) { ok = 1; break; }
            if (hal_deadline_expired(&db)) break;
            nloops++;
        }
        if (!ok) {
            hal_debug_sd[1] = (uint32_t)read_words;
            hal_debug_sd[2] = 0xE3;
            hal_debug_sd[3] = st;
            hal_debug_sd[4] = SDHC->SDHC_PROCTL;
            hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
            sd_fail(3, block, 0xE3, nloops, t0, &dt);
            sd_reset_dat();
            wait_dat_idle(NULL);
            return -3;
        }
        for (int w = 0; w < n; w++)
            p[read_words + w] = SDHC->SDHC_DATPORT;
        read_words += n;
        SDHC->SDHC_IRQSTAT = IRQ_BRR;          /* W1C after the read */
        hal_debug_sd[1] = (uint32_t)read_words;
    }
    hal_debug_sd[1] = 128;

    /* TC must assert now.  Do not accept a block without it: that would hide
     * a DAT/block-gap failure and let the next CMD17 race a card that is
     * still finishing. */
    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_TC, sd_read_timeout_us, &loops)) {
        uint32_t st = SDHC->SDHC_IRQSTAT;
        hal_debug_sd[2] = 0xE4;
        hal_debug_sd[3] = st;
        hal_debug_sd[4] = SDHC->SDHC_PROCTL;
        hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
        sd_fail(4, block, 0xE4, loops, t0, &dt);
        sd_reset_dat();
        wait_dat_idle(NULL);
        return -4;
    }
    uint32_t rbusy = (uint32_t)(hal_micros() - t_read);
    hal_sd_rbusy_last_us = rbusy;
    if (rbusy > hal_sd_rbusy_max_us) hal_sd_rbusy_max_us = rbusy;
    if (rbusy > 100000u) hal_sd_rbusy_over100++;
    hal_sd_reads++;
    hal_debug_sd[2] = 1;
    hal_debug_sd[3] = SDHC->SDHC_IRQSTAT;
    hal_debug_sd[4] = SDHC->SDHC_PROCTL;
    hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    if (!wait_dat_idle(&loops)) {
        hal_debug_sd[2] = 0xEA;
        sd_fail(4, block, 0xEA, loops, t0, &dt);
        return -4;
    }
    return 0;
}

/* Stop a CMD18 that failed before its block count completed.  Resetting only
 * the host side leaves the card streaming, so send CMD12 after RSTD. */
static void sd_abort_read(void)
{
    sd_reset_dat();
    (void)cmd(12, 0, RSP_R1B, 0);
    (void)wait_dat_idle(NULL);
}

/* Bulk read: CMD18 with auto CMD12, PIO through the 128-word FIFO.  This is
 * the project-file path; metadata keeps using hal_sd_read_block().  A failed
 * transfer is stopped with CMD12 so a fallback single-block retry starts
 * from a card in the transfer state. */
int hal_sd_read_blocks(uint32_t block, void *dst, uint32_t count)
{
    uint64_t t0 = hal_micros();
    hal_deadline_t dt;
    hal_deadline_start(&dt, 0);
    uint32_t loops = 0;
    uint32_t *p = (uint32_t *)dst;
    uint32_t total_words;
    uint32_t arg;

    if (count == 0u) return 0;
    if (count == 1u) return hal_sd_read_block(block, dst);
    if (dst == NULL || count > 0xFFFFu) return -1;
    if (!card_ok) { sd_fail(1, block, 0, 0, t0, &dt); return -1; }

    /* A previous block may have left the DAT state machine active. */
    if (SDHC->SDHC_PRSSTAT & 0x2u) sd_reset_dat();

    arg = card_sdhc ? block : (block * 512u);
    total_words = count * 128u;
    hal_debug_sd[0] = count;
    hal_debug_sd[4] = 0;
    hal_debug_sd[5] = 0;

    if (!wait_clear_us(&SDHC->SDHC_PRSSTAT, PRS_CIHB, sd_busy_timeout_us,
                       &loops)) {
        sd_fail(2, block, 0, loops, t0, &dt);
        return -2;
    }
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    SDHC->SDHC_BLKATTR = block_len | ((count & 0xFFFFu) << 16);
    SDHC->SDHC_IRQSTATEN = 0x117F0137u;
    SDHC->SDHC_IRQSIGEN = 0;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;

    SDHC->SDHC_CMDARG = arg;
    SDHC->SDHC_XFERTYP = XF_CMDINX(18) | RSPTYP(RSP_R1) |
                         XF_DPSEL | XF_DTDSEL | XF_MSBSEL | XF_BCEN |
                         XF_AC12EN;
    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_CC | SD_CMD_ERRORS,
                     sd_cmd_timeout_us, &loops) ||
        (SDHC->SDHC_IRQSTAT & SD_CMD_ERRORS)) {
        hal_debug_sd[1] = 0;
        hal_debug_sd[2] = 0xE2;
        hal_debug_sd[3] = SDHC->SDHC_IRQSTAT;
        hal_debug_sd[4] = SDHC->SDHC_PROCTL;
        hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
        hal_debug_sd[6] = block;
        sd_fail(2, block, 0xE2, loops, t0, &dt);
        sd_reset_cmd();
        return -2;
    }

    hal_debug_sd[9] = SDHC->SDHC_CMDRSP0;
    uint64_t t_read = hal_micros();

    /* Same hardware order as the single-block path: wait for BRR, drain the
     * burst from DATPORT, then clear BRR.  The FIFO is 128 words; 16 words
     * per pass keeps the wait short and lets the host service the deadline. */
    uint32_t read_words = 0;
    hal_debug_sd[1] = 0;
    hal_debug_sd[2] = 0;
    hal_debug_sd[4] = SDHC->SDHC_PROCTL;
    hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
    hal_debug_sd[6] = block;
    while (read_words < total_words) {
        uint32_t n = total_words - read_words;
        if (n > 16u) n = 16u;
        uint32_t st = 0;
        int ok = 0;
        hal_deadline_t db;
        hal_deadline_start(&db, sd_read_timeout_us);
        uint32_t nloops = 0;

        for (;;) {
            st = SDHC->SDHC_IRQSTAT;
            if (st & SD_IRQ_ERRORS) {
                hal_debug_sd[1] = read_words;
                hal_debug_sd[2] = 0xE3;
                hal_debug_sd[3] = st;
                hal_debug_sd[4] = SDHC->SDHC_PROCTL;
                hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
                sd_fail(3, block, 0xE3, nloops, t0, &dt);
                sd_abort_read();
                return -3;
            }
            if (st & IRQ_BRR) { ok = 1; break; }
            if (hal_deadline_expired(&db)) break;
            nloops++;
        }
        if (!ok) {
            hal_debug_sd[1] = read_words;
            hal_debug_sd[2] = 0xE3;
            hal_debug_sd[3] = st;
            hal_debug_sd[4] = SDHC->SDHC_PROCTL;
            hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
            sd_fail(3, block, 0xE3, nloops, t0, &dt);
            sd_abort_read();
            return -3;
        }
        for (uint32_t w = 0; w < n; w++)
            p[read_words + w] = SDHC->SDHC_DATPORT;
        read_words += n;
        SDHC->SDHC_IRQSTAT = IRQ_BRR;          /* W1C after the read */
        hal_debug_sd[1] = read_words;
    }
    hal_debug_sd[1] = read_words;

    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_TC, sd_read_timeout_us,
                     &loops)) {
        uint32_t st = SDHC->SDHC_IRQSTAT;
        hal_debug_sd[2] = 0xE4;
        hal_debug_sd[3] = st;
        hal_debug_sd[4] = SDHC->SDHC_PROCTL;
        hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
        sd_fail(4, block, 0xE4, loops, t0, &dt);
        sd_abort_read();
        return -4;
    }

    uint32_t rbusy = (uint32_t)(hal_micros() - t_read);
    hal_sd_rbusy_last_us = rbusy;
    if (rbusy > hal_sd_rbusy_max_us) hal_sd_rbusy_max_us = rbusy;
    if (rbusy > 100000u) hal_sd_rbusy_over100++;
    hal_sd_reads += count;
    hal_debug_sd[2] = 1;
    hal_debug_sd[3] = SDHC->SDHC_IRQSTAT;
    hal_debug_sd[4] = SDHC->SDHC_PROCTL;
    hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;

    /* AC12EN completes CMD12 in hardware.  If the card is still busy after
     * the block count, stop it explicitly rather than leaving DAT active. */
    if (!wait_dat_idle(&loops)) {
        (void)cmd(12, 0, RSP_R1B, 0);
        if (!wait_dat_idle(&loops)) {
            hal_debug_sd[2] = 0xEA;
            sd_fail(4, block, 0xEA, loops, t0, &dt);
            return -4;
        }
    }
    return 0;
}

int hal_sd_write_block(uint32_t block, const void *src)
{
    uint64_t t0 = hal_micros();
    hal_deadline_t dt;
    hal_deadline_start(&dt, 0);
    uint32_t loops = 0;

    if (!card_ok) { sd_fail(1, block, 0, 0, t0, &dt); return -1; }
    if (SDHC->SDHC_PRSSTAT & 0x2u) sd_reset_dat();

    const uint32_t *p = (const uint32_t *)src;
    uint32_t arg = card_sdhc ? block : (block * 512u);
    hal_debug_sd[4] = 0;
    hal_debug_sd[5] = 0;

    if (!wait_clear_us(&SDHC->SDHC_PRSSTAT, PRS_CIHB, sd_busy_timeout_us, &loops)) {
        sd_fail(2, block, 0, loops, t0, &dt);
        return -2;
    }
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    SDHC->SDHC_BLKATTR = block_len | (1u << 16);
    SDHC->SDHC_IRQSTATEN = 0x117F0137u;
    SDHC->SDHC_IRQSIGEN = 0;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;

    SDHC->SDHC_CMDARG = arg;
    SDHC->SDHC_XFERTYP = XF_CMDINX(24) | RSPTYP(RSP_R1) | XF_DPSEL;
    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_CC | SD_CMD_ERRORS,
                     sd_cmd_timeout_us, &loops) ||
        (SDHC->SDHC_IRQSTAT & SD_CMD_ERRORS)) {
        hal_debug_sd[1] = 0;
        hal_debug_sd[2] = 0xE6;
        hal_debug_sd[3] = SDHC->SDHC_IRQSTAT;
        sd_fail(2, block, 0xE6, loops, t0, &dt);
        sd_reset_cmd();
        return -2;
    }

    int written = 0;
    while (written < 128) {
        int n = 128 - written;
        if (n > 16) n = 16;
        uint32_t st = 0;
        int ok = 0;
        hal_deadline_t db;
        hal_deadline_start(&db, sd_write_timeout_us);
        uint32_t nloops = 0;
        for (;;) {
            st = SDHC->SDHC_IRQSTAT;
            if (st & (SDHC_SDHC_IRQSTAT_DTOE_MASK |
                      SDHC_SDHC_IRQSTAT_DCE_MASK |
                      SDHC_SDHC_IRQSTAT_DEBE_MASK)) {
                hal_debug_sd[1] = (uint32_t)written;
                hal_debug_sd[2] = 0xE7;
                hal_debug_sd[3] = st;
                sd_fail(3, block, 0xE7, nloops, t0, &dt);
                sd_reset_dat();
                wait_dat_idle(NULL);
                return -3;
            }
            if (st & IRQ_BWR) { ok = 1; break; }
            if (hal_deadline_expired(&db)) break;
            nloops++;
        }
        if (!ok) {
            hal_debug_sd[1] = (uint32_t)written;
            hal_debug_sd[2] = 0xE8;
            hal_debug_sd[3] = st;
            sd_fail(3, block, 0xE8, nloops, t0, &dt);
            sd_reset_dat();
            wait_dat_idle(NULL);
            return -3;
        }
        for (int w = 0; w < n; w++) {
            SDHC->SDHC_DATPORT = p[written + w];
        }
        written += n;
        SDHC->SDHC_IRQSTAT = IRQ_BWR;
        hal_debug_sd[1] = (uint32_t)written;
    }
    hal_debug_sd[1] = 128;

    uint64_t t_busy = hal_micros();
    if (!wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_TC, sd_write_timeout_us, &loops)) {
        uint32_t st = SDHC->SDHC_IRQSTAT;
        hal_debug_sd[2] = 0xE9;
        hal_debug_sd[3] = st;
        sd_fail(4, block, 0xE9, loops, t0, &dt);
        sd_reset_dat();
        wait_dat_idle(NULL);
        return -4;
    }
    int idle = wait_dat_idle(&loops);
    uint32_t wbusy = (uint32_t)(hal_micros() - t_busy);
    wbusy_stat(wbusy);
    hal_debug_sd[2] = 1;
    hal_debug_sd[3] = SDHC->SDHC_IRQSTAT;
    hal_debug_sd[4] = SDHC->SDHC_PROCTL;
    hal_debug_sd[5] = SDHC->SDHC_PRSSTAT;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFF;
    if (!idle) {
        hal_debug_sd[2] = 0xEA;
        sd_fail(4, block, 0xEA, loops, t0, &dt);
        return -4;
    }
    return 0;
}

/* DAT0 high and no command/data inhibit => the card has finished programming
 * the block just handed to it.  Returns 0 when idle, 1 when the budget ran
 * out (the caller keeps the session and polls again). */
static int wait_dat_idle_budget(uint32_t us)
{
    uint64_t t0 = hal_micros();
    for (;;) {
        uint32_t ps = SDHC->SDHC_PRSSTAT;
        if (!(ps & (PRS_CIHB | PRS_CDIHB)) && (ps & PRS_DAT0))
            return 0;
        if ((uint32_t)(hal_micros() - t0) >= us)
            return 1;
    }
}

static uint32_t multi_left(uint64_t t0, uint32_t budget_us)
{
    uint32_t used = (uint32_t)(hal_micros() - t0);
    return used >= budget_us ? 0u : budget_us - used;
}

#define MULTI_IRQ_ERRORS (SDHC_SDHC_IRQSTAT_DTOE_MASK  | \
                          SDHC_SDHC_IRQSTAT_DCE_MASK   | \
                          SDHC_SDHC_IRQSTAT_DEBE_MASK  | \
                          SDHC_SDHC_IRQSTAT_AC12E_MASK)


/* CMD13 SEND_STATUS.  Returns 0 when the card is in tran with READY_FOR_DATA,
 * 1 when it is still busy, -1 when CMD13 itself failed.  The R1 and IRQSTAT
 * are latched in hal_sd_dbg[6..7]. */
static int sd_wait_tran(uint32_t budget_us)
{
    uint64_t t0 = hal_micros();
    for (;;) {
        uint32_t loops = 0;
        if (!wait_clear_us(&SDHC->SDHC_PRSSTAT, PRS_CIHB, 2000u, &loops))
            return 1;                       /* command line still inhibited */
        if (cmd(13, card_rca, RSP_R1, 0) == 0xDEADu)
            return -1;
        hal_sd_dbg[6] = last_rsp[0];
        hal_sd_dbg[7] = hal_debug_sd[10];
        /* CURRENT_STATE = tran(4), READY_FOR_DATA = 1 -> 0x900 */
        if ((last_rsp[0] & 0x1F00u) == 0x0900u)
            return 0;
        if ((uint32_t)(hal_micros() - t0) >= budget_us)
            return 1;
    }
}

static int multi_abort(hal_sd_multi_t *m, uint32_t sub, uint64_t t0)
{
    hal_deadline_t dt;
    hal_deadline_start(&dt, 0);
    sd_fail(3, m->block, sub, 0, t0, &dt);
    m->active = 0;
    m->state = 4;
    /* Reset only the host side leaves the card waiting for the rest of the
     * CMD25 blocks, and every later command then times out (CTOE).  CMD12
     * ends the card's transfer. */
    sd_reset_dat();
    if (cmd(12, 0, RSP_R1B, 0) == 0xDEADu)
        hal_sd_dbg[14] = 0xDEADu;
    else
        hal_sd_dbg[14] = last_rsp[0];
    (void)sd_wait_tran(50000u);
    hal_sd_dbg[15] = hal_debug_sd[10];
    return -1;
}

void hal_sd_write_multi_abort(hal_sd_multi_t *m)
{
    if (m != NULL && m->active)
        (void)multi_abort(m, 0xEE, m->started_us);
}


int hal_sd_write_block_start(hal_sd_block_t *b, uint32_t block,
                             const void *src, uint32_t budget_us)
{
    if (b == NULL || src == NULL || !card_ok)
        return -1;
    memset(b, 0, sizeof *b);
    b->block = block;
    b->src = (const uint32_t *)src;
    if (SDHC->SDHC_PRSSTAT & 0x2u) sd_reset_dat();
    int tr = sd_wait_tran(budget_us);
    if (tr != 0)
        return tr;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFFu;
    SDHC->SDHC_BLKATTR = block_len | (1u << 16);
    SDHC->SDHC_IRQSTATEN = 0x117F0137u;
    SDHC->SDHC_IRQSIGEN = 0;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFFu;
    uint32_t arg = card_sdhc ? block : block * 512u;
    if (cmd(24, arg, RSP_R1, XF_DPSEL) == 0xDEADu)
        return -1;
    b->started_us = (uint32_t)hal_micros();
    b->active = 1;
    b->state = 1;
    return 0;
}

int hal_sd_write_block_step(hal_sd_block_t *b, uint32_t budget_us)
{
    if (b == NULL || !b->active) return 0;
    if (budget_us == 0) budget_us = 1;
    uint64_t t0 = hal_micros();

    for (;;) {
        uint32_t st = SDHC->SDHC_IRQSTAT;
        if (st & MULTI_IRQ_ERRORS) {
            hal_deadline_t dt;
            hal_deadline_start(&dt, 0);
            sd_fail(4, b->block, 0xE7, 0, t0, &dt);
            b->active = 0;
            sd_reset_dat();
            (void)sd_wait_tran(50000u);
            return -1;
        }
        uint32_t left = multi_left(t0, budget_us);
        if (left == 0) return 1;

        if (b->state == 1) {
            while (b->words < 128u) {
                st = SDHC->SDHC_IRQSTAT;
                if (st & MULTI_IRQ_ERRORS) {
                    hal_deadline_t dt;
                    hal_deadline_start(&dt, 0);
                    sd_fail(4, b->block, 0xE7, 0, t0, &dt);
                    b->active = 0;
                    sd_reset_dat();
                    (void)sd_wait_tran(50000u);
                    return -1;
                }
                if (!(st & IRQ_BWR)) {
                    uint32_t loops = 0;
                    left = multi_left(t0, budget_us);
                    if (left == 0) return 1;
                    (void)wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_BWR,
                                      left, &loops);
                    continue;
                }
                for (int w = 0; w < 16; w++)
                    SDHC->SDHC_DATPORT = b->src[b->words + (uint32_t)w];
                b->words += 16u;
                SDHC->SDHC_IRQSTAT = IRQ_BWR;
                if (b->words < 128u && multi_left(t0, budget_us) == 0)
                    return 1;
            }
            b->state = 2;
        }

        if (b->state == 2) {
            if (!(SDHC->SDHC_IRQSTAT & IRQ_TC)) {
                uint32_t loops = 0;
                left = multi_left(t0, budget_us);
                if (left == 0) return 1;
                (void)wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_TC, left, &loops);
                continue;
            }
            b->state = 3;
        }

        if (b->state == 3) {
            left = multi_left(t0, budget_us);
            if (left == 0) return 1;
            if (wait_dat_idle_budget(left) != 0)
                return 1;
            b->active = 0;
            hal_sd_writes++;
            hal_debug_sd[2] = 1;
            SDHC->SDHC_IRQSTAT = 0xFFFFFFFFu;
            return 0;
        }
    }
}

void hal_sd_write_block_abort(hal_sd_block_t *b)
{
    if (b == NULL || !b->active) return;
    b->active = 0;
    sd_reset_dat();
    (void)sd_wait_tran(50000u);
}

/* Start one CMD25 session for `count` blocks at `block`.  Returns 0 when the
 * card accepted the command, 1 when it is still busy with an earlier write
 * (call again), -1 on error. */
int hal_sd_write_multi_start(hal_sd_multi_t *m, uint32_t block, uint32_t count)
{
    if (m == NULL || count == 0 || count > 0xFFFFu || !card_ok)
        return -1;
    memset(m, 0, sizeof *m);
    m->block = block;
    m->count = count;
    if (SDHC->SDHC_PRSSTAT & 0x2u) sd_reset_dat();

    int tr = sd_wait_tran(2000u);
    if (tr != 0)
        return tr;                   /* still programming: retry this step */

    SDHC->SDHC_IRQSTAT = 0xFFFFFFFFu;
    SDHC->SDHC_BLKATTR = block_len | ((count & 0xFFFFu) << 16);
    SDHC->SDHC_IRQSTATEN = 0x117F0137u;
    SDHC->SDHC_IRQSIGEN = 0;
    SDHC->SDHC_IRQSTAT = 0xFFFFFFFFu;

    uint32_t arg = card_sdhc ? block : block * 512u;
    if (cmd(55, card_rca, RSP_R1, 0) == 0xDEADu)
        return -1;
    hal_sd_dbg[8] = last_rsp[0];
    hal_sd_dbg[9] = hal_debug_sd[10];
    if (hal_sd_multi_use_acmd23) {
        /* SET_WR_BLK_ERASE_COUNT lets the card erase the whole run before the
         * first data block, so the per-block busy inside the run is short. */
        if (cmd(23, count, RSP_R1, 0) == 0xDEADu)
            return -1;
        hal_sd_dbg[10] = last_rsp[0];
        hal_sd_dbg[11] = hal_debug_sd[10];
    } else {
        hal_sd_dbg[10] = 0xFFFFFFFFu;   /* skipped */
        hal_sd_dbg[11] = 0;
    }
    uint32_t extra = XF_DPSEL | XF_MSBSEL | XF_BCEN;
    if (hal_sd_multi_use_ac12)
        extra |= XF_AC12EN;
    m->cmd12 = 0;
    if (cmd(25, arg, RSP_R1, extra) == 0xDEADu)
        return -1;
    hal_sd_dbg[12] = last_rsp[0];
    hal_sd_dbg[13] = hal_debug_sd[10];
    if (last_rsp[0] & 0xFDF9E000u) {   /* R1 error: card refused the write */
        hal_debug_sd[11] = last_rsp[0];
        return -1;
    }

    m->started_us = (uint32_t)hal_micros();
    m->index = 0;
    m->words = 0;
    m->active = 1;
    m->state = 1;
    hal_debug_sd[4] = count;
    return 0;
}

/* Feed blocks to the open CMD25 session.  `block_src` is the 512-byte block
 * at m->index (the same block must be passed again if the call returns 1
 * while m->words != 0).  Returns 0 when the last block and its programming
 * are complete, 1 when the budget ran out, -1 on error. */
int hal_sd_write_multi_step(hal_sd_multi_t *m, const void *block_src,
                            uint32_t budget_us)
{
    if (m == NULL || !m->active) return 0;
    if (budget_us == 0) budget_us = 1;

    /* A card that never raises BWR/TC must not hang the main loop. */
    if ((uint32_t)(hal_micros() - m->started_us) > 5000000u) {
        hal_debug_sd[12] = m->index;
        return multi_abort(m, 0xED, m->started_us);
    }

    uint64_t t0 = hal_micros();
    const uint32_t *p = (const uint32_t *)block_src;

    for (;;) {
        if (SDHC->SDHC_IRQSTAT & MULTI_IRQ_ERRORS)
            return multi_abort(m, 0xE7, t0);

        uint32_t left = multi_left(t0, budget_us);
        if (left == 0) return 1;

        if (m->state == 1) {
            /* Fill the host FIFO for block m->index. */
            while (m->words < 128u) {
                uint32_t st = SDHC->SDHC_IRQSTAT;
                if (st & MULTI_IRQ_ERRORS)
                    return multi_abort(m, 0xE7, t0);
                if (!(st & IRQ_BWR)) {
                    uint32_t loops = 0;
                    left = multi_left(t0, budget_us);
                    if (left == 0) return 1;
                    (void)wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_BWR,
                                      left, &loops);
                    continue;
                }
                for (int w = 0; w < 16; w++)
                    SDHC->SDHC_DATPORT = p[m->words + (uint32_t)w];
                m->words += 16u;
                SDHC->SDHC_IRQSTAT = IRQ_BWR;
                if (m->words < 128u && multi_left(t0, budget_us) == 0)
                    return 1;
            }
            m->state = 2;
        }

        if (m->state == 2) {
            /* The block is in the card; wait for its programming. */
            left = multi_left(t0, budget_us);
            if (left == 0) return 1;
            if (wait_dat_idle_budget(left) != 0) return 1;
            m->index++;
            m->words = 0;
            if (m->index >= m->count) {
                m->state = 3;
            } else {
                /* One block per call: the caller supplies src + index*512 on
                 * the next step, so the 1.8 ms budget is never exceeded. */
                m->state = 1;
                return 1;
            }
        }

        if (m->state == 3) {
            left = multi_left(t0, budget_us);
            if (left == 0) return 1;
            if (!(SDHC->SDHC_IRQSTAT & IRQ_TC)) {
                uint32_t loops = 0;
                (void)wait_bit_us(&SDHC->SDHC_IRQSTAT, IRQ_TC, left, &loops);
                continue;
            }
            /* Without AC12EN the card stays in data/rcv after the last
             * block; CMD12 must stop it.  With AC12EN wait for the auto
             * CMD12 and DAT0 to finish. */
            left = multi_left(t0, budget_us);
            if (left == 0) return 1;
            if (!hal_sd_multi_use_ac12) {
                if (!m->cmd12) {
                    (void)cmd(12, 0, RSP_R1B, 0);
                    m->cmd12 = 1;
                }
                left = multi_left(t0, budget_us);
                if (left == 0) return 1;
                if (sd_wait_tran(left) != 0)
                    return 1;
            } else if (wait_dat_idle_budget(left) != 0) {
                return 1;
            }
            m->active = 0;
            m->state = 4;
            hal_sd_writes++;
            hal_debug_sd[2] = 1;
            SDHC->SDHC_IRQSTAT = 0xFFFFFFFFu;
            return 0;
        }
    }
}

int hal_sd_ready(void) { return card_ok; }

/* Card-level flush: wait until CMD13 reports tran + READY_FOR_DATA.  The
 * block write waits for the data-end bit, but a card may still hold the
 * write in its internal cache; an atomic file save that resets or loses
 * power before that cache commits leaves the FAT/root directory stale.
 * fat32_dev_t.sync calls this after every atomic rename step. */
int hal_sd_sync(void)
{
    if (!card_ok) return -1;
    return sd_wait_tran(500000u) == 0 ? 0 : -1;
}
