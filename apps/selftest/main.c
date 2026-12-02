/* SPDX-License-Identifier: MIT */
/* selftest -- run every libplay module and report PASS / FAIL / SKIP.
 *
 * Modules 0..3 publish two words each in hal_debug_sd[0..7]; modules 4..7 in
 * hal_debug_video[0..7]; modules 8..11 in hal_debug_input[0..7]; module 12 in
 * video[8..9]; module 13 (audio) in hal_debug_extra[0..1], bytes 128..135 of
 * the 0x42 reply.  tools/selftest_read.py decodes all fourteen.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "mk66_regs.h"
#include "hal_i2c.h"
#include "hal_keypad.h"
#include "hal_buttons_mux.h"
#include "hal_knobs.h"
#include "hal_knobs15.h"
#include "hal_encoder.h"
#include "hal_leds.h"
#include "hal_touch.h"
#include "fat32.h"
#include "midi_port.h"
#include "hal_midi_uart.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define MODULES 14
#define ST_RUN   3
#define ST_PASS  0
#define ST_FAIL  1
#define ST_SKIP  2

static const char *names[MODULES] = {
    "clock", "sdram", "usb", "sd", "display", "i2c", "keypad", "buttons",
    "knobs", "encoder", "leds", "sdwrite", "midi", "audio"
};

static uint32_t result[MODULES];
static uint32_t detail[MODULES];

static const char *status_name(uint32_t st)
{
    switch (st & 0xFFu) {
    case ST_PASS: return "PASS";
    case ST_FAIL: return "FAIL";
    case ST_SKIP: return "SKIP";
    default:      return "RUN";
    }
}

static void publish(void)
{
    for (int i = 0; i < 4; i++) {
        hal_debug_sd[i * 2] = result[i];
        hal_debug_sd[i * 2 + 1] = detail[i];
    }
    for (int i = 4; i < 8; i++) {
        hal_debug_video[(i - 4) * 2] = result[i];
        hal_debug_video[(i - 4) * 2 + 1] = detail[i];
    }
    for (int i = 8; i < 12; i++) {
        hal_debug_input[(i - 8) * 2] = result[i];
        hal_debug_input[(i - 8) * 2 + 1] = detail[i];
    }
    /* The 0x42 reply has two spare video words after modules 4..7, and the
     * extra block after byte 128 for modules 13+. */
    hal_debug_video[8] = result[12];
    hal_debug_video[9] = detail[12];
    hal_debug_extra[0] = result[13];
    hal_debug_extra[1] = detail[13];
    hal_debug_extra[2] = hal_audio_cb_count;
    hal_debug_extra[3] = (hal_audio_codec_id << 16) |
                          (hal_audio_codec_rc & 0xFFFFu);
}

static void render(void)
{
    char text[8][40];
    const char *lines[8];
    int n = 0;
    for (int i = 0; i < MODULES; i += 2) {
        if (i + 1 < MODULES)
            snprintf(text[n], sizeof text[n], "%-7s %-4s  %-7s %s",
                     names[i], status_name(result[i]),
                     names[i + 1], status_name(result[i + 1]));
        else
            snprintf(text[n], sizeof text[n], "%-7s %s",
                     names[i], status_name(result[i]));
        lines[n] = text[n];
        n++;
    }
    hal_display_lines(lines, n);
    /* hal_display_lines writes hal_debug_video[6] for its REG_ID probe;
     * restore the selftest result block after every page. */
    publish();
}

static void set_result(int module, int status, int code, uint32_t value)
{
    result[module] = ((uint32_t)(status & 0xFF)) |
                     ((uint32_t)(code & 0xFF) << 8) |
                     ((uint32_t)(module & 0xFF) << 16);
    detail[module] = value;
}

/* A dedicated prompt page.  The result table is restored by publish(). */
static void render_prompt(const char *line1, const char *line2, int seconds)
{
    char a[40], b[40], c[40];
    snprintf(a, sizeof a, "SELFTEST");
    snprintf(b, sizeof b, "%s", line1 ? line1 : "");
    snprintf(c, sizeof c, "%s  %ds", line2 ? line2 : "", seconds);
    const char *lines[3] = { a, b, c };
    hal_display_lines(lines, 3);
    publish();
}

