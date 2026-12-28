/* SPDX-License-Identifier: MIT */
/* libplay: hal_audio -- I2S0 + eDMA + SGTL5000 audio output.
 * Rules: 44.1 kHz, signed 16-bit stereo, 128-frame blocks, DMA1/IRQ1;
 *        fill the 512-byte half the DMA is not reading; set SGTL5000
 *        playback route CHIP_SSS_CTRL=0x0050 (DAC_SEL=1, DAP_SEL=1, no
 *        DAC_LRSWAP) after init.
 * Public API: hal_audio_start(), hal_audio_amp(), hal_audio_load(),
 *             hal_audio_path(), hal_audio_output_*()
 *
 *   - Interleaves two 16-bit samples per 32-bit word into L0,R0,L1,R1 and
 *     fills a 512-byte (128-frame) half per interrupt.
 *   - The inactive half is chosen from the DMA source pointer, not a toggle.
 *
 * The SGTL5000 power-up sequence and the I2S0 transmitter/receiver settings
 * follow the Teensy Audio Library (control_sgtl5000.cpp, output_i2s.cpp;
 * https://github.com/PaulStoffregen/Audio), which is distributed under the
 * following licence:
 *
 *   Audio Library for Teensy 3.X
 *   Copyright (c) 2014, Paul Stoffregen, paul@pjrc.com
 *
 *   Development of this audio library was funded by PJRC.COM, LLC by sales of
 *   Teensy and Audio Adaptor boards.  Please support PJRC's efforts to develop
 *   open source software by purchasing Teensy or other PJRC products.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice, development funding notice, and this permission
 *   notice shall be included in all copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 *   THE SOFTWARE.
 */
#include "play_hal.h"
#include "audio_out_core.h"
#include "mk66_regs.h"
#include "hal_i2c.h"
#include <string.h>

#define DMA_CHANNEL       1u
#define DMA_IRQ           1u              /* IRQ1 = DMA channel 1              */
#define BUFFER_BYTES      1024u           /* two 512-byte halves, 16-bit L/R */
#define DMAMUX_SRC_I2S0_TX 0x8Du

#define SGTL5000_BUS      0u              /* I2C0, PD8/PD9                   */
#define SGTL5000_ADDR     0x0Au

#define DEMCR             (*(volatile uint32_t *)0xE000EDFCu)
#define DWT_CTRL          (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT        (*(volatile uint32_t *)0xE0001004u)
#define DEMCR_TRCENA      (1u << 24)
#define DWT_CTRL_CYCCNTENA (1u << 0)

static int16_t audio_buf[BUFFER_BYTES / sizeof(int16_t)]
    __attribute__((aligned(32)));

volatile uint32_t hal_audio_buffer_addr = (uint32_t)audio_buf;

volatile uint32_t hal_audio_irq_count;
volatile uint32_t hal_audio_cb_count;
volatile uint32_t hal_audio_underruns;
#ifndef HAL_AUDIO_NO_CYCLE_STATS
volatile uint32_t hal_audio_cb_cycles_last;
volatile uint32_t hal_audio_cb_cycles_max;
volatile uint32_t hal_audio_cb_cycles_min;
volatile uint32_t hal_audio_cb_cycles_sum;
volatile uint32_t hal_audio_convert_cycles_last;
volatile uint32_t hal_audio_convert_cycles_max;
volatile uint32_t hal_audio_convert_cycles_min;
volatile uint32_t hal_audio_convert_cycles_sum;
volatile uint32_t hal_audio_isr_cycles_last;
volatile uint32_t hal_audio_isr_cycles_max;
volatile uint32_t hal_audio_isr_cycles_min;
volatile uint32_t hal_audio_isr_cycles_sum;
#endif
volatile uint32_t hal_audio_codec_id;
volatile uint32_t hal_audio_codec_rc;

#define I2S0_TCSR_W1C_MASK (I2S0_I2S0_TCSR_FEF_MASK | \
                            I2S0_I2S0_TCSR_SEF_MASK | \
                            I2S0_I2S0_TCSR_WSF_MASK)

