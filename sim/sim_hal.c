/* SPDX-License-Identifier: MIT */
/* sim_hal.c -- host versions of the libplay drivers that touch registers.
 *
 * Each block names the real driver it replaces.  The layers above them are
 * the real libplay files, compiled for the host (SIM_SDK_SRC in sim.mk):
 * hal_ui.c, hal_ui_font.c, ui_fonts.c, hal_keypad.c, hal_keypad_map.c,
 * hal_knobs15.c, hal_knobs_map.c, encoder_core.c, hal_leds.c, midi.c,
 * midi_port.c, fat32.c, hal_touch.c, sd_io.c, sample_wav.c,
 * midi_sync_core.c and hal_midi_sync.c.
 */
#define _GNU_SOURCE
#include "sim.h"
#include "play_hal.h"
#include "hal_debug.h"
#include "hal_i2c.h"
#include "hal_keypad_map.h"
#include "hal_knobs.h"
#include "hal_knobs15.h"
#include "hal_buttons_mux.h"
#include "hal_keypad.h"
#include "hal_encoder.h"
#include "hal_timer.h"
#include "hal_leds.h"
#include "hal_touch.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- the debug block (startup.c / hal_usb.c) ----------------------------- */
volatile uint8_t hal_debug_stage;
volatile uint8_t hal_debug_sub;
volatile uint32_t hal_debug_sd[16];
volatile uint32_t hal_debug_video[16];
volatile uint32_t hal_debug_extra[4];
volatile uint32_t hal_debug_i2c[4];
volatile uint32_t hal_eve_id = 0x00011308u;   /* placeholder, not read from a chip */
volatile uint32_t hal_debug_input[8];
volatile uint32_t hal_debug_misc[4];
const volatile uint32_t hal_app_id;           /* an unpackaged image: 0 */
uint32_t hal_build_id;

/* ---- time (hal_timer.c, startup.c SysTick) ------------------------------- */
static struct timespec t0;

static uint64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

uint64_t sim_now_us(void)
{
    if (t0.tv_sec == 0 && t0.tv_nsec == 0) clock_gettime(CLOCK_MONOTONIC, &t0);
    return mono_us() - ((uint64_t)t0.tv_sec * 1000000u + (uint64_t)t0.tv_nsec / 1000u);
}

