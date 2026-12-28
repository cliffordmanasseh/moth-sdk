/* SPDX-License-Identifier: MIT */
/* libplay: hal_display -- EVE/FT81x display driver for the Play panel.
 * Rules: display_pins_init() -> display_bringup(); SPI2 is shared with the
 *        snapshot/dump USB requests through hal_eve_busy_enter/leave
 * Public API: hal_display_init(), hal_display_probe(), hal_display_check(),
 *             hal_display_recover(), hal_spi2_xfer(), hal_eve_read_reg(),
 *             hal_display_lines(), hal_display_lines_bg(),
 *             hal_display_message(), hal_display_*_ramg(), snapshots
 *
 * Uses the EVE command processor: host writes go to the RAM_CMD ring, then
 * REG_CMD_WRITE is advanced.  This driver sends three-byte host headers over
 * SPI2 and builds a small display list.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "hal_eve_cmd.h"
#include "hal_display_upload_check.h"
#include "hal_timer.h"
#include "mk66_regs.h"
#include <string.h>

volatile uint32_t hal_eve_id;
volatile uint32_t hal_debug_video[16];
volatile uint32_t hal_spi2_timeouts;

/* Dead-display recovery counters.  A bad REG_ID read is counted;
 * hal_display_recover() re-runs the hardware bring-up without a board power
 * cycle and only counts a recovery when REG_ID answers 0x7C again. */
volatile uint32_t hal_display_recoveries;
volatile uint32_t hal_display_failures;
volatile uint32_t hal_display_bad_probes;

/* RAM_G upload verification counters (0x42 reply bytes 122..125).  Defined
 * here, not in hal_display_font.c, so non-UI apps that only link
 * hal_display.o and hal_usb.o still resolve them. */
volatile uint32_t hal_display_upload_retries;
volatile uint32_t hal_display_upload_failures;

/* EVE SPI2 ownership.  enter/leave are a few cycles with IRQs masked; the
 * USB snapshot path only reads hal_eve_busy and retries, so it never starts
 * a byte in the middle of a command list or RAM_G upload. */
volatile uint32_t hal_eve_busy;

/* Snapshot state lives here so init/recover can invalidate it. */
static volatile uint8_t snap_state;
static volatile uint8_t snap_rotate;

static uint32_t irq_lock(void)
{
    uint32_t p;
    __asm volatile ("mrs %0, primask" : "=r" (p) :: "memory");
    __asm volatile ("cpsid i" ::: "memory");
    return p;
}

static void irq_unlock(uint32_t p)
{
    __asm volatile ("msr primask, %0" :: "r" (p) : "memory");
}

void hal_eve_busy_enter(void)
{
    uint32_t p = irq_lock();
    hal_eve_busy++;
    irq_unlock(p);
}

void hal_eve_busy_leave(void)
{
    uint32_t p = irq_lock();
    if (hal_eve_busy) hal_eve_busy--;
    irq_unlock(p);
}

static int hal_eve_busy_try_enter(void)
{
    uint32_t p = irq_lock();
    if (hal_eve_busy != 0u) {
        irq_unlock(p);
        return -1;
    }
    hal_eve_busy = 1u;
    irq_unlock(p);
    return 0;
}

static void spi2_clear_fifos(uint32_t clr_mask)
{
    /* CLR_TXF is bit 11 (0x800) and CLR_RXF is bit 10 (0x400); keep
     * SMPL_PT (bits 9:8) cleared so MISO sampling phase is never shifted. */
    SPI2->SPI2_MCR = (SPI2->SPI2_MCR & ~SPI2_SPI2_MCR_SMPL_PT_MASK) | clr_mask;
}

static void spi2_halt_and_reset_fifos(void)
{
    SPI2->SPI2_MCR |= SPI2_SPI2_MCR_HALT_MASK;
    *(volatile uint16_t *)((uintptr_t)&SPI2->SPI2_PUSHR + 2u) = 0u; /* clear CONT */
    spi2_clear_fifos(SPI2_SPI2_MCR_CLR_TXF_MASK | SPI2_SPI2_MCR_CLR_RXF_MASK);
    SPI2->SPI2_SR = 0xDA0A0000u;                    /* TCF|TFUF|RFOF|RFDF (W1C) */
    SPI2->SPI2_MCR &= ~SPI2_SPI2_MCR_HALT_MASK;
}

static int display_ready;

/* EVE built-in ROM fonts 16..31 are attached to bitmap handles 16..31.  The
 * debug page uses one directly; no CMD_ROMFONT is needed (that command is
 * 0xFFFFFF3F and only assigns ROM fonts 32..34 to a handle). */
#define DISPLAY_ROM_FONT 20

/* Tiny formatter: avoids pulling in stdio/newlib heap for a status line. */
/* Synchronous SPI2 byte transfer: clear RX FIFO, push one byte, wait for its
 * received byte, pop.  Independent of TCF/TFFF or prior FIFO state. */