static inline int32_t ssat16(int32_t x)
{
#if defined(__arm__) || defined(__thumb__)
    int32_t out;
    __asm__("ssat %0, #16, %1" : "=r"(out) : "r"(x));
    return out;
#else
    if (x > 32767) return 32767;
    if (x < -32768) return -32768;
    return x;
#endif
}

/* eDMA transfer control descriptor (MK66F18 32-byte hardware TCD layout). */
typedef struct {
    volatile uint32_t sar;        /* +0x00 source address                    */
    volatile uint32_t attr;       /* +0x04 SOFF (16) / ATTR (16)             */
    volatile uint32_t nbytes;     /* +0x08 NBYTES                            */
    volatile int32_t  slast;      /* +0x0c SLAST                             */
    volatile uint32_t daddr;      /* +0x10 destination                       */
    volatile uint16_t doff;       /* +0x14                                   */
    volatile uint16_t citer;      /* +0x16                                   */
    volatile uint32_t dlast_sga;  /* +0x18                                   */
    volatile uint16_t csr;        /* +0x1c                                   */
    volatile uint16_t biter;      /* +0x1e                                   */
} tcd_t;

#define DMA_TCD_BASE  0x40009000u
#define TCD           ((tcd_t *)(DMA_TCD_BASE + DMA_CHANNEL * 32u))

static hal_audio_cb callback;

/* Click-free output gain: the codec HP/line volumes stay at fixed nominal
 * values; this q15 gain is ramped in the DMA ISR. */
static volatile uint32_t out_gain_q15;
static volatile uint32_t out_target_q15;
static volatile uint32_t out_step_q15;
static volatile float out_last_db;
static volatile uint8_t out_muted;

static inline void pin_alt4(volatile uint32_t *pcr) { *pcr = 0x400; }

static void audio_delay_ms(int ms)
{
    for (volatile int i = 0; i < ms * 18000; i++) { }
}

/* PA5 is the audio amp enable: drive low before SGTL5000 codec init and
 * high after.  PE28 is panel init, not audio. */
void hal_audio_amp(int on)
{
    SIM->SIM_SCGC5 |= SIM_SIM_SCGC5_PORTA_MASK;
    PORTA->PORTA_PCR5 = 0x00000100u;      /* GPIO */
    GPIOA->GPIOA_PDDR |= (1u << 5);
    if (on)
        GPIOA->GPIOA_PSOR = (1u << 5);
    else
        GPIOA->GPIOA_PCOR = (1u << 5);
}

static void codec_fail(uint32_t code)
{
    if (hal_audio_codec_rc == 0)
        hal_audio_codec_rc = code;
}

static int codec_w(uint16_t reg, uint16_t val)
{
    int rc = hal_i2c_write_reg16(SGTL5000_BUS, SGTL5000_ADDR, reg, val);
    if (rc != 0) codec_fail(0x10000u | reg);
    return rc;
}

static int codec_r(uint16_t reg, uint16_t *val)
{
    int rc = hal_i2c_read_reg16(SGTL5000_BUS, SGTL5000_ADDR, reg, val);
    if (rc != 0) codec_fail(0x20000u | reg);
    return rc;
}