void sim_sleep_us(uint32_t us)
{
    struct timespec t = { (time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L };
    nanosleep(&t, 0);
}

uint32_t hal_millis(void) { return (uint32_t)(sim_now_us() / 1000u); }
uint64_t hal_micros(void) { return sim_now_us(); }
uint32_t hal_timer_cycles(void) { return (uint32_t)(sim_now_us() * 180u); }

/* PIT0 at 10 kHz.  The timer thread runs the callback as an "ISR": it never
 * starts inside a cpsid/cpsie section (sim_irq.h).  Ticks are caught up in
 * 1 ms batches, so the count is exact but the jitter is ~1 ms. */
volatile int sim_primask;
volatile int sim_in_isr;
static void (*volatile timer_cb)(void);
static volatile uint32_t pit_ticks;

void hal_timer_init(void) { }
void hal_timer_set_callback(void (*cb)(void)) { timer_cb = cb; }
uint32_t hal_timer_ticks(void) { return pit_ticks; }

static void isr_enter(void)
{
    for (;;) {
        sim_in_isr = 1;
        atomic_thread_fence(memory_order_seq_cst);
        if (!sim_primask) return;
        sim_in_isr = 0;
        atomic_thread_fence(memory_order_seq_cst);
        while (sim_primask) sched_yield();
    }
}

static void isr_exit(void)
{
    atomic_thread_fence(memory_order_seq_cst);
    sim_in_isr = 0;
}

static void *timer_thread(void *arg)
{
    (void)arg;
    uint64_t due = sim_now_us();
    for (;;) {
        sim_sleep_us(1000);
        uint64_t now = sim_now_us();
        while (due + 100 <= now) {
            due += 100;
            pit_ticks++;
            void (*cb)(void) = timer_cb;
            if (cb) { isr_enter(); cb(); isr_exit(); }
        }
    }
    return 0;
}

void sim_start_timer_thread(void)
{
    pthread_t t;
    pthread_create(&t, 0, timer_thread, 0);
    pthread_detach(t);
}

/* ---- boot and chip init ----------------------------------------------------
 * The runner calls hal_init() before play_main(), as startup.c does.  Of
 * the board bring-up only the panel input needs state on the host. */
void hal_init(void)
{
    hal_build_id = hal_app_id;
    hal_input_init();
}
void hal_clock_init(void) { }
void hal_clock_app_init(void) { }
void hal_systick_init(void) { }
void hal_sdram_init(void) { }
void hal_display_init(void) { }
void hal_i2c_init(void) { }

void hal_irq_cost_add(uint32_t id, uint32_t cycles) { (void)id; (void)cycles; }
void hal_irq_cost_get(uint32_t id, hal_irq_cost_t *out)
{
    (void)id;
    if (out) {
        out->count = 0;
        out->rate = 0;
        out->mean = 0;
        out->max = 0;
        out->sum = 0;
    }
}
void hal_irq_cost_reset(void) { }
void hal_i2c_set_timeout_us(uint32_t us) { (void)us; }
uint32_t hal_i2c_get_timeout_us(void) { return 500u; }
void hal_knobs_init(void) { }

/* ---- the panel event queue (replaces hal_input.c) -------------------------
 * The board's 1 kHz SysTick runs hal_input_tick(), which scans the mux;
 * here the app's poll drives the scan instead, so events appear exactly
 * when the app looks for them. */
#define SIM_EVQ 64
static hal_event evq[SIM_EVQ];
static volatile uint8_t evq_head, evq_tail;

void hal_input_init(void)
{
    evq_head = evq_tail = 0;
    hal_keypad_init();
}
void hal_input_tick(void) { }

void hal_input_push(uint8_t type, uint8_t id, int16_t value)
{
    uint8_t next = (uint8_t)((evq_head + 1) & (SIM_EVQ - 1));
    if (next == evq_tail) return;
    evq[evq_head].tick = 0;
    evq[evq_head].type = type;
    evq[evq_head].id = id;
    evq[evq_head].value = value;
    evq_head = next;
}

bool hal_input_poll(hal_event *ev)
{
    /* The real SysTick calls hal_input_tick() at 1 kHz.  In the simulator
     * the app's poll is the tick: drain the fake TCA8418 and button mux. */
    (void)hal_keypad_poll();
    (void)hal_buttons_mux_poll();
    if (evq_tail == evq_head) return false;
    *ev = evq[evq_tail];
    evq_tail = (uint8_t)((evq_tail + 1) & (SIM_EVQ - 1));
    return true;
}

/* ---- USB (hal_usb.c): no device; USB-MIDI is in sim_midi.c --------------- */
void hal_usb_init(void) { }
bool hal_usb_configured(void) { return true; }
void hal_usb_midi_send(const uint8_t *bytes, int n) { (void)bytes; (void)n; }
void hal_usb_poll(void)
{
    /* Every app main loop calls this once per pass: keep a busy loop from
     * burning a whole core. */
    sim_sleep_us(200);
}

/* ---- shared input state --------------------------------------------------- */
static pthread_mutex_t in_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t pad_down[160];
static uint8_t mux_down[12];
static int enc_count, enc_reported, enc_dir;

/* ---- TCA8418 keypad chips behind hal_i2c (hal_i2c.c) ---------------------
 * The real hal_keypad.c reads KEY_LCK_EC (0x03) for the event count and
 * KEY_EVENT_A (0x04) for each event (bit 7 = press, code 1..80).  A pad
 * click becomes the raw (chip, code) that the hardware scancode table maps to
 * that pad id, so the real hal_keypad_decode() runs. */
#define TCA_ADDR 0x34u
#define TCA_FIFO 10
static uint8_t tca_fifo[2][TCA_FIFO];
static int tca_n[2];
static uint8_t inv_chip[160], inv_code[160];
static int inv_ready;

static void build_inverse(void)
{
    memset(inv_code, 0, sizeof inv_code);
    for (int chip = 0; chip < 2; chip++) {
        for (int code = 1; code <= 80; code++) {
            uint16_t pad;
            if (hal_keypad_decode((uint8_t)chip, (uint8_t)code, 1, &pad) && pad < 160 &&
                inv_code[pad] == 0) {
                inv_chip[pad] = (uint8_t)chip;
                inv_code[pad] = (uint8_t)code;
            }
        }
    }
    inv_ready = 1;
}

static uint8_t i2c_regs[3][128][256];

int hal_i2c_read_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    int chip = (bus == 0) ? 0 : 1;
    pthread_mutex_lock(&in_lock);
    if (addr7 == TCA_ADDR && reg == 0x03 && (bus == 0 || bus == 2)) {
        *val = (uint8_t)tca_n[chip];
    } else if (addr7 == TCA_ADDR && reg == 0x04 && (bus == 0 || bus == 2)) {
        if (tca_n[chip] == 0) {
            *val = 0;
        } else {
            *val = tca_fifo[chip][0];
            memmove(&tca_fifo[chip][0], &tca_fifo[chip][1], (size_t)(TCA_FIFO - 1));
            tca_n[chip]--;
        }
    } else {
        *val = i2c_regs[bus % 3][addr7 & 0x7Fu][reg];
    }
    pthread_mutex_unlock(&in_lock);
    return 0;
}