uint8_t hal_spi2_xfer(uint8_t b)
{
    uint32_t g;

    /* A healthy byte at the slow panel clock is < 10 us; 20000 loops is a
     * generous bound.  If a FIFO is wedged, clear it instead of spinning
     * (a long per-byte wait would make a 12 KiB upload take minutes). */
    for (g = 0; g < 20000u && ((SPI2->SPI2_SR >> 12) & 0xFu); g++) { }
    if (((SPI2->SPI2_SR >> 12) & 0xFu) != 0u) {
        spi2_clear_fifos(SPI2_SPI2_MCR_CLR_TXF_MASK);
        hal_spi2_timeouts++;
    }
    while ((SPI2->SPI2_SR >> 4) & 0xFu)            /* RXCTR drain */
        (void)SPI2->SPI2_POPR;
    SPI2->SPI2_SR = 0x80020000u;                    /* clear stale TCF, RFDF (W1C) */
    SPI2->SPI2_PUSHR = (uint32_t)b | SPI2_SPI2_PUSHR_PCS0_MASK;
    for (g = 0; g < 20000u && !((SPI2->SPI2_SR >> 4) & 0xFu); g++) { }
    if (((SPI2->SPI2_SR >> 4) & 0xFu) == 0u) {
        spi2_clear_fifos(SPI2_SPI2_MCR_CLR_TXF_MASK | SPI2_SPI2_MCR_CLR_RXF_MASK);
        hal_spi2_timeouts++;
        return 0xFFu;
    }
    uint8_t r = (uint8_t)SPI2->SPI2_POPR;
    SPI2->SPI2_SR = 0x80020000u;
    return r;
}

/* Pipelined burst TX using MK66 DSPI2's 4-entry TX/RX FIFOs.  Keeps up to
 * 4 bytes in flight with CONT=1 until the final byte so SCK runs continuously
 * at 30 MHz (48 CPU cycles/byte).  Returns 0 when all bytes have finished
 * shifting out (rx == n), or -1 on timeout (hal_spi2_timeouts incremented). */
int hal_spi2_write_buf(const uint8_t *buf, uint32_t n)
{
    uint32_t g;
    uint32_t tx = 0u, rx = 0u;

    if (buf == NULL || n == 0u)
        return 0;

    for (g = 0u; g < 20000u && ((SPI2->SPI2_SR >> 12) & 0xFu); g++) { }
    if (((SPI2->SPI2_SR >> 12) & 0xFu) != 0u) {
        spi2_halt_and_reset_fifos();
        hal_spi2_timeouts++;
        return -1;
    }
    while ((SPI2->SPI2_SR >> 4) & 0xFu)
        (void)SPI2->SPI2_POPR;
    SPI2->SPI2_SR = 0x80020000u;                    /* clear stale TCF, RFDF */

    g = 0u;
    while (rx < n) {
        int progressed = 0;
        while (rx < tx && ((SPI2->SPI2_SR >> 4) & 0xFu)) {
            (void)SPI2->SPI2_POPR;
            rx++;
            progressed = 1;
        }
        while (tx < n && (tx - rx) < 4u && ((SPI2->SPI2_SR >> 12) & 0xFu) < 4u) {
            uint32_t cmd = (uint32_t)buf[tx] | SPI2_SPI2_PUSHR_PCS0_MASK;
            if (tx + 1u < n)
                cmd |= SPI2_SPI2_PUSHR_CONT_MASK;
            SPI2->SPI2_PUSHR = cmd;
            tx++;
            progressed = 1;
        }
        if (progressed) {
            g = 0u;
        } else if (++g >= 20000u) {
            spi2_halt_and_reset_fifos();
            hal_spi2_timeouts++;
            return -1;
        }
    }
    SPI2->SPI2_SR = 0x80020000u;
    return 0;
}

static uint8_t spi_xfer(uint8_t b) { return hal_spi2_xfer(b); }

static void spi_byte(uint8_t b) { (void)hal_spi2_xfer(b); }

static void cs_low(void);
static void cs_high(void);

/* CMD_TEXT packs x and y in one word, then font and options in the next;
 * the NUL-terminated string follows.  ROM font handles 16..31 are the
 * built-in fonts, so handle 20 needs no font upload. */
static void text_begin(int x, int y)
{
    eve_cmdb_word(0xFFFFFF0Cu);                    /* CMD_TEXT */
    eve_cmdb_word(((uint32_t)(uint16_t)y << 16) | (uint16_t)x);
    eve_cmdb_word(DISPLAY_ROM_FONT);
}

static void text_line(int x, int y, const char *s)
{
    text_begin(x, y);
    eve_cmdb_str(s);
}

static void cs_low(void)  { GPIOD->GPIOD_PCOR = (1u << 15); }  /* EVE CS# */
static void cs_high(void)
{
    GPIOD->GPIOD_PSOR = (1u << 15);
    /* FT81x tCSH min is 20 ns (~3.6 cycles at 180 MHz); 10 nops gives >=55 ns. */
#if defined(__arm__)
    __asm volatile (
        "nop\n nop\n nop\n nop\n nop\n"
        "nop\n nop\n nop\n nop\n nop\n"
        ::: "memory");
#endif
}

static void host_cmd(uint8_t cmd)
{
    cs_low();
    spi_byte(0x00); spi_byte(cmd); spi_byte(0x00);
    cs_high();
}