/* SGTL5000 codec initialization sequence. */
static void codec_init(void)
{
    uint16_t v;
    hal_audio_codec_id = 0;
    hal_audio_codec_rc = 0;

    (void)codec_r(0x0000, &v);            /* CHIP_ID, diagnostic only */
    if (hal_audio_codec_rc == 0) hal_audio_codec_id = v;

    if (codec_w(0x0030, 0x4060) != 0) return;
    if (codec_w(0x0026, 0x006C) != 0) return;
    if (codec_w(0x0028, 0x01F3) != 0) return;
    if (codec_w(0x002C, 0x0F22) != 0) return;
    if (codec_w(0x003C, 0x4446) != 0) return;
    if (codec_w(0x0024, 0x0137) != 0) return;
    if (codec_w(0x0030, 0x40FF) != 0) return;
    if (codec_w(0x0002, 0x0073) != 0) return;
    audio_delay_ms(400);
    if (codec_w(0x002E, 0x1D1D) != 0) return;
    if (codec_w(0x0004, 0x0004) != 0) return;
    /* CHIP_I2S_CTRL must match the 64*Fs SCLK that I2S0 drives; the old
     * 0x0130 (32*Fs) dropped the right channel. */
    if (codec_w(0x0006, audio_out_sgtl_i2s_ctrl(
            audio_out_i2s_sclk_per_frame(AUDIO_I2S0_TCR4,
                                         AUDIO_I2S0_TCR5))) != 0) return;
    if (codec_w(0x000E, 0x0000) != 0) return;
    if (codec_w(0x0010, 0x3C3C) != 0) return;
    if (codec_w(0x0022, 0x7F7F) != 0) return;
    if (codec_w(0x0024, 0x0036) != 0) return;
    if (codec_w(0x0022, 0x1818) != 0) return;
    if (codec_w(0x0024, 0x0036 & ~0x10u) != 0) return;

    if (codec_r(0x000A, &v) != 0) return;
    if (codec_w(0x000A, (v & ~0xC0u) | 0x40u) != 0) return;
    if (codec_r(0x000A, &v) != 0) return;
    if (codec_w(0x000A, v & ~0x30u) != 0) return;

    if (codec_r(0x0100, &v) != 0) return;
    if (codec_w(0x0100, v | 1u) != 0) return;
    if (codec_r(0x0104, &v) != 0) return;
    if (codec_w(0x0104, v | 1u) != 0) return;
    if (codec_r(0x0108, &v) != 0) return;
    if (codec_w(0x0108, v | 3u) != 0) return;

    /* Set datasheet defaults so the DAP path is usable, then route the DAC to
     * the I2S stream.  The boot value 0x1040 has DAC_SEL=0 (ADC), which is
     * the record/monitor path, not playback. */
    (void)codec_w(0x0116, 0x002F);
    (void)codec_w(0x0118, 0x002F);
    (void)codec_w(0x011A, 0x002F);
    (void)codec_w(0x011C, 0x002F);
    (void)codec_w(0x011E, 0x002F);
    (void)codec_w(0x0120, 0x8000);   /* DAP main channel, 0 dB */
    (void)codec_w(0x0122, 0x0000);
    (void)codec_w(0x0104, 0x0040);
    (void)codec_w(0x0106, 0x051F);
    (void)codec_w(0x0108, 0x0003);
    (void)codec_w(0x010A, 0x0040);
    (void)codec_w(0x0124, 0x5100);
    (void)codec_w(0x0126, 0x1473);
    (void)codec_w(0x0128, 0x0028);
    (void)codec_w(0x012A, 0x0050);
    (void)codec_w(0x0100, 0x0001);   /* DAP enable */
    /* DAC_SEL=I2S, DAP_SEL=I2S.  DAC_LRSWAP (0x1000) must stay clear:
     * with it set the board loses the right channel (pan right = silent,
     * the left channel plays in both ears; owner A/B 2026-12-02). */
    hal_audio_path(AUDIO_SGTL_SSS_PLAYBACK);
}

/* CHIP_SSS_CTRL routing: 0x0050 = I2S direct to DAC, 0x0070 = I2S through
 * the DAP to the DAC, 0x0040 = DAC fed from ADC.  Bit 12 (DAC_LRSWAP) is
 * kept clear; see codec_init(). */
void hal_audio_path(uint16_t sss)
{
    (void)codec_w(0x000A, sss);
}

/* Enable the free-running cycle counter (normally already on from
 * hal_clock_init()).  Never reset it: hal_deadline_t and hal_micros() rely on
 * it running continuously. */
static void dwt_init(void)
{
    DEMCR |= DEMCR_TRCENA;
    DWT_CTRL |= DWT_CTRL_CYCCNTENA;
}