int hal_i2c_write_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t val)
{
    pthread_mutex_lock(&in_lock);
    i2c_regs[bus % 3][addr7 & 0x7Fu][reg] = val;
    pthread_mutex_unlock(&in_lock);
    return 0;
}

void sim_pad(int row, int col, int pressed)
{
    if (row < 0 || row >= 8 || col < 0 || col >= 20) return;
    if (!inv_ready) build_inverse();
    int id = row * 20 + col;
    pthread_mutex_lock(&in_lock);
    if (pad_down[id] != (pressed != 0) && inv_code[id]) {
        int chip = inv_chip[id];
        if (tca_n[chip] < TCA_FIFO)    /* the real chip also drops on overflow */
            tca_fifo[chip][tca_n[chip]++] = (uint8_t)(inv_code[id] | (pressed ? 0x80 : 0));
        pad_down[id] = (uint8_t)(pressed != 0);
    }
    pthread_mutex_unlock(&in_lock);
}

int sim_pad_down(int row, int col)
{
    if (row < 0 || row >= 8 || col < 0 || col >= 20) return 0;
    return pad_down[row * 20 + col];
}

/* ---- button mux (hal_buttons_mux.c reads GPIOA directly) -----------------
 * Same contract as the driver: one HAL_EV_BUTTON per stable change, id
 * 8 + channel, value 1 press / 0 release. */
static uint8_t mux_stable[12];

static void sim_knobs15_update_all(void);

void hal_buttons_mux_init(void) { memset(mux_stable, 0, sizeof mux_stable); }

int hal_buttons_mux_poll(void)
{
    int events = 0;
    /* The real tick pipelines one mux code per ms; the host model can hand
     * the current knob pair to the real 15-slot state every call. */
    sim_knobs15_update_all();
    for (int ch = 0; ch < 12; ch++) {
        pthread_mutex_lock(&in_lock);
        uint8_t raw = mux_down[ch];
        pthread_mutex_unlock(&in_lock);
        if (raw != mux_stable[ch]) {
            mux_stable[ch] = raw;
            hal_input_push(HAL_EV_BUTTON, (uint8_t)(8 + ch), raw ? 1 : 0);
            events++;
        }
    }
    return events;
}

void sim_mux(int channel, int pressed)
{
    if (channel < 0 || channel >= 12) return;
    pthread_mutex_lock(&in_lock);
    mux_down[channel] = (uint8_t)(pressed != 0);
    pthread_mutex_unlock(&in_lock);
}

int sim_mux_down(int channel)
{
    return (channel >= 0 && channel < 12) ? mux_down[channel] : 0;
}

/* ---- encoder (hal_encoder.c samples two ADC axes) ------------------------
 * Not modelled at the ADC level: hal_encoder_poll() returns the detents the
 * user turned since the last call, which is its contract. */
void hal_encoder_init(void) { }
void hal_encoder_reset(void)
{
    enc_count = enc_reported = enc_dir = 0;
}

/* Same contract as libplay/src/hal_encoder.c: poll reports the direction of
 * the detents since the last poll; detents() is the cumulative count. */
