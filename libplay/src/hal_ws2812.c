/* SPDX-License-Identifier: MIT */
/* libplay: hal_ws2812
 *
 * Rules: SPI0 owns PA15-PA17; the frame is expanded in RAM and fed by eDMA;
 *        the frame call kicks the DMA and returns, it does not wait;
 *        start frames from the main loop only, never from a PIT/ISR
 * Public API: hal_ws2812_init(), hal_ws2812_fill(), hal_ws2812_marker(),
 *             hal_ws2812_frame(), hal_ws2812_busy()
 */
/* hal_ws2812.c -- the 322-LED WS2812 output path, DMA-fed and asynchronous.
 *
 * One 8-bit SPI frame carries ONE WS2812 bit, coded as 0x07 for '1' and
 * 0x3F for '0'.  A colour byte needs eight SPI bytes, one LED needs 24, and
 * the 322-LED frame is 7728 bytes.
 *
 * Programs SPI0, copies an eDMA TCD, and starts eDMA channel 2 without
 * waiting for the frame.  `hal_ws2812_fill/frame/marker` expand the colours,
 * kick the channel and return.  The next call first checks the previous frame:
 * if it is still running, the new frame is dropped (`hal_ws2812_busy()` is
 * true); otherwise the channel is cleaned/drained and the new frame starts.
 *
 * Main-loop only.  The frame teardown halts SPI0, clears the RX/TX FIFOs and
 * the SR flags, and that cleanup can spin while the last bytes drain.  It is
 * not an ISR-safe path.  Call fill/frame/marker from the main loop; a timer
 * callback must only set a request flag.
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_timer.h"

#define LEDS 322
#define WS_DMA_CHANNEL 2u
#define WS_BYTES (LEDS * 24u)
#define WS_DMAMUX_SPI0_TX 0x8Fu
#define WS_VECTOR ((volatile uint32_t *)0x1FFF0600u)
#define WS_IRQ_INDEX (16u + 2u)     /* eDMA channel 2 = IRQ2 */
#define WS_BUSY_TIMEOUT_MS 50u      /* ~5x a 322-LED frame (~10 ms) */

static uint8_t txbuf[WS_BYTES];
static volatile int started;
static volatile int dma_done;
static uint32_t frame_start_ms;

static void spi_clean(void);

/* eDMA channel 2 major-loop completion.  Uses the eDMA interrupt and a
 * completion flag rather than polling TCD_CSR.DONE.  The ISR only clears
 * the request/DONE and sets the flag; the SPI FIFO cleanup stays in the main
 * loop so it cannot race the frame start. */
static void ws_dma_irq(void)
{
    DMA->DMA_CINT = WS_DMA_CHANNEL;
    DMA->DMA_CDNE = WS_DMA_CHANNEL;
    SPI0->SPI0_RSER &= ~0x03000000u;
    dma_done = 1;
}

static uint8_t *expand(uint8_t *p, uint8_t g, uint8_t r, uint8_t b)
{
    const uint8_t v[3] = { g, b, r };      /* wire order is GBR */
    for (int n = 0; n < 3; n++) {
        for (int bit = 7; bit >= 0; bit--) {
            *p++ = (v[n] & (1u << bit)) ? 0x07u : 0x3Fu;
        }
    }
    return p;
}

static void drain(void)
{
    uint64_t start = hal_micros();
    while (((SPI0->SPI0_SR >> 12) & 0xFu) != 0u) {
        if ((uint32_t)(hal_micros() - start) >= 2000u) break;
    }
}

int hal_ws2812_busy(void)
{
    if (!started || dma_done) return 0;
    if ((uint32_t)(hal_millis() - frame_start_ms) >= WS_BUSY_TIMEOUT_MS) {
        /* A missed eDMA completion IRQ would otherwise leave started=1
         * forever and freeze all pad LEDs.  Tear down SPI0/eDMA cleanly
         * so the next frame can run. */
        spi_clean();
        started = 0;
        dma_done = 0;
        return 0;
    }
    return 1;
}

/* Frame teardown: stop the channel, halt SPI0, clear both FIFOs and the SR
 * flags, then unhalt so TFUF/RFOF flags do not stay latched across frames. */
static void spi_clean(void)
{
    DMA->DMA_CINT = WS_DMA_CHANNEL;
    DMA->DMA_CERQ = WS_DMA_CHANNEL;
    SPI0->SPI0_MCR |= 1u;                            /* HALT */
    *(volatile uint16_t *)(SPI0_BASE + 0x36u) = 0;   /* PUSHR: clear CONT */
    SPI0->SPI0_RSER &= ~0x03000000u;                 /* TFFF_DIRS | TFFF_RE */
    SPI0->SPI0_MCR |= 0xC00u;                        /* CLR_RXF | CLR_TXF */
    SPI0->SPI0_SR = 0xDA0A0000u;                     /* clear TCF/TFUF/RFOF/RFDF */
    SPI0->SPI0_MCR &= ~1u;                           /* unhalt */
    DMA->DMA_CDNE = WS_DMA_CHANNEL;
    DMA->DMA_CEEI = WS_DMA_CHANNEL;
}