static void write_reg(uint32_t addr, uint32_t value)
{
    hal_eve_busy_enter();
    cs_low();
    spi_byte((uint8_t)(0x80u | (addr >> 16)));
    spi_byte((uint8_t)(addr >> 8));
    spi_byte((uint8_t)addr);
    for (int i = 0; i < 4; i++) spi_byte((uint8_t)(value >> (8 * i)));
    cs_high();
    hal_eve_busy_leave();
}


#define DWT_DEMCR  (*(volatile uint32_t *)0xE000EDFCu)
#define DWT_CTRL   (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)

static void eve_delay_ms(int ms)
{
    if (ms <= 0) return;
    if ((DWT_CTRL & 1u) == 0u) {
        DWT_DEMCR |= 0x01000000u;            /* TRCENA */
        DWT_CTRL |= 1u;                      /* CYCCNTENA */
    }
    for (int i = 0; i < ms; i++) {
        uint32_t t0 = DWT_CYCCNT;
        while ((uint32_t)(DWT_CYCCNT - t0) < 180000u) { }
    }
}

static uint32_t eve_read_reg(uint32_t addr)
{
    /* Bulk writes (hal_video.c) can leave the RX FIFO full; an EVE read must
     * start from a known-empty FIFO or it returns stale bytes. */
    hal_eve_busy_enter();
    spi2_clear_fifos(SPI2_SPI2_MCR_CLR_RXF_MASK);
    while ((SPI2->SPI2_SR & 0xF0u) != 0u)    /* RXCTR drain */
        (void)SPI2->SPI2_POPR;
    cs_low();
    spi_byte((uint8_t)(addr >> 16));
    spi_byte((uint8_t)(addr >> 8));
    spi_byte((uint8_t)addr);
    uint8_t b[5];
    for (int i = 0; i < 5; i++) b[i] = spi_xfer(0x00);
    cs_high();
    hal_eve_busy_leave();
    return (uint32_t)b[1] | ((uint32_t)b[2] << 8) |
           ((uint32_t)b[3] << 16) | ((uint32_t)b[4] << 24);
}

uint32_t hal_eve_read_reg(uint32_t addr)
{
    return eve_read_reg(addr);
}

/* ILI9341 SPI2 panel initialization sequence.
 * PD8 high selects the ILI9341 command path (PB19 low); the display-on
 * block runs with PD8/PD10/PD11/PD15 high to latch panel power/backlight. */
static const uint8_t panel_init[] = {
    0x01, 0x28, 0xcf, 0x00, 0x83, 0x30, 0xed, 0x64, 0x03, 0x12, 0x81,
    0xe8, 0x85, 0x01, 0x79, 0xcb, 0x39, 0x2c, 0x00, 0x34, 0x02, 0xf7,
    0x20, 0xea, 0x00, 0x00, 0xc0, 0x26, 0xc1, 0x11, 0xc5, 0x35, 0x3e,
    0xc7, 0xbe, 0x36, 0x20, 0xb1, 0x00, 0x1b, 0xf2, 0x02, 0x26, 0x01,
    0xe0, 0x1f, 0x1a, 0x18, 0x0a, 0x0f, 0x06, 0x45, 0x87, 0x32, 0x0a,
    0x07, 0x02, 0x07, 0x05, 0x00, 0xe1, 0x00, 0x25, 0x27, 0x05, 0x10,
    0x09, 0x3a, 0x78, 0x4d, 0x05, 0x18, 0x0d, 0x38, 0x3a, 0x1f, 0x2a,
    0x00, 0x00, 0xef, 0x00, 0x2b, 0x00, 0x00, 0x3f, 0x01, 0x21, 0xb7,
    0x07, 0xb6, 0x0a, 0x82, 0x27, 0x00, 0x11,
};
static void tft_delay(int ms)
{
    eve_delay_ms(ms);
}

static void tft_cmd(uint8_t c)
{
    GPIOC->GPIOC_PCOR = (1u << 18);   /* D/C low: command */
    GPIOB->GPIOB_PCOR = (1u << 19);   /* CS# low */
    tft_delay(1);
    spi_byte(c);
    GPIOC->GPIOC_PSOR = (1u << 18);   /* D/C high for data */
}

static void tft_data(uint8_t d) { spi_byte(d); }

static void tft_end(void)
{
    GPIOB->GPIOB_PSOR = (1u << 19);   /* CS# high */
    tft_delay(1);
}

static int tft_param_count(uint8_t c)
{
    switch (c) {
    case 0xCF: return 3;
    case 0xED: return 4;
    case 0xE8: return 3;
    case 0xCB: return 5;
    case 0xF7: return 1;
    case 0xEA: return 2;
    case 0xC0: return 1;
    case 0xC1: return 1;
    case 0xC5: return 2;
    case 0xC7: return 1;
    case 0x36: return 1;
    case 0xB1: return 2;
    case 0xF2: return 1;
    case 0x26: return 1;
    case 0xE0: return 15;
    case 0xE1: return 15;
    default: return 0;
    }
}

