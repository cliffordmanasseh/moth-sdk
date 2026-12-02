/* SPDX-License-Identifier: MIT */
/* sim.h -- play-sim internals shared by the shims, the panel and the runner.
 *
 * play-sim runs unchanged app and libplay code on the PC.  Only the code that
 * touches MK66 registers is replaced (see the shim table in sim/README.md).
 * It models the HAL contract, not the chip: timing, interrupts, DMA, the
 * physical LED order and power are not simulated.
 */
#pragma once
#include <stdint.h>
#include <pthread.h>

#define SIM_W 320
#define SIM_H 240

/* ---- display (sim_eve.c) ------------------------------------------------ */
void     sim_display_front(uint32_t *dst);   /* last swapped 320x240 frame, 0xRRGGBB */
uint32_t sim_display_swaps(void);
uint32_t sim_eve_unknown(void);              /* words the rasterizer does not know */
uint32_t sim_eve_unmodelled(void);           /* known EVE words it ignores */
uint32_t sim_eve_rom_text(void);             /* CMD_TEXT with a font never set by SETFONT2 */
uint32_t sim_eve_last_unknown(void);
/* bt8xxemu backend only: export/load the same EVEDUMP1 state file as the
 * board's 0x4D USB dump.  --replay uses these from sim_main.c. */
#ifdef SIM_EVE_BT8XX
int      sim_eve_bt8xx_save_dump(const char *path);
int      sim_eve_bt8xx_replay(const char *dump, const char *png);
/* Test hook: flip one byte after the fast and/or slow RAM_G upload.
 * hal_display_upload_ramg() must catch it with the RAM_G readback CRC and
 * retry. */
void     sim_eve_bt8xx_corrupt_uploads(int fast, int slow);
/* 1 if CMD_SETFONT2 was emitted for this handle (0..31). */
int      sim_eve_bt8xx_font_bound(int handle);
#endif
/* Draw text with an EVE font block (the .eve format) into any RGB buffer. */
int      sim_font_text(uint32_t *buf, int bw, int bh, const uint8_t *block,
                       int x, int y, uint32_t rgb, const char *s);
int      sim_font_height(const uint8_t *block);

/* ---- the runner (sim_main.c) -------------------------------------------- */
/* A finite test app defines `const int sim_app_finite = 1;`.  The headless
 * runner then waits for its main() to return and exits non-zero if it
 * returned non-zero, even after a script `quit`. */
extern const int sim_app_finite __attribute__((weak));

/* ---- time and interrupts (sim_hal.c) ------------------------------------ */
uint64_t sim_now_us(void);
void     sim_start_timer_thread(void);
void     sim_sleep_us(uint32_t us);

/* ---- panel input (sim_hal.c); all calls are thread-safe ------------------ */
void     sim_pad(int row, int col, int pressed);     /* keypad id row*20+col */
void     sim_mux(int channel, int pressed);          /* button mux channel 0..11 */
void     sim_encoder_turn(int detents);
void     sim_knob_set(int knob, int value);          /* 0..4095 */
int      sim_knob_get(int knob);
void     sim_knob_touch(int knob, int touched);     /* fake touch controller */
int      sim_pad_down(int row, int col);
int      sim_mux_down(int channel);

/* ---- LEDs (sim_hal.c) --------------------------------------------------- */
void     sim_leds_probe(void);                 /* learn hal_leds.c's pad/button map */
uint32_t sim_led_pad(int row, int col);        /* 0xRRGGBB, as last shown */
uint32_t sim_led_button(int id);

/* ---- MIDI (sim_midi.c) -------------------------------------------------- */
const char *sim_midi_status(void);

/* ---- SD (sim_hal.c) ----------------------------------------------------- */
void     sim_sd_path(const char *path);

/* ---- audio (sim_audio.c) -------------------------------------------------- */
int      sim_audio_record(const char *path);
void     sim_audio_stop_record(void);

/* ---- PNG (sim_png.c) ---------------------------------------------------- */
int      sim_png_write(const char *path, const uint32_t *rgb, int w, int h, int stride);

/* ---- the panel (sim_panel.c) --------------------------------------------- */
typedef struct {
    int scale, w, h;
} sim_panel_t;
int  sim_panel_load_skin(const char *path);
void sim_panel_layout(sim_panel_t *p, int scale);
void sim_panel_draw(const sim_panel_t *p, uint32_t *buf, const char *status);
void sim_panel_mouse(const sim_panel_t *p, int x, int y, int button, int down);
void sim_panel_motion(const sim_panel_t *p, int x, int y);

/* Board mapping of the button mux (matching hal_buttons_mux.c). */
static const int sim_screen_key_ch[5] = { 0, 3, 7, 8, 9 };
static const int sim_right_btn_ch[6]  = { 1, 2, 4, 5, 11, 10 };
#define SIM_ENC_PUSH_CH 6