static void test_clock(void)
{
    uint32_t clkdiv = SIM->SIM_CLKDIV1;
    uint32_t sopt2 = SIM->SIM_SOPT2;
    uint8_t c5 = MCG->MCG_C5;
    uint8_t c6 = MCG->MCG_C6;
    int code = 0;
    if (clkdiv != 0x01160000u) code |= 1;
    if (sopt2 != 0x02071300u)  code |= 2;
    if (c5 != 0x01u)           code |= 4;
    if (c6 != 0x5Du)           code |= 8;
    set_result(0, code ? ST_FAIL : ST_PASS, code, sopt2);
}

static void test_sdram(void)
{
    volatile uint32_t *p = (volatile uint32_t *)0x70000000u;
    uint32_t bad = 0;
    int ok = 1;

    for (int bit = 0; bit < 32 && ok; bit++) {
        uint32_t v = 1u << bit;
        p[0] = v;
        if (p[0] != v) { ok = 0; bad = 0; }
    }
    for (int bit = 0; bit < 20 && ok; bit++) {
        uint32_t off = 1u << bit;
        p[off / 4] = off;
        if (p[off / 4] != off) { ok = 0; bad = off; }
    }
    for (uint32_t off = 0; off < 0x100000u && ok; off += 4) {
        p[off / 4] = off ^ 0xA5A5A5A5u;
    }
    for (uint32_t off = 0; off < 0x100000u && ok; off += 4) {
        if (p[off / 4] != (off ^ 0xA5A5A5A5u)) { ok = 0; bad = off; }
    }
    set_result(1, ok ? ST_PASS : ST_FAIL, ok ? 0 : 2, bad);
}

static void test_usb(void)
{
    uint32_t start = hal_millis();
    while (!hal_usb_configured() && (hal_millis() - start) < 2000u) {
        hal_usb_poll();
    }
    set_result(2, hal_usb_configured() ? ST_PASS : ST_FAIL,
               hal_usb_configured() ? 0 : 1, hal_build_id);
}

/* SD: initialise the card and read block 0, which carries the 0x55AA boot
 * signature on any MBR or FAT-formatted card.  Read-only; the filesystem
 * and write path are module 11 (sdwrite).  An unformatted card is SKIP. */
static void test_sd(void)
{
    static uint8_t block[512];

    if (hal_sd_init() != 0) {
        set_result(3, ST_FAIL, 1, 0);
        return;
    }
    if (hal_sd_read_block(0, block) != 0) {
        set_result(3, ST_FAIL, 2, 0);
        return;
    }
    uint32_t sig = (uint32_t)block[510] | ((uint32_t)block[511] << 8);
    if (sig != 0xAA55u) {
        set_result(3, ST_SKIP, 3, sig);        /* no boot signature */
        return;
    }
    set_result(3, ST_PASS, 0, sig);
}

static void test_display(void)
{
    uint32_t id = hal_eve_read_reg(0x302000u);
    uint32_t pclk = hal_eve_read_reg(0x302070u);
    uint32_t sw = hal_eve_read_reg(0x302064u);
    int ok = ((id & 0xFFu) == 0x7Cu) &&
             ((pclk & 0xFFu) == 9u) &&
             ((sw & 0xFFu) == 2u);
    if (ok) hal_video_display_test();
    set_result(4, ok ? ST_PASS : ST_FAIL, ok ? 0 : 1,
               (id & 0xFFu) | ((pclk & 0xFFu) << 8) | ((sw & 0xFFu) << 16));
}

static void test_i2c(void)
{
    uint8_t cfg0 = 0, cfg1 = 0;
    int rc0 = hal_i2c_write_reg(0, 0x34, 0x01, 0xB9);
    if (rc0 == 0) rc0 = hal_i2c_read_reg(0, 0x34, 0x01, &cfg0);
    int rc1 = hal_i2c_write_reg(2, 0x34, 0x01, 0xB9);
    if (rc1 == 0) rc1 = hal_i2c_read_reg(2, 0x34, 0x01, &cfg1);
    int ok = (rc0 == 0 && rc1 == 0 && cfg0 == 0xB9 && cfg1 == 0xB9);
    set_result(5, ok ? ST_PASS : ST_FAIL, ok ? 0 : 1,
               ((uint32_t)cfg0 << 8) | cfg1);
}