static void tft_init(void)
{
    /* PD10 is RESET#: low 50 ms, high, 200 ms wait. */
    GPIOD->GPIOD_PCOR = (1u << 10);
    tft_delay(50);
    GPIOD->GPIOD_PSOR = (1u << 10);
    tft_delay(200);

    SPI2->SPI2_CTAR0 = 0xB8560000u;   /* slow TFT clock */
    for (unsigned i = 0; i < sizeof(panel_init); ) {
        uint8_t c = panel_init[i++];
        tft_cmd(c);
        int n = tft_param_count(c);
        for (int k = 0; k < n && i < sizeof(panel_init); k++)
            tft_data(panel_init[i++]);
        tft_end();
        tft_delay(1);
        if (c == 0xE1) break;         /* gamma table ends; display-on tail follows */
    }

    /* Post-gamma panel setup commands. */
    tft_cmd(0x21); tft_end(); tft_delay(1);              /* INVON */
    tft_cmd(0xB7); tft_data(0x07); tft_end(); tft_delay(1);
    tft_cmd(0xB6); tft_data(0x0A); tft_data(0x82);
    tft_data(0x27); tft_data(0x00); tft_end(); tft_delay(1);
    tft_cmd(0x11); tft_end();          /* SLPOUT */
    tft_delay(120);
}

static void tft_display_on(void)
{
    tft_cmd(0x29); tft_end();          /* DISPON */
    tft_delay(20);
}

static uint8_t tft_read_reg(uint8_t reg, uint8_t n)
{
    GPIOD->GPIOD_PSOR = (1u << 15);        /* EVE CS high */
    SPI2->SPI2_CTAR0 = 0xB8560000u;        /* TFT slow clock */
    tft_cmd(0xD9);                         /* read-register command */
    tft_data((uint8_t)(0x10u + n));
    tft_end();
    tft_cmd(reg);                          /* register index */
    (void)spi_xfer(0x00);                  /* dummy */
    uint8_t v = spi_xfer(0x00);
    tft_end();
    return v;
}

static void tft_rgb_mode(void)
{
    tft_cmd(0xB0); tft_data(0x40); tft_end();
    tft_cmd(0xF6); tft_data(0x00); tft_data(0x00); tft_data(0x06); tft_end();
    tft_cmd(0x36); tft_data(0x48); tft_end();

    /* Panel status readbacks for diagnostics. */
    hal_debug_video[8] = tft_read_reg(0x0C, 1);
    hal_debug_video[9] = tft_read_reg(0xB0, 1);
    hal_debug_video[10] = tft_read_reg(0xF6, 1);
    hal_debug_video[11] = tft_read_reg(0xF6, 2);
    hal_debug_video[12] = tft_read_reg(0xF6, 3);

    tft_cmd(0x0C); tft_data(0x00); tft_data(0x00); tft_end();
    (void)tft_read_reg(0x36, 1);
    tft_delay(20);
}

static void eve_clear_rgb(uint32_t rgb)
{
    write_reg(0x300000u, 0x02000000u | (rgb & 0xFFFFFFu));
    write_reg(0x300004u, 0x26000007u);
    write_reg(0x300008u, 0x00000000u);
    write_reg(0x302054u, 2u);
}

static void eve_init(void)
{
    /* PD11 is EVE PD_N, PD15 is CS#. */
    GPIOD->GPIOD_PSOR = (1u << 11) | (1u << 15);
    eve_delay_ms(20);
    GPIOD->GPIOD_PCOR = (1u << 11);
    eve_delay_ms(20);
    GPIOD->GPIOD_PSOR = (1u << 11);
    eve_delay_ms(40);

    SPI2->SPI2_CTAR0 = 0xB8016110u;      /* ~0.94 MHz until REG_ID is valid */
    write_reg(0x3020D4u, 0);             /* PWM_DUTY = 0 first */
    host_cmd(0x00);                      /* ACTIVE, its own CS frame */

    uint32_t id = 0;
    for (int i = 0; i < 1000; i++) {
        id = eve_read_reg(0x302000u);    /* REG_ID */
        /* Only the low byte carries REG_ID; the rest is not checked. */
        if ((id & 0xFFu) == 0x7Cu) break;
        eve_delay_ms(1);
    }
    hal_eve_id = id;
    if ((id & 0xFFu) != 0x7Cu) return;
    hal_eve_id = 0x7Cu;

    for (int i = 0; i < 1000; i++) {     /* poll REG_CPURESET until zero */
        if ((eve_read_reg(0x302020u) & 1u) == 0u) break;
        eve_delay_ms(1);
    }

    /* wr16(0x30209C, rd16 | 0x8000), wr16(0x302098, rd16 | 0x8000).
     * These are the EVE GPIO/DISP enables; the panel stays dark without them. */
    write_reg(0x30209Cu, (eve_read_reg(0x30209Cu) & 0xFFFFu) | 0x8000u);
    write_reg(0x302098u, (eve_read_reg(0x302098u) & 0xFFFFu) | 0x8000u);

    /* EVE timing and backlight configuration. */
    write_reg(0x302034u, 240);       /* HSIZE   */
    write_reg(0x30202Cu, 280);       /* HCYCLE  */
    write_reg(0x302030u, 30);        /* HOFFSET */
    write_reg(0x302038u, 0);         /* HSYNC0  */
    write_reg(0x30203Cu, 10);        /* HSYNC1  */
    write_reg(0x302048u, 320);       /* VSIZE   */
    write_reg(0x302040u, 328);       /* VCYCLE  */
    write_reg(0x302044u, 4);         /* VOFFSET */
    write_reg(0x30204Cu, 0);         /* VSYNC0  */
    write_reg(0x302050u, 4);         /* VSYNC1  */
    write_reg(0x302064u, 2);         /* SWIZZLE */
    write_reg(0x30206Cu, 0);         /* PCLK_POL */
    write_reg(0x302068u, 0);         /* CSPREAD */
    write_reg(0x302058u, 6);         /* ROTATE  */
    write_reg(0x302060u, 1);         /* DITHER  */
    write_reg(0x30205Cu, 0);         /* REG_OUTBITS */
    write_reg(0x302118u, 0x4B0u);    /* GPIOX_DIR */
    write_reg(0x302080u, 0);
    write_reg(0x302084u, 0);
    write_reg(0x302088u, 0x6000u);
    write_reg(0x302070u, 9);         /* PCLK    */
    write_reg(0x3020D0u, 9000);      /* PWM_HZ  */
    for (int d = 0; d < 128; d++) {  /* backlight ramp */
        write_reg(0x3020D4u, (uint32_t)d);
        for (volatile int i = 0; i < 2000; i++) { }
    }

    /* First display list: clear to black until the app draws a page. */
    write_reg(0x300000u, 0x02000000u);   /* CLEAR_COLOR_RGB(0, 0, 0) */
    write_reg(0x300004u, 0x26000007u);   /* CLEAR(1, 1, 1) */
    write_reg(0x300008u, 0x00000000u);
    write_reg(0x302054u, 2u);        /* REG_DLSWAP: swap to the list */

    /* Diagnostic readback: output config and DISP bits. */
    hal_debug_video[0] = eve_read_reg(0x302070u);   /* PCLK */
    hal_debug_video[1] = eve_read_reg(0x30205Cu);   /* OUTBITS */
    hal_debug_video[2] = eve_read_reg(0x302064u);   /* SWIZZLE */
    hal_debug_video[3] = eve_read_reg(0x302058u);   /* REG_ROTATE */
    hal_debug_video[13] = eve_read_reg(0x30209Cu);
    hal_debug_video[14] = eve_read_reg(0x302098u);
    {
        uint32_t f1 = eve_read_reg(0x302004u);    /* REG_FRAMES */
        eve_delay_ms(100);
        hal_debug_video[15] = eve_read_reg(0x302004u) - f1;
    }

    SPI2->SPI2_CTAR0 = 0xB8011110u;  /* fast for frame data */
}