static void finish_frame(void)
{
    drain();                 /* let the last bytes leave the shifter */
    spi_clean();
    started = 0;
    dma_done = 0;
    frame_start_ms = 0u;
}

static void begin_frame(void)
{
    spi_clean();             /* clear a stale FIFO/flag state first */
    DMA->DMA_CERQ = WS_DMA_CHANNEL;
    DMA->DMA_CDNE = WS_DMA_CHANNEL;
    DMA->DMA_CINT = WS_DMA_CHANNEL;

    DMA->DMA_TCD2_SADDR = (uint32_t)(uintptr_t)txbuf;
    DMA->DMA_TCD2_SOFF = 1;
    DMA->DMA_TCD2_ATTR = 0;               /* 8-bit source, 8-bit dest */
    DMA->DMA_TCD2_NBYTES_MLNO = 1;
    DMA->DMA_TCD2_SLAST = 0;
    DMA->DMA_TCD2_DADDR = SPI0_BASE + 0x34u;  /* PUSHR */
    DMA->DMA_TCD2_DOFF = 0;
    DMA->DMA_TCD2_CITER_ELINKNO = WS_BYTES;
    DMA->DMA_TCD2_DLASTSGA = 0;
    DMA->DMA_TCD2_CSR = 0x0002u;          /* INTMAJOR; ERQ is manual */
    DMA->DMA_TCD2_BITER_ELINKNO = WS_BYTES;

    __asm volatile ("dsb" ::: "memory");

    /* Latch CONT=1 once while halted, then let the DMA fill the data half. */
    SPI0->SPI0_MCR |= 1u;                 /* HALT */
    *(volatile uint16_t *)(SPI0_BASE + 0x36u) = 0x8000u;
    SPI0->SPI0_RSER |= 0x03000000u;       /* TFFF_DIRS | TFFF_RE */
    SPI0->SPI0_MCR &= ~1u;                /* unhalt */
    dma_done = 0;
    frame_start_ms = hal_millis();
    started = 1;
    DMA->DMA_SERQ = WS_DMA_CHANNEL;
}

void hal_ws2812_init(void)
{
    SIM->SIM_SCGC6 |= SIM_SIM_SCGC6_SPI0_MASK;
    SIM->SIM_SCGC6 |= SIM_SIM_SCGC6_DMAMUX_MASK;
    SIM->SIM_SCGC7 |= 0x00000002u;        /* eDMA clock, as hal_audio does */

    PORTA->PORTA_PCR15 = 0x00000200u;
    PORTA->PORTA_PCR16 = 0x00000200u;
    PORTA->PORTA_PCR17 = 0x00000200u;
    SPI0->SPI0_MCR = 0x80010001u;          /* MSTR | PCSIS0 | HALT */
    SPI0->SPI0_CTAR0 = 0x38FC0002u;
    *(volatile uint16_t *)(SPI0_BASE + 0x36u) = 0x8000u;  /* CONT=1 */
    SPI0->SPI0_MCR = 0x80010000u;          /* unhalt */

    DMAMUX->DMAMUX_CHCFG2 = 0;
    DMAMUX->DMAMUX_CHCFG2 = WS_DMAMUX_SPI0_TX;
    DMA->DMA_CR = 0x482u;        /* EDBG | EMLM | GRP1PRI */
    DMA->DMA_CEEI = WS_DMA_CHANNEL;
    DMA->DMA_CERQ = WS_DMA_CHANNEL;
    DMA->DMA_CDNE = WS_DMA_CHANNEL;
    DMA->DMA_CINT = WS_DMA_CHANNEL;

    WS_VECTOR[WS_IRQ_INDEX] = (uint32_t)ws_dma_irq;
    NVIC->NVICIP2 = 0x40;
    NVIC->NVICISER0 = 1u << 2;          /* IRQ2: eDMA channel 2 */

    started = 0;
    dma_done = 0;
    frame_start_ms = 0u;
}

void hal_ws2812_marker(uint8_t g, uint8_t r, uint8_t b)
{
    if (hal_ws2812_busy()) return;
    if (started) finish_frame();
    uint8_t *p = txbuf;
    p = expand(p, g, r, b);
    for (int i = 1; i < LEDS; i++) p = expand(p, 0, 0, 0);
    begin_frame();
}

void hal_ws2812_fill(uint8_t g, uint8_t r, uint8_t b)
{
    if (hal_ws2812_busy()) return;
    if (started) finish_frame();
    uint8_t *p = txbuf;
    for (int i = 0; i < LEDS; i++) p = expand(p, g, r, b);
    begin_frame();
}

void hal_ws2812_frame(const uint8_t *rgb, int n)
{
    if (rgb == NULL || n <= 0) return;
    if (n > LEDS) n = LEDS;
    if (hal_ws2812_busy()) return;
    if (started) finish_frame();
    uint8_t *p = txbuf;
    for (int i = 0; i < n; i++) {
        p = expand(p, rgb[i * 3 + 1], rgb[i * 3 + 0], rgb[i * 3 + 2]);
    }
    for (int i = n; i < LEDS; i++) p = expand(p, 0, 0, 0);
    begin_frame();
}