static int wait_for_event_prompt(uint32_t type, uint32_t ms,
                                 const char *prompt)
{
    uint32_t start = hal_millis();
    uint32_t last = 0;
    while ((hal_millis() - start) < ms) {
        uint32_t now = hal_millis();
        if (now - last >= 500u) {
            last = now;
            int left = (int)((ms - (now - start) + 999u) / 1000u);
            render_prompt(prompt, "", left);
        }
        hal_usb_poll();
        if (type == HAL_EV_PAD) (void)hal_keypad_poll();
        hal_event ev;
        while (hal_input_poll(&ev)) {
            if (ev.type == type) return 1;
        }
    }
    return 0;
}

static void test_keypad(void)
{
    set_result(6, ST_RUN, 0, 0);
    int seen = wait_for_event_prompt(HAL_EV_PAD, 10000u, "PRESS ANY PAD");
    set_result(6, seen ? ST_PASS : ST_SKIP, seen ? 0 : 1, seen ? 1 : 0);
}

static void test_buttons(void)
{
    set_result(7, ST_RUN, 0, 0);
    int seen = wait_for_event_prompt(HAL_EV_BUTTON, 10000u,
                                     "PRESS A SCREEN KEY OR RIGHT BUTTON");
    set_result(7, seen ? ST_PASS : ST_SKIP, seen ? 0 : 1, seen ? 1 : 0);
}

static void irq_off(void) { __asm volatile("cpsid i" ::: "memory"); }
static void irq_on(void)  { __asm volatile("cpsie i" ::: "memory"); }

/* 15-slot knobs: read every slot once, count plausible values, and try the
 * touch controllers on both buses. */
static void test_knobs(void)
{
    set_result(8, ST_RUN, 0, 0);
    render_prompt("TURN KNOBS 1..15", "", 5);
    uint32_t kstart = hal_millis();
    while ((hal_millis() - kstart) < 5000u) {
        /* The 1 ms tick owns the mux and the 15-slot scan. */
        hal_usb_poll();
    }

    int alive = 0;
    for (int k = 0; k < HAL_KNOBS15; k++) {
        const hal_knob15_t *s = hal_knobs15_get(k);
        if (s != 0 && s->value > 64u && s->value < 4031u) alive++;
    }

    uint16_t touch = 0;
    uint16_t state = 0;
    if (hal_touch_init(0) == 0 && hal_touch_read(0, &state) == 0)
        touch |= hal_touch_knob_mask(state, 0);
    if (hal_touch_init(2) == 0 && hal_touch_read(2, &state) == 0)
        touch |= hal_touch_knob_mask(state, 1);

    set_result(8, alive >= 8 ? ST_PASS : ST_FAIL, alive >= 8 ? 0 : 1,
               (uint32_t)alive | ((uint32_t)touch << 16));
}

/* Encoder: poll for 12 s; the user turns it 10 clicks.  The page shows the
 * live PTA12/PTA13 pin states and quadrature count to verify the pin map,
 * direction, and detent scale. */