/* Pins and SPI2 mode are re-runnable: recovery calls this again before
 * display_bringup(), without a board power cycle. */
static void display_pins_init(void)
{
    SIM->SIM_SCGC3 |= SIM_SIM_SCGC3_SPI2_MASK;
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTA_MASK | SIM_SIM_SCGC5_PORTB_MASK |
                      SIM_SIM_SCGC5_PORTC_MASK | SIM_SIM_SCGC5_PORTD_MASK |
                      SIM_SIM_SCGC5_PORTE_MASK;

    /* PA5 is the audio amplifier enable: keep it off here; hal_audio_amp()
     * switches it on after the codec is initialised.  PE28 is driven high
     * for the panel. */
    PORTA->PORTA_PCR5 = 0x00000100u;
    GPIOA->GPIOA_PDDR |= (1u << 5);
    GPIOA->GPIOA_PCOR = (1u << 5);
    PORTE->PORTE_PCR28 = 0x00000100u;
    GPIOE->GPIOE_PDDR |= (1u << 28);
    GPIOE->GPIOE_PSOR = (1u << 28);

    /* SPI2 data pins. */
    PORTD->PORTD_PCR12 = 0x00000200u;
    PORTD->PORTD_PCR13 = 0x00000200u;
    PORTD->PORTD_PCR14 = 0x00000200u;

    /* TFT control: PB19=CS#, PC18=D/C, PD10=RESET#. */
    PORTB->PORTB_PCR19 = 0x00000100u;
    PORTC->PORTC_PCR18 = 0x00000100u;
    PORTD->PORTD_PCR10 = 0x00000100u;
    GPIOB->GPIOB_PDDR |= (1u << 19);
    GPIOC->GPIOC_PDDR |= (1u << 18);
    GPIOD->GPIOD_PDDR |= (1u << 10);
    GPIOB->GPIOB_PSOR = (1u << 19);
    GPIOC->GPIOC_PSOR = (1u << 18);
    GPIOD->GPIOD_PSOR = (1u << 10);

    /* EVE control: PD11=PD_N, PD15=CS#. */
    PORTD->PORTD_PCR11 = 0x00000144u;
    PORTD->PORTD_PCR15 = 0x00000144u;
    GPIOD->GPIOD_PDDR |= (1u << 11) | (1u << 15);
    GPIOD->GPIOD_PSOR = (1u << 11) | (1u << 15);

    SPI2->SPI2_MCR = 0x80010C00u;
}

/* Display bring-up order: tft_init -> eve_init -> tft_display_on ->
 * tft_rgb_mode.  Used both at boot and by hal_display_recover(). */