static inline void gain_ramp_update(uint32_t target)
{
#if defined(__arm__) || defined(__thumb__)
    uint32_t pm;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
#endif
    out_target_q15 = target;
    out_step_q15 = audio_out_ramp_step(out_gain_q15, target,
                                       AUDIO_OUT_RAMP_FRAMES);
#if defined(__arm__) || defined(__thumb__)
    __asm volatile("msr primask, %0" :: "r"(pm) : "memory");
#endif
}

void hal_audio_output_set_db(float db)
{
    if (db < AUDIO_OUT_DB_MIN) db = AUDIO_OUT_DB_MIN;
    if (db > AUDIO_OUT_DB_MAX) db = AUDIO_OUT_DB_MAX;
    out_last_db = db;
    if (out_muted)
        return;
    gain_ramp_update(audio_out_db_to_q15(db));
}

void hal_audio_output_mute(int mute)
{
    out_muted = mute ? 1u : 0u;
    gain_ramp_update(mute ? 0u : audio_out_db_to_q15(out_last_db));
}

void hal_audio_output_select(uint32_t mask)
{
    uint16_t ana = 0;
    if (codec_r(0x0024, &ana) != 0)
        return;
    ana = audio_out_ana_ctrl(ana, mask);
    (void)codec_w(0x0024, ana);
}

uint32_t hal_audio_output_gain_q15(void)
{
    return out_gain_q15;
}

float hal_audio_output_db(void)
{
    return out_last_db;
}

void hal_audio_reset_stats(void)
{
#ifndef HAL_AUDIO_NO_CYCLE_STATS
    hal_audio_cb_cycles_min = 0xFFFFFFFFu;
    hal_audio_cb_cycles_max = 0;
    hal_audio_cb_cycles_sum = 0;
    hal_audio_convert_cycles_min = 0xFFFFFFFFu;
    hal_audio_convert_cycles_max = 0;
    hal_audio_convert_cycles_sum = 0;
    hal_audio_isr_cycles_min = 0xFFFFFFFFu;
    hal_audio_isr_cycles_max = 0;
    hal_audio_isr_cycles_sum = 0;
#endif
}

void hal_audio_start(hal_audio_cb cb)
{
    callback = cb;
    hal_audio_buffer_addr = (uint32_t)audio_buf;
    hal_audio_reset_stats();

    hal_audio_amp(0);

    SIM->SIM_SCGC6 |= SIM_SIM_SCGC6_I2S_MASK;
    SIM->SIM_SCGC7 |= 0x00000002;

    I2S0->I2S0_MCR = 0x40000000;
    for (int i = 0; i < 200000 && (I2S0->I2S0_MCR & 0x80000000); i++) { }
    I2S0->I2S0_MDR = 0x0000F0FE;

    I2S0->I2S0_TMR = 0;
    I2S0->I2S0_TCR1 = 0x00000001;
    I2S0->I2S0_TCR2 = 0x07000001;
    I2S0->I2S0_TCR3 = 0x00010000;
    I2S0->I2S0_TCR4 = AUDIO_I2S0_TCR4;
    I2S0->I2S0_TCR5 = AUDIO_I2S0_TCR5;

    I2S0->I2S0_RMR  = 0;
    I2S0->I2S0_RCR1 = 0x00000001;
    I2S0->I2S0_RCR2 = 0x47000001;
    I2S0->I2S0_RCR3 = 0x00010000;
    I2S0->I2S0_RCR4 = 0x00011F1B;
    I2S0->I2S0_RCR5 = 0x1F1F1F00;

    pin_alt4(&PORTE->PORTE_PCR6);
    pin_alt4(&PORTE->PORTE_PCR10);
    pin_alt4(&PORTE->PORTE_PCR11);
    pin_alt4(&PORTE->PORTE_PCR12);

    volatile uint8_t *chcfg = (volatile uint8_t *)DMAMUX_BASE + DMA_CHANNEL;
    *chcfg = 0;
    *chcfg = DMAMUX_SRC_I2S0_TX;

    TCD->sar       = (uint32_t)audio_buf;
    TCD->attr      = 0x01010002;          /* 16-bit transfers, SOFF 2        */
    TCD->nbytes    = 2;                   /* one 16-bit sample per minor     */
    TCD->slast     = -(int32_t)BUFFER_BYTES;
    TCD->daddr     = I2S0_BASE + 0x22;
    TCD->doff      = 0;
    TCD->citer     = BUFFER_BYTES / 2;
    TCD->dlast_sga = 0;
    TCD->csr       = 6;                   /* INTMAJOR | INTHALF              */
    TCD->biter     = BUFFER_BYTES / 2;

    DMA->DMA_CEEI  = DMA_CHANNEL;
    DMA->DMA_CERR  = DMA_CHANNEL;
    DMA->DMA_ERQ  |= (1u << DMA_CHANNEL);
    DMA->DMA_SERQ  = DMA_CHANNEL;

    memset(audio_buf, 0, sizeof(audio_buf));

    ((volatile uint8_t *)0xE000E400)[DMA_IRQ] = 0xD0;
    ((volatile uint32_t *)0xE000E100)[DMA_IRQ >> 5] =
        (1u << (DMA_IRQ & 31));

    I2S0->I2S0_TCSR = 0x01000000;
    I2S0->I2S0_TCSR = 0x90000001;

    codec_init();
    out_gain_q15 = 0;
    out_target_q15 = 0;
    out_step_q15 = 0;
    out_last_db = 0.0f;
    out_muted = 0;
    hal_audio_amp(1);
    out_target_q15 = 32768u;
    out_step_q15 = audio_out_ramp_step(0, 32768u, AUDIO_OUT_RAMP_FRAMES);
    dwt_init();
}