static void test_encoder(void)
{
    set_result(9, ST_RUN, 0, 0);
    hal_encoder_init();
    uint32_t start = hal_millis();
    uint32_t last = 0;
    while ((hal_millis() - start) < 12000u) {
        irq_off();
        (void)hal_encoder_poll();
        irq_on();
        uint32_t now = hal_millis();
        if (now - last >= 250u) {
            last = now;
            char l0[40], l1[40], l2[40], l3[40];
            snprintf(l0, sizeof l0, "SELFTEST ENCODER");
            snprintf(l1, sizeof l1, "TURN 10 CLICKS EITHER WAY");
            snprintf(l2, sizeof l2, "PIN A %u B %u",
                     hal_encoder_raw(0), hal_encoder_raw(1));
            snprintf(l3, sizeof l3, "COUNT %d  %ds",
                     hal_encoder_detents(),
                     (int)((12000u - (now - start) + 999u) / 1000u));
            const char *lines[4] = { l0, l1, l2, l3 };
            hal_display_lines(lines, 4);
            publish();
        }
        hal_usb_poll();
    }
    int detents = hal_encoder_detents();
    int abs = detents < 0 ? -detents : detents;
    set_result(9, abs > 0 ? ST_PASS : ST_SKIP, abs > 0 ? 0 : 1,
               ((uint32_t)(detents & 0xffff)) |
               ((uint32_t)hal_encoder_raw(0) << 16) |
               ((uint32_t)hal_encoder_raw(1) << 17));
}

/* LEDs: a visible pattern the user confirms.  Pads are one colour per row;
 * the six buttons are white.  This is a look check, so the module PASSes as
 * soon as the frame is sent. */
static void test_leds(void)
{
    set_result(10, ST_RUN, 0, 0);
    hal_leds_init();
    /* 256 pad LEDs + 64 extra LEDs at full white browns out USB power and
     * resets the board; brightness 8 is visible and safe. */
    hal_leds_brightness(8);
    static const uint8_t row_rgb[10][3] = {
        { 255, 0, 0 }, { 255, 128, 0 }, { 255, 255, 0 }, { 0, 255, 0 },
        { 0, 255, 255 }, { 0, 0, 255 }, { 128, 0, 255 }, { 255, 0, 255 },
        { 255, 255, 255 }, { 128, 128, 128 },
    };
    hal_leds_clear();
    for (int r = 0; r < HAL_LED_PAD_ROWS; r++) {
        for (int c = 0; c < HAL_LED_PAD_COLS; c++) {
            hal_leds_set_pad(r, c, row_rgb[r][0], row_rgb[r][1], row_rgb[r][2]);
        }
    }
    for (int id = 128; id < HAL_LED_KEYPAD; id++)
        hal_leds_set_keypad(id, 255, 255, 255);
    hal_leds_show();
    render_prompt("CHECK LEDS: ONE COLOUR PER ROW", "", 4);

    /* Row walk: the screen says which logical row is lit, so the user can
     * report the physical row.  This is the missing LED chain-order map. */
    for (int r = 0; r < HAL_LED_PAD_ROWS; r++) {
        hal_leds_clear();
        for (int c = 0; c < HAL_LED_PAD_COLS; c++)
            hal_leds_set_pad(r, c, 255, 255, 255);
        hal_leds_show();
        char b[40];
        snprintf(b, sizeof b, "WATCH WHICH PHYSICAL ROW LIGHTS");
        render_prompt("LED ROW WALK", b, 2);
        uint32_t t0 = hal_millis();
        while ((hal_millis() - t0) < 1500u) hal_usb_poll();
    }
    render_prompt("EXTRA KEYPAD IDS 128..159", "ARE WHITE", 3);
    uint32_t te = hal_millis();
    while ((hal_millis() - te) < 3000u) hal_usb_poll();
    hal_leds_clear();
    hal_leds_show();
    set_result(10, ST_PASS, 0, 0xA5A5u);
}

/* USB-MIDI enumerated, plus the DIN loopback when the TRS cable is fitted. */
static void test_midi(void)
{
    set_result(12, ST_RUN, 0, 0);
    hal_midi_uart_init();
    int usb = hal_usb_configured() ? 1 : 0;

    midi_msg_t m;
    while (midi_poll(MIDI_PORT_DIN, &m)) { }   /* drain stale input */
    midi_msg_t note;
    memset(&note, 0, sizeof note);
    note.type = MIDI_MSG_NOTE_ON;
    note.channel = 0;
    note.data1 = 60;
    note.data2 = 100;
    (void)midi_send(MIDI_PORT_DIN, &note);

    int din = 0;
    uint32_t start = hal_millis();
    while ((hal_millis() - start) < 300u && !din) {
        while (midi_poll(MIDI_PORT_DIN, &m)) {
            if (m.type == MIDI_MSG_NOTE_ON && m.data1 == 60) din = 1;
        }
        hal_usb_poll();
    }
    note.type = MIDI_MSG_NOTE_OFF;
    note.data2 = 0;
    (void)midi_send(MIDI_PORT_DIN, &note);

    if (!usb) {
        set_result(12, ST_FAIL, 1, 0);
        return;
    }
    set_result(12, ST_PASS, 0, 1u | (din ? 2u : 0u));
}