static int display_bringup(void)
{
    tft_init();
    eve_init();
    /* At early boot the EVE may not answer REG_ID yet.
     * Retry eve_init() a few times; count attempts in slot 14. */
    for (int a = 1; a < 6 && (hal_eve_id & 0xFFu) != 0x7Cu; a++) {
        eve_delay_ms(200);
        eve_init();
        hal_debug_sd[14] = (uint32_t)a;
    }
    tft_display_on();
    tft_rgb_mode();

    /* Stable PCLK.  Dark blue background: if the panel stays blue,
     * display init ran but the frame list (hal_video.c) never executed;
     * black means the frame list replaced it. */
    write_reg(0x302070u, 9);
    eve_clear_rgb(0x000060u);

    SPI2->SPI2_CTAR0 = 0xB8011110u;  /* back to EVE/frame settings */
    hal_debug_sub = 4;
    return ((hal_eve_id & 0xFFu) == 0x7Cu) ? 1 : 0;
}

void hal_display_init(void)
{
    if (display_ready) return;
    display_ready = 1;
    snap_state = HAL_DISPLAY_SNAP_IDLE;

    hal_eve_busy_enter();
    display_pins_init();
    hal_debug_sub = 1;
    (void)display_bringup();
    hal_eve_busy_leave();
}

/* Read REG_ID and keep the health counters.  1 = 0x7C, 0 = dead/absent. */
int hal_display_check(void)
{
    if (!display_ready)
        return 0;
    uint32_t id = eve_read_reg(0x302000u);
    hal_eve_id = id;
    if ((id & 0xFFu) == 0x7Cu)
        return 1;
    hal_display_bad_probes++;
    return 0;
}

int hal_display_probe(void)
{
    return hal_display_check();
}

/* Detect a dead EVE and re-run the hardware bring-up (TFT reset + EVE PD_N
 * pulse + timing/PCLK/backlight).  This is a local reset, not a board power
 * cycle.  Returns 0 when REG_ID answers 0x7C again. */
int hal_display_recover(void)
{
    if (!display_ready) {
        hal_display_init();
        return ((hal_eve_id & 0xFFu) == 0x7Cu) ? 0 : -1;
    }

    if (hal_display_check())
        return 0;

    hal_eve_busy_enter();
    hal_debug_sub = 0x20;              /* recovery in progress */
    eve_cmd_reset();                   /* drop stale RAM_CMD state */
    display_pins_init();

    int ok = display_bringup();
    if (ok && hal_display_check()) {
        snap_state = HAL_DISPLAY_SNAP_IDLE;   /* old image is gone */
        hal_display_recoveries++;
        hal_debug_sub = 0x21;          /* recovered */
        hal_eve_busy_leave();
        return 0;
    }

    hal_display_failures++;
    hal_debug_sub = 0x22;              /* still dead */
    hal_eve_busy_leave();
    return -1;
}

/* Page paths call this before touching RAM_CMD: a dead EVE is re-initialised
 * first, and a failed recovery suppresses the page instead of writing into a
 * chip that is not answering. */
static int display_ensure(void)
{
    if (!display_ready) {
        hal_display_init();
        return ((hal_eve_id & 0xFFu) == 0x7Cu) ? 1 : 0;
    }
    if (hal_display_check())
        return 1;
    return hal_display_recover() == 0;
}

/* Common page wrapper: every page goes through the one command writer. */
static void page_begin(uint32_t rgb)
{
    eve_cmdb_begin();
    eve_cmdb_word(0xFFFFFF00u);                 /* CMD_DLSTART */
    eve_cmdb_word(0x02000000u | (rgb & 0xFFFFFFu));
    eve_cmdb_word(0x26000007u);                 /* CLEAR(color|stencil|tag) */
    eve_cmdb_word(0x04000000u | 0xFFFFFFu);     /* COLOR_RGB white */
}

static void page_end(void)
{
    eve_cmdb_word(0x00000000u);                 /* DISPLAY */
    eve_cmdb_word(0xFFFFFF01u);                 /* CMD_SWAP */
    eve_cmdb_end();
}

/* Same page as hal_display_lines(), with an explicit background colour.
 * Apps that need text over a coloured background use this instead of the
 * fixed-black hal_display_lines(). */
void hal_display_lines_bg(const char *lines[], int n, uint32_t rgb)
{
    if (n <= 0) return;
    if (n > 10) n = 10;
    if (!display_ensure()) return;

    page_begin(rgb & 0xFFFFFFu);
    for (int i = 0; i < n; i++)
        text_line(8, 6 + i * 26, lines[i]);
    page_end();

    hal_debug_video[6] = eve_read_reg(0x302000u);
}

void hal_display_message(const char *l1, const char *l2,
                         const char *l3, const char *l4)
{
    if (!display_ensure()) return;
    page_begin(0x101820u);
    text_line(10, 10, l1);
    text_line(10, 40, l2);
    text_line(10, 70, l3);
    text_line(10, 100, l4);
    page_end();
}

/* Multi-line text page using the CMDB writer (the chip owns the 4 KiB
 * command ring wrap and REG_CMD_WRITE publication). */
void hal_display_lines(const char *lines[], int n)
{
    if (n <= 0) return;
    if (n > 10) n = 10;
    if (!display_ensure()) return;

    page_begin(0x000000u);
    for (int i = 0; i < n; i++)
        text_line(8, 6 + i * 26, lines[i]);
    page_end();

    /* REG_CMD_READ/WRITE are sampled by eve_cmdb_end().  Re-read REG_ID at
     * page time: 0x7C proves the EVE was still answering when the page was
     * submitted. */
    hal_debug_video[6] = eve_read_reg(0x302000u);
}