int hal_encoder_poll(void)
{
    pthread_mutex_lock(&in_lock);
    int delta = enc_count - enc_reported;
    if (delta != 0) {
        enc_reported = enc_count;
        enc_dir = delta > 0 ? 1 : -1;
    }
    pthread_mutex_unlock(&in_lock);
    return delta == 0 ? 0 : enc_dir;
}

int hal_encoder_detents(void) { return enc_count; }
int hal_encoder_direction(void) { return enc_dir; }
uint16_t hal_encoder_raw(int axis) { (void)axis; return 0; }

void sim_encoder_turn(int detents)
{
    pthread_mutex_lock(&in_lock);
    enc_count += detents;
    pthread_mutex_unlock(&in_lock);
}

/* ---- knobs (hal_buttons_mux.c + hal_knobs.c ADC) --------------------------
 * On the board the 1 ms mux pipeline selects each knob slot on PTA25..PTA28,
 * reads the A/B pair and hands it to hal_knobs15_set_raw().  The sim keeps
 * one A/B pair per knob and hands all of them over on every mux poll; the
 * raw ADC (hal_knobs_adc) is not modelled and reads 0. */
static uint16_t knob_a[15], knob_b[15];

static void sim_knobs15_update_all(void)
{
    for (int k = 0; k < 15; k++) {
        pthread_mutex_lock(&in_lock);
        uint16_t a = knob_a[k], b = knob_b[k];
        pthread_mutex_unlock(&in_lock);
        hal_knobs15_set_raw(k, 0, a);
        hal_knobs15_set_raw(k, 1, b);
    }
}

uint16_t hal_knobs_adc(int channel)
{
    (void)channel;
    return 0;
}

void sim_knob_set(int knob, int value)
{
    if (knob < 0 || knob >= 15) return;
    if (value < 0) value = 0;
    if (value > 4095) value = 4095;
    pthread_mutex_lock(&in_lock);
    knob_a[knob] = (uint16_t)value;
    knob_b[knob] = (uint16_t)value;
    pthread_mutex_unlock(&in_lock);
}

int sim_knob_get(int knob)
{
    if (knob < 0 || knob >= 15) return 0;
    pthread_mutex_lock(&in_lock);
    int v = (knob_a[knob] + knob_b[knob]) / 2;
    pthread_mutex_unlock(&in_lock);
    return v;
}

/* Knob touch: set the knob's channel bit in the fake touch controller at
 * 0x28 (bank 0 on I2C0, bank 1 on I2C2), so the real hal_touch_read() and
 * hal_touch_knob_mask() decode it.  Channel c is bit c of
 * (reg3 & 0x3F) | (reg4 & 0x3FF) << 6. */
void sim_knob_touch(int knob, int touched)
{
    int bank, ch;
    if (hal_knobs_touch_channel(knob, &bank, &ch) != 0 || bank < 0 || ch < 0) return;
    uint8_t bus = bank == 0 ? 0 : 2;
    uint8_t reg = ch < 6 ? 3 : 4;
    uint8_t bit = (uint8_t)(1u << (ch < 6 ? ch : ch - 6));
    pthread_mutex_lock(&in_lock);
    uint8_t *r = &i2c_regs[bus][HAL_TOUCH_ADDR][reg];
    *r = touched ? (uint8_t)(*r | bit) : (uint8_t)(*r & ~bit);
    pthread_mutex_unlock(&in_lock);
}

/* ---- WS2812 chain (hal_ws2812.c) ------------------------------------------
 * hal_leds.c builds the logical RGB frame; this captures it.  The panel
 * shows each pad's LED through hal_leds.c's own pad -> index map, learned
 * by sim_leds_probe() before the app starts. */
static uint8_t led_frame[HAL_LED_CHAIN * 3];
static int pad_index[8][20], btn_index[6];

void hal_ws2812_init(void) { }

void hal_ws2812_frame(const uint8_t *rgb, int n)
{
    if (n > HAL_LED_CHAIN) n = HAL_LED_CHAIN;
    pthread_mutex_lock(&in_lock);
    memcpy(led_frame, rgb, (size_t)n * 3u);
    pthread_mutex_unlock(&in_lock);
}