static int sd_read(void *ctx, uint32_t lba, void *buf)
{
    (void)ctx;
    return hal_sd_read_block(lba, buf);
}

static int sd_write(void *ctx, uint32_t lba, const void *buf)
{
    (void)ctx;
    return hal_sd_write_block(lba, buf);
}

/* SD write: mount the card's FAT32 volume, save a 4 KiB SELFTEST.BIN with the
 * atomic TMP/BAK path, read it back and compare.  No FAT32 volume = SKIP. */
static void test_sdwrite(void)
{
    set_result(11, ST_RUN, 0, 0);
    static uint8_t out[4096], in[4096];
    if (hal_sd_init() != 0) {
        set_result(11, ST_SKIP, 1, 0);
        return;
    }
    fat32_dev_t dev = { .read = sd_read, .write = sd_write };
    fat32_t fs;
    if (fat32_mount(&fs, &dev) != 0) {
        set_result(11, ST_SKIP, 2, 0);
        return;
    }
    for (int i = 0; i < (int)sizeof out; i++)
        out[i] = (uint8_t)(i * 7u + 0x5Au);
    if (fat32_write_file_atomic(&fs, "SELFTEST.BIN", out, sizeof out) != 0) {
        set_result(11, ST_FAIL, 3, 0);
        return;
    }
    uint32_t got = 0;
    if (fat32_read_file(&fs, "SELFTEST.BIN", in, sizeof in, &got) != 0 ||
        got != sizeof out || memcmp(out, in, sizeof out) != 0) {
        set_result(11, ST_FAIL, 4, got);
        return;
    }
    set_result(11, ST_PASS, 0, got);
}


/* Audio: a 440 Hz tone for 0.75 s, then silence, while the counters measure
 * the real driver (or the ALSA shim on the PC).  The amp is turned off again
 * after the measurement; the DMA keeps running on silence. */
#define AUDIO_SINE_SIZE 1024u
#define AUDIO_TONE_HZ   440u

static float audio_sine[AUDIO_SINE_SIZE];
static uint32_t audio_phase;
static uint32_t audio_inc;
static uint32_t audio_tone_left;

static void audio_tone_cb(float *left, float *right, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        float v = 0.0f;
        if (audio_tone_left > 0u) {
            v = 0.6f * audio_sine[(audio_phase >> 22) & (AUDIO_SINE_SIZE - 1u)];
            audio_phase += audio_inc;
            audio_tone_left--;
        }
        left[i] = v;
        right[i] = v;
    }
}

static void audio_pct3(char *out, size_t n, uint32_t block,
                       uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t x = a * 1000u / block;
    uint32_t y = b * 1000u / block;
    uint32_t z = c * 1000u / block;
    snprintf(out, n, "%lu.%lu/%lu.%lu/%lu.%lu%%",
             (unsigned long)(x / 10), (unsigned long)(x % 10),
             (unsigned long)(y / 10), (unsigned long)(y % 10),
             (unsigned long)(z / 10), (unsigned long)(z % 10));
}