/* ------------------------------------------------------------- snapshot -- */
/* CMD_SNAPSHOT is a coprocessor command (0xFFFFFF1F + ptr).  The EVE writes
 * the 320x240 ARGB4444 screen into RAM_G; the USB 0x49 handler copies it out
 * HAL_DISPLAY_SNAP_STEP bytes per control transfer.  The address is above
 * the font atlas (ends 0xA4000) and below the 1 MiB RAM_G limit. */
#define SNAP_REG_ROTATE     0x302058u

_Static_assert(HAL_DISPLAY_SNAP_ADDR >= 0x000A4000u,
               "snapshot overlaps the font atlas");
_Static_assert(HAL_DISPLAY_SNAP_ADDR + HAL_DISPLAY_SNAP_BYTES <= 0x00100000u,
               "snapshot runs past the 1 MiB RAM_G");

static void snap_ramg_read_locked(uint32_t addr, uint8_t *p, uint32_t len)
{
    cs_low();
    spi_byte((uint8_t)(addr >> 16));
    spi_byte((uint8_t)(addr >> 8));
    spi_byte((uint8_t)addr);
    spi_byte(0x00);                           /* read dummy */
    for (uint32_t i = 0; i < len; i++)
        p[i] = spi_xfer(0x00);
    cs_high();
}

/* General EVE memory read.  Returns -1 if an SPI byte timed out, so a CRC
 * result or a font readback cannot silently contain 0xFF. */
int hal_display_read_ramg(uint32_t addr, void *data, uint32_t len)
{
    uint8_t *p = (uint8_t *)data;
    if (p == NULL || len == 0 || !display_ready)
        return -1;

    uint32_t to0 = hal_spi2_timeouts;
    hal_eve_busy_enter();
    cs_low();
    spi_byte((uint8_t)(addr >> 16));
    spi_byte((uint8_t)(addr >> 8));
    spi_byte((uint8_t)addr);
    spi_byte(0x00);                           /* read dummy */
    for (uint32_t i = 0; i < len; i++)
        p[i] = spi_xfer(0x00);
    cs_high();
    hal_eve_busy_leave();
    return hal_spi2_timeouts == to0 ? 0 : -1;
}

/* CRC of the bytes actually in RAM_G, read back over SPI.  This uses the
 * same standard CRC-32 as the source side; it does not depend on the
 * emulator's CMD_MEMCRC model (which returns 0). */
int hal_display_crc_ramg_ex(uint32_t addr, uint32_t len, uint32_t *crc)
{
    if (crc == NULL || len == 0 || !display_ready)
        return -1;
    if (addr >= 0x00100000u || len > 0x00100000u - addr)
        return -1;

    uint8_t buf[128];
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t off = 0; off < len; off += sizeof buf) {
        uint32_t n = len - off;
        if (n > sizeof buf) n = sizeof buf;
        if (hal_display_read_ramg(addr + off, buf, n) != 0)
            return -1;
        c = hal_upload_crc32_update(c, buf, n);
    }
    *crc = ~c;
    return 0;
}

uint32_t hal_display_crc_ramg(uint32_t addr, uint32_t len)
{
    uint32_t crc = 0;
    return hal_display_crc_ramg_ex(addr, len, &crc) == 0 ? crc : 0xFFFFFFFFu;
}

/* Slow-path recovery before a chunked retry: wait until SPI2 has no TX/RX
 * bytes, then hold CS# high for at least 1 us measured by hal_micros(). */
int hal_display_bus_recover(void)
{
    hal_eve_busy_enter();
    uint32_t t0 = (uint32_t)hal_micros();
    while (((SPI2->SPI2_SR >> 12) & 0xFu) || ((SPI2->SPI2_SR >> 4) & 0xFu)) {
        if ((uint32_t)hal_micros() - t0 >= 1000u) {
            spi2_halt_and_reset_fifos();
            hal_eve_busy_leave();
            return -1;
        }
    }
    cs_high();
    t0 = (uint32_t)hal_micros();
    while ((uint32_t)hal_micros() - t0 < 1u) { }
    hal_eve_busy_leave();
    return 0;
}

/* Board state dump: RAM_G and RAM_DL use the memory-read protocol; the
 * register window is read one 32-bit register per CS frame (registers do
 * not auto-increment like memory).  Acquires hal_eve_busy atomically so a
 * chunk cannot be split or collide with another EVE transaction. */