#ifndef HAL_AUDIO_NO_CYCLE_STATS
static uint32_t audio_block_cycles(void)
{
    return (uint32_t)(((uint64_t)HAL_BLOCK_FRAMES * 180000000ull) /
                      HAL_SAMPLE_RATE);
}

uint32_t hal_audio_load(void)
{
    uint32_t block_cycles = audio_block_cycles();
    if (block_cycles == 0) return 0;
    return (hal_audio_cb_cycles_max * 10000u) / block_cycles;
}

uint32_t hal_audio_load_avg(void)
{
    uint32_t block_cycles = audio_block_cycles();
    if (block_cycles == 0 || hal_audio_cb_count == 0) return 0;
    return (hal_audio_cb_cycles_sum / hal_audio_cb_count) * 10000u /
           block_cycles;
}

uint32_t hal_audio_load_min(void)
{
    uint32_t block_cycles = audio_block_cycles();
    if (block_cycles == 0 || hal_audio_cb_cycles_min == 0xFFFFFFFFu) return 0;
    return (hal_audio_cb_cycles_min * 10000u) / block_cycles;
}
#endif

/* Fill the 512-byte half that the DMA is NOT reading: sample TCD->sar at
 * ISR entry (before callback() can overrun into the next half-buffer), then
 * detect CPU deadline overruns if DMA_INT re-asserted during this block. */