static int probe_one(void)
{
    const uint8_t *f = hal_leds_frame();
    for (int i = 0; i < HAL_LED_CHAIN; i++)
        if (f[i * 3] | f[i * 3 + 1] | f[i * 3 + 2]) return i;
    return -1;
}

void sim_leds_probe(void)
{
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 20; c++) {
            hal_leds_clear();
            hal_leds_set_pad(r, c, 255, 255, 255);
            pad_index[r][c] = probe_one();
        }
    for (int b = 0; b < 6; b++) {
        hal_leds_clear();
        hal_leds_set_button(b, 255, 255, 255);
        btn_index[b] = probe_one();
    }
    hal_leds_clear();
}

static uint32_t led_rgb(int i)
{
    if (i < 0) return 0;
    return ((uint32_t)led_frame[i * 3] << 16) | ((uint32_t)led_frame[i * 3 + 1] << 8) |
           led_frame[i * 3 + 2];
}

uint32_t sim_led_pad(int row, int col) { return led_rgb(pad_index[row][col]); }
uint32_t sim_led_button(int id) { return led_rgb(btn_index[id]); }

/* ---- SD card (hal_sd.c): 512-byte blocks of an image file ----------------- */
static const char *sd_file = "build/sim/sd.img";
static int sd_fd = -1;

void sim_sd_path(const char *path) { sd_file = path; }

int hal_sd_set_clock(int fast) { (void)fast; return 0; }
int hal_sd_init(void)
{
    if (sd_fd < 0) sd_fd = open(sd_file, O_RDWR);
    return sd_fd >= 0 ? 0 : -1;
}

int hal_sd_ready(void) { return sd_fd >= 0; }

int hal_sd_sync(void)
{
    if (sd_fd < 0) return -1;
    (void)fsync(sd_fd);
    return 0;
}

int hal_sd_read_block(uint32_t block, void *dst)
{
    if (sd_fd < 0) return -1;
    return pread(sd_fd, dst, 512, (off_t)block * 512) == 512 ? 0 : -1;
}

int hal_sd_read_blocks(uint32_t block, void *dst, uint32_t count)
{
    if (sd_fd < 0 || dst == NULL || count == 0) return -1;
    return pread(sd_fd, dst, (size_t)count * 512u, (off_t)block * 512)
           == (ssize_t)count * 512 ? 0 : -1;
}

int hal_sd_write_block(uint32_t block, const void *src)
{
    if (sd_fd < 0) return -1;
    return pwrite(sd_fd, src, 512, (off_t)block * 512) == 512 ? 0 : -1;
}

/* ---- resumable SD write and the RAM-function counters ---------------------
 * The simulator writes a 512-byte block synchronously; start() completes the
 * block and step() reports done.  The app's one-block-per-step loop still
 * runs unchanged. */
volatile uint32_t hal_sd_dbg[16];

int hal_sd_write_block_start(hal_sd_block_t *b, uint32_t block,
                             const void *src, uint32_t budget_us)
{
    (void)budget_us;
    if (!b || !src) return -1;
    b->block = block;
    b->words = 128;
    b->started_us = (uint32_t)sim_now_us();
    b->src = (const uint32_t *)src;
    b->active = 1;
    b->state = 0;
    int rc = hal_sd_write_block(block, src);
    b->active = 0;
    b->state = 1;
    hal_sd_dbg[0]++;
    return rc == 0 ? 0 : -1;
}

int hal_sd_write_block_step(hal_sd_block_t *b, uint32_t budget_us)
{
    (void)budget_us;
    if (!b) return -1;
    b->active = 0;
    return 0;
}

void hal_sd_write_block_abort(hal_sd_block_t *b)
{
    if (b) { b->active = 0; b->state = 0; }
}

void hal_sd_stats_reset(void) { }
void hal_sd_timing(hal_sd_timing_t *t)
{
    if (!t) return;
    memset(t, 0, sizeof *t);
    t->clock_hz = 6000000;
    t->block_us = 683;
    t->cmd_us = 2000;
    t->read_us = 100000;
    t->write_us = 500000;
    t->busy_us = 250000;
}
volatile hal_sd_fail_t hal_sd_last_fail;

volatile uint32_t hal_ramfunc_errors;
volatile uint32_t hal_ramfunc_hi_errors;