static void test_audio(void)
{
    set_result(13, ST_RUN, 0, 0);
    for (uint32_t i = 0; i < AUDIO_SINE_SIZE; i++)
        audio_sine[i] = sinf(2.0f * 3.14159265f * (float)i /
                             (float)AUDIO_SINE_SIZE);
    audio_phase = 0;
    audio_inc = (uint32_t)((double)AUDIO_TONE_HZ * 4294967296.0 /
                           (double)HAL_SAMPLE_RATE);
    audio_tone_left = (uint32_t)HAL_SAMPLE_RATE * 3u / 4u;

    hal_audio_cb_count = 0;
    hal_audio_irq_count = 0;
    hal_audio_underruns = 0;
    hal_audio_cb_cycles_max = 0;

    render_prompt("LISTEN: 440 HZ", "LEFT AND RIGHT", 2);
    hal_audio_start(audio_tone_cb);

    uint32_t start = hal_millis();
    while ((hal_millis() - start) < 1500u)
        hal_usb_poll();

    uint32_t cb = hal_audio_cb_count;
    uint32_t und = hal_audio_underruns;
    uint32_t load = hal_audio_load();
    uint32_t id = hal_audio_codec_id & 0xFFFFu;
    uint32_t rc = hal_audio_codec_rc;
    hal_audio_amp(0);

    uint32_t n = cb ? cb : 1u;
    uint32_t cb_min = hal_audio_cb_cycles_min == 0xFFFFFFFFu
                    ? 0 : hal_audio_cb_cycles_min;
    uint32_t cv_min = hal_audio_convert_cycles_min == 0xFFFFFFFFu
                    ? 0 : hal_audio_convert_cycles_min;
    uint32_t isr_min = hal_audio_isr_cycles_min == 0xFFFFFFFFu
                    ? 0 : hal_audio_isr_cycles_min;
    uint32_t block = (uint32_t)(((uint64_t)HAL_BLOCK_FRAMES * 180000000ull) /
                                HAL_SAMPLE_RATE);
    char a[40], b[40], c[40], h[40];
    snprintf(h, sizeof h, "AUDIO PATH  MIN/AVG/MAX");
    audio_pct3(a, sizeof a, block, cb_min, hal_audio_cb_cycles_sum / n,
               hal_audio_cb_cycles_max);
    audio_pct3(b, sizeof b, block, cv_min, hal_audio_convert_cycles_sum / n,
               hal_audio_convert_cycles_max);
    audio_pct3(c, sizeof c, block, isr_min, hal_audio_isr_cycles_sum / n,
               hal_audio_isr_cycles_max);
    char l1[48], l2[48], l3[48];
    snprintf(l1, sizeof l1, "CB  %s", a);
    snprintf(l2, sizeof l2, "CVT %s", b);
    snprintf(l3, sizeof l3, "ISR %s", c);
    const char *lines[4] = { h, l1, l2, l3 };
    hal_display_lines(lines, 4);
    publish();
    uint32_t stats_ms = hal_millis();
    while ((hal_millis() - stats_ms) < 5000u)
        hal_usb_poll();

    int code = 0;
    if (rc != 0)            code |= 1;   /* codec init failed          */
    if (id != 0xA011u)      code |= 2;   /* SGTL5000 not identified    */
    if (cb < 100u)          code |= 4;   /* DMA/callback not running   */
    if (und != 0)           code |= 8;   /* buffer underrun            */
    if (load >= 2500u)      code |= 16;  /* callback over 25% CPU      */
    set_result(13, code ? ST_FAIL : ST_PASS, code,
               (load << 16) | (und > 0xFFFFu ? 0xFFFFu : und));
}

int main(void)
{
    /* startup hal_init() already did clock/USB/app gates/SDRAM/SysTick. */
    hal_display_init();
    hal_i2c_init();
    hal_keypad_init();
    hal_buttons_mux_init();

    hal_debug_stage = 0x40;                 /* selftest running */
    for (int i = 0; i < MODULES; i++)
        set_result(i, ST_RUN, 0, 0);

    test_clock();
    test_sdram();
    test_usb();
    test_sd();
    test_display();
    test_i2c();
    test_keypad();
    test_buttons();
    test_midi();
    test_knobs();
    test_encoder();
    test_leds();
    test_sdwrite();
    test_audio();
    render();

    hal_debug_stage = 0x41;                 /* selftest done */
    uint32_t last_render = 0;
    for (;;) {
        uint32_t now = hal_millis();
        if (now - last_render >= 500u) {
            last_render = now;
            render();                       /* keeps the page fresh for shots */
        }
        publish();                          /* keep the result block current */
        hal_usb_poll();
        for (volatile int d = 0; d < 20000; d++) { }
    }
}