void hal_dma0_handler(void)
{
    uint32_t irq_t0 = HAL_DWT_CYCCNT;
    static float l[HAL_BLOCK_FRAMES], r[HAL_BLOCK_FRAMES];
    if (DMA->DMA_INT & (1u << DMA_CHANNEL)) {
        DMA->DMA_CINT = DMA_CHANNEL;
        hal_audio_irq_count++;

        int underrun = 0;
        uint32_t tcsr = I2S0->I2S0_TCSR;
        /* FWF (bit 17) is read-only normal FIFO watermark status, not an error.
         * Clear only FEF without disturbing SEF/WSF W1C bits. */
        if (tcsr & I2S0_I2S0_TCSR_FEF_MASK) {
            underrun = 1;
            hal_audio_underruns++;
            I2S0->I2S0_TCSR = (tcsr & ~I2S0_TCSR_W1C_MASK) |
                              I2S0_I2S0_TCSR_FEF_MASK;
        }

        /* Sample DMA source address BEFORE callback() so a >2.9 ms overrun
         * still writes the half DMA just finished rather than clobbering the
         * next block's half. */
        uint32_t src = TCD->sar;
        uint32_t mid = (uint32_t)audio_buf + BUFFER_BYTES / 2u;
        int16_t *dst = (src < mid)
            ? (int16_t *)mid
            : (int16_t *)audio_buf;

#ifndef HAL_AUDIO_NO_CYCLE_STATS
        uint32_t isr0 = DWT_CYCCNT;
#endif
        if (callback) {
#ifndef HAL_AUDIO_NO_CYCLE_STATS
            uint32_t t0 = DWT_CYCCNT;
#endif
            callback(l, r, HAL_BLOCK_FRAMES);
#ifndef HAL_AUDIO_NO_CYCLE_STATS
            uint32_t dt = DWT_CYCCNT - t0;
            hal_audio_cb_cycles_last = dt;
            hal_audio_cb_cycles_sum += dt;
            if (dt > hal_audio_cb_cycles_max) hal_audio_cb_cycles_max = dt;
            if (dt < hal_audio_cb_cycles_min) hal_audio_cb_cycles_min = dt;
#endif
            hal_audio_cb_count++;

#ifndef HAL_AUDIO_NO_CYCLE_STATS
            uint32_t c0 = DWT_CYCCNT;
#endif
            uint32_t g = out_gain_q15;
            uint32_t gtarget = out_target_q15;
            if (g == gtarget) {
                float gscale = 32767.0f * ((float)g / 32768.0f);
                for (size_t i = 0; i < HAL_BLOCK_FRAMES; i++) {
                    int32_t a = ssat16((int32_t)(l[i] * gscale));
                    int32_t b = ssat16((int32_t)(r[i] * gscale));
                    uint32_t packed = ((uint32_t)(uint16_t)b << 16) |
                                      (uint16_t)a;
                    memcpy(&dst[i * 2], &packed, sizeof packed);
                }
            } else {
                uint32_t gstep = out_step_q15;
                float gscale = 32767.0f * ((float)g / 32768.0f);
                for (size_t i = 0; i < HAL_BLOCK_FRAMES; i++) {
                    int32_t a = ssat16((int32_t)(l[i] * gscale));
                    int32_t b = ssat16((int32_t)(r[i] * gscale));
                    uint32_t packed = ((uint32_t)(uint16_t)b << 16) |
                                      (uint16_t)a;
                    memcpy(&dst[i * 2], &packed, sizeof packed);
                    g = audio_out_ramp_next(g, gtarget, gstep);
                    gscale = 32767.0f * ((float)g / 32768.0f);
                }
                out_gain_q15 = g;
            }
#ifndef HAL_AUDIO_NO_CYCLE_STATS
            uint32_t cdt = DWT_CYCCNT - c0;
            hal_audio_convert_cycles_last = cdt;
            hal_audio_convert_cycles_sum += cdt;
            if (cdt > hal_audio_convert_cycles_max)
                hal_audio_convert_cycles_max = cdt;
            if (cdt < hal_audio_convert_cycles_min)
                hal_audio_convert_cycles_min = cdt;
#endif
        }
        /* Detect a CPU deadline overrun: DMA wrapped and re-asserted DMA_INT
         * before this ISR finished.  Leave DMA_INT pending for immediate
         * re-entry on the opposite half-buffer. */
        if (!underrun && (DMA->DMA_INT & (1u << DMA_CHANNEL)))
            hal_audio_underruns++;
#ifndef HAL_AUDIO_NO_CYCLE_STATS
        uint32_t idt = DWT_CYCCNT - isr0;
        hal_audio_isr_cycles_last = idt;
        hal_audio_isr_cycles_sum += idt;
        if (idt > hal_audio_isr_cycles_max) hal_audio_isr_cycles_max = idt;
        if (idt < hal_audio_isr_cycles_min) hal_audio_isr_cycles_min = idt;
#endif
    }
    hal_irq_cost_add(HAL_IRQ_DMA_AUDIO, HAL_DWT_CYCCNT - irq_t0);
}