int hal_eve_dump_read(uint32_t addr, void *data, uint32_t len)
{
    uint8_t *p = (uint8_t *)data;
    if (p == NULL || len == 0)
        return -1;
    if (!display_ready)
        return -1;
    if (hal_eve_busy_try_enter() != 0)
        return 1;

    /* HAL_EVE_DUMP_RAMG_BASE is 0, so only the upper bound needs a test. */
    if (addr < HAL_EVE_DUMP_RAMG_BASE + HAL_EVE_DUMP_RAMG_SIZE) {
        if (len > HAL_EVE_DUMP_RAMG_BASE + HAL_EVE_DUMP_RAMG_SIZE - addr) {
            hal_eve_busy_leave();
            return -1;
        }
        snap_ramg_read_locked(addr, p, len);
        hal_eve_busy_leave();
        return 0;
    }
    if (addr >= HAL_EVE_DUMP_RAMDL_BASE &&
        addr < HAL_EVE_DUMP_RAMDL_BASE + HAL_EVE_DUMP_RAMDL_SIZE) {
        if (len > HAL_EVE_DUMP_RAMDL_BASE + HAL_EVE_DUMP_RAMDL_SIZE - addr) {
            hal_eve_busy_leave();
            return -1;
        }
        snap_ramg_read_locked(addr, p, len);
        hal_eve_busy_leave();
        return 0;
    }
    if (addr < HAL_EVE_DUMP_REG_BASE ||
        addr >= HAL_EVE_DUMP_REG_BASE + HAL_EVE_DUMP_REG_SIZE ||
        len > HAL_EVE_DUMP_REG_BASE + HAL_EVE_DUMP_REG_SIZE - addr) {
        hal_eve_busy_leave();
        return -1;
    }

    for (uint32_t off = 0; off < len; off += 4) {
        uint32_t a = addr + off;
        cs_low();
        spi_byte((uint8_t)(a >> 16));
        spi_byte((uint8_t)(a >> 8));
        spi_byte((uint8_t)a);
        spi_byte(0x00);                       /* read dummy, as eve_read_reg */
        uint8_t b[4];
        for (int i = 0; i < 4; i++)
            b[i] = spi_xfer(0x00);
        cs_high();
        uint32_t n = len - off;
        if (n > 4) n = 4;
        for (uint32_t i = 0; i < n; i++)
            p[off + i] = b[i];
    }
    hal_eve_busy_leave();
    return 0;
}

int hal_display_snapshot(void)
{
    if (!display_ready)
        return -1;
    if (snap_state == HAL_DISPLAY_SNAP_BUSY)
        return 1;                             /* one capture at a time */
    if (hal_eve_busy_try_enter() != 0)
        return 1;                             /* retry when the frame is done */

    /* Non-blocking CMDB submission: never call eve_cmd_recover() or spin on
     * REG_CMDB_SPACE here, so this stays bounded even if called directly. */
    uint32_t to0 = hal_spi2_timeouts;
    snap_rotate = (uint8_t)(eve_read_reg(SNAP_REG_ROTATE) & 7u);
    uint32_t rd = eve_read_reg(0x3020F8u) & 0xFFFu;   /* REG_CMD_READ */
    if (rd == 0xFFFu || hal_spi2_timeouts != to0) {
        snap_state = HAL_DISPLAY_SNAP_ERROR;
        hal_eve_busy_leave();
        return -1;
    }
    uint32_t space = eve_read_reg(0x302574u);         /* REG_CMDB_SPACE */
    if (space > 0x1000u || hal_spi2_timeouts != to0) {
        hal_eve_busy_leave();
        return 1;
    }
    if (space < 8u) {
        hal_eve_busy_leave();
        return 1;
    }
    static const uint8_t pkt[11] = {
        0xB0u, 0x25u, 0x78u,                  /* REG_CMDB_WRITE */
        0x1Fu, 0xFFu, 0xFFu, 0xFFu,           /* CMD_SNAPSHOT */
        (uint8_t)(HAL_DISPLAY_SNAP_ADDR),
        (uint8_t)(HAL_DISPLAY_SNAP_ADDR >> 8),
        (uint8_t)(HAL_DISPLAY_SNAP_ADDR >> 16),
        (uint8_t)(HAL_DISPLAY_SNAP_ADDR >> 24),
    };
    cs_low();
    int rc = hal_spi2_write_buf(pkt, sizeof(pkt));
    cs_high();
    hal_eve_busy_leave();
    if (rc != 0 || hal_spi2_timeouts != to0) {
        snap_state = HAL_DISPLAY_SNAP_ERROR;
        return -1;
    }
    snap_state = HAL_DISPLAY_SNAP_BUSY;
    return 0;
}

int hal_display_snapshot_state(void)
{
    if (snap_state != HAL_DISPLAY_SNAP_BUSY)
        return snap_state;
    if (hal_eve_busy_try_enter() != 0)
        return HAL_DISPLAY_SNAP_BUSY;

    int idle = eve_cmd_idle();
    hal_eve_busy_leave();
    if (idle < 0) {
        snap_state = HAL_DISPLAY_SNAP_ERROR;
        return snap_state;
    }
    if (idle == 1)
        snap_state = HAL_DISPLAY_SNAP_READY;
    return snap_state;
}

uint8_t hal_display_snapshot_rotate(void)
{
    return snap_rotate;
}

int hal_display_snapshot_read(uint32_t off, void *buf, uint32_t len)
{
    if (snap_state != HAL_DISPLAY_SNAP_READY || buf == NULL)
        return -1;
    if (off > HAL_DISPLAY_SNAP_BYTES || len > HAL_DISPLAY_SNAP_BYTES - off)
        return -1;
    if (hal_eve_busy_try_enter() != 0)
        return 1;                             /* retry this chunk */
    snap_ramg_read_locked(HAL_DISPLAY_SNAP_ADDR + off, (uint8_t *)buf, len);
    hal_eve_busy_leave();
    return 0;
}
