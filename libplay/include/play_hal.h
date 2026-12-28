/* SPDX-License-Identifier: MIT */
/* play_hal.h -- libplay core API for the MK66-based Play hardware.
 *
 *   hal_init()          clocks, watchdog, USB, SDRAM, panel input, SysTick
 *                       (called by startup.c before main())
 *   hal_input_poll()    panel events: pads (TCA8418 keypads) and buttons
 *   hal_audio_start()   I2S + DMA, calls your callback once per audio block
 *   hal_display_*()     EVE display, text pages and RAM_G uploads
 *   hal_sd_*()          SD card blocks (fat32.h for files)
 *
 * Peripheral-specific APIs have their own headers (hal_keypad.h,
 * hal_leds.h, hal_knobs15.h, hal_encoder.h, hal_timer.h, hal_ui.h,
 * hal_midi_uart.h, hal_usb_midi.h, ...).  Diagnostics exposed over USB are
 * in hal_debug.h.  Register definitions are in mk66_regs.h.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HAL_SAMPLE_RATE     44100u
#define HAL_BLOCK_FRAMES    128u          /* frames per callback            */

typedef void (*hal_audio_cb)(float *left, float *right, size_t frames);

/* Per-IRQ cost counters: DWT cycles at handler entry/exit.  The rate is
 * entries per second, sampled when the status is read. */
#define HAL_DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)
typedef enum {
    HAL_IRQ_UART4 = 0,
    HAL_IRQ_USB,
    HAL_IRQ_PORTE,
    HAL_IRQ_DMA_AUDIO,
    HAL_IRQ_SYSTICK,
    HAL_IRQ_COUNT
} hal_irq_id;

typedef struct {
    uint32_t count;     /* entries since reset                        */
    uint32_t rate;      /* entries per second, sampled on read        */
    uint32_t mean;      /* mean cycles per entry                      */
    uint32_t max;       /* worst cycles                               */
    uint32_t sum;       /* total cycles                               */
} hal_irq_cost_t;

void hal_irq_cost_add(uint32_t id, uint32_t cycles);
void hal_irq_cost_get(uint32_t id, hal_irq_cost_t *out);
void hal_irq_cost_reset(void);

/* ---- IRQ priority table --------------------------------------------------
 * One named table for the interrupts this SDK owns.  `standard` is the
 * priority before hal_irq_priority_init() (NVICIP bytes start at 0x80; audio
 * DMA IRQ at 0xD0; SHPR3 is 0x20200000).
 * `current` is the value this SDK applies.  The low nibble is reserved: the
 * K66 implements four priority bits, so valid values are 0x00..0xF0. */
typedef enum {
    HAL_IRQ_PRIO_SYSTICK = 0,
    HAL_IRQ_PRIO_PENDSV,
    HAL_IRQ_PRIO_DMA_AUDIO,
    HAL_IRQ_PRIO_UART4,
    HAL_IRQ_PRIO_USB,
    HAL_IRQ_PRIO_PORTE,
    HAL_IRQ_PRIO_PIT,
    HAL_IRQ_PRIO_WS2812,
    HAL_IRQ_PRIO_COUNT
} hal_irq_prio_id;

typedef struct {
    const char *name;
    int16_t irq;          /* NVIC IRQ number, -1 SysTick, -2 PendSV */
    uint8_t standard;     /* priority before hal_irq_priority_init()   */
    uint8_t current;      /* value applied by this SDK             */
} hal_irq_prio_entry_t;

const hal_irq_prio_entry_t *hal_irq_priority_table(void);
int hal_irq_priority_count(void);
int hal_irq_priority_set(hal_irq_prio_id id, uint8_t priority);
int hal_irq_priority_get(hal_irq_prio_id id, uint8_t *priority);
void hal_irq_priority_init(void);

/* ---- system exceptions ---------------------------------------------------
 * The app vector table is copied to RAM at 0x1FFF0600 (VTOR), so a
 * handler can be changed at run time.  Index 1 (Reset) is not writable. */
typedef enum {
    HAL_EXC_NMI        = 2,
    HAL_EXC_HARDFAULT  = 3,
    HAL_EXC_MEMMANAGE  = 4,
    HAL_EXC_BUSFAULT   = 5,
    HAL_EXC_USAGEFAULT = 6,
    HAL_EXC_SVCALL     = 11,
    HAL_EXC_PENDSV     = 14,
    HAL_EXC_SYSTICK    = 15,
} hal_exception;

/* 0 on success, -1 for an invalid index.  A NULL handler restores the
 * default handler.  The write goes to the live RAM vector table. */
int  hal_set_exception_handler(hal_exception exc, void (*handler)(void));
void (*hal_get_exception_handler(hal_exception exc))(void);

/* ---- panel events ---------------------------------------------------------
 * The HAL scans the panel on the 1 kHz tick and turns it into events; it does
 * not know what any control means.  The app decides that.  Knobs, the
 * encoder and MIDI have their own polled APIs (hal_knobs15.h, hal_encoder.h,
 * midi_port.h).
 */
typedef enum {
    HAL_EV_BUTTON = 1,      /* id = 8 + mux channel (hal_buttons_mux.c),
                             * value = 1 press / 0 release                    */
    HAL_EV_PAD = 4,         /* id = row * 20 + col, value = 1 press / 0 release */
} hal_ev_type;

typedef struct {
    uint16_t tick;          /* ms since boot                                  */
    uint8_t  type, id;
    int16_t  value;
} hal_event;

void     hal_display_init(void);
void     hal_video_test_colour(uint16_t c);
uint32_t hal_eve_read_reg(uint32_t addr);
uint8_t hal_spi2_xfer(uint8_t b);   /* synchronous SPI2 byte (hal_display.c) */
int     hal_spi2_write_buf(const uint8_t *buf, uint32_t n); /* FIFO-pipelined TX */
extern volatile uint32_t hal_spi2_timeouts;
int      hal_display_probe(void);   /* 1 = REG_ID 0x7C, 0 = dead/absent */
int      hal_display_check(void);   /* same, with health counters */
int      hal_display_recover(void); /* 0 = re-initialised and alive again */
extern volatile uint32_t hal_display_recoveries;
extern volatile uint32_t hal_display_failures;
extern volatile uint32_t hal_display_bad_probes;
void     hal_display_message(const char *l1, const char *l2,
                             const char *l3, const char *l4);
void     hal_display_lines(const char *lines[], int n);
void     hal_display_lines_bg(const char *lines[], int n, uint32_t rgb);
/* Upload with verification: 0 = CRC match, -1 = bad args, -2 = the fast and
 * the one slow retry both mismatch.  The MCU reads RAM_G back and compares
 * a standard CRC-32 (poly 0xEDB88320, init 0xFFFFFFFF, final xor).  The write
 * is rounded up to a 4-byte boundary with zero bytes when the range has room;
 * callers must reserve up to 3 bytes past `len`. */
int      hal_display_upload_ramg(uint32_t addr, const void *data, uint32_t len);
int      hal_display_read_ramg(uint32_t addr, void *data, uint32_t len);
/* CRC-32 of the bytes read back from RAM_G, or 0xFFFFFFFF on a read error.
 * This does not use CMD_MEMCRC; it works in the bt8xxemu backend. */
uint32_t hal_display_crc_ramg(uint32_t addr, uint32_t len);
/* Same, with an unambiguous status: 0 = ok, -1 = bad args/read fault. */
int      hal_display_crc_ramg_ex(uint32_t addr, uint32_t len, uint32_t *crc);
/* Slow-path bus recovery: wait for SPI2 idle, then CS# high >= 1 us by the
 * microsecond timer (not a cycle-count loop).  0 = ok. */
int      hal_display_bus_recover(void);
extern volatile uint32_t hal_display_upload_retries;
extern volatile uint32_t hal_display_upload_failures;
void     hal_display_set_font(uint32_t handle, uint32_t addr, uint32_t first);

/* EVE SPI2 bus guard.  Every multi-byte EVE transaction (a command list, a
 * RAM_G upload, a register read) runs between enter/leave; the USB snapshot
 * request checks hal_eve_busy and retries instead of interleaving bytes.
 * The counter is incremented with interrupts masked (a few cycles), so it is
 * safe from the main loop, the 1 kHz tick and the USB ISR. */
extern volatile uint32_t hal_eve_busy;
void     hal_eve_busy_enter(void);
void     hal_eve_busy_leave(void);

/* Screen snapshot.  CMD_SNAPSHOT writes the raw panel geometry (HSIZE=240,
 * VSIZE=320; 153,600 ARGB4444 bytes, 0xAARRGGBB) to HAL_DISPLAY_SNAP_ADDR.
 * The display is RGB565; the snapshot words are ARGB4444.  With
 * REG_ROTATE=6 the visible image is the 320x240 transpose; the host applies
 * that.  The area 0xC0000..0xE5800 is free (fonts end at 0xA4000, video
 * buffers end at 0x4F400). */
#define HAL_DISPLAY_SNAP_W      240u
#define HAL_DISPLAY_SNAP_H      320u
#define HAL_DISPLAY_SNAP_BYTES  (HAL_DISPLAY_SNAP_W * HAL_DISPLAY_SNAP_H * 2u)
#define HAL_DISPLAY_SNAP_ADDR   0x000C0000u
#define HAL_DISPLAY_SNAP_STEP   60u     /* data bytes per 64-byte USB reply */

/* EVE state dump (USB vendor request 0x4D, see hal_debug.h).  RAM_G is 1 MiB; RAM_DL and
 * the register block are the fixed EVE windows.  60 data bytes per 64-byte EP0 reply. */
#define HAL_EVE_DUMP_RAMG_BASE  0x00000000u
#define HAL_EVE_DUMP_RAMG_SIZE  0x00100000u
#define HAL_EVE_DUMP_RAMDL_BASE 0x00300000u
#define HAL_EVE_DUMP_RAMDL_SIZE 0x00002000u
#define HAL_EVE_DUMP_REG_BASE   0x00302000u
#define HAL_EVE_DUMP_REG_SIZE   0x00001000u
#define HAL_EVE_DUMP_STEP       60u
#define HAL_EVE_DUMP_MAGIC      0x45564544u   /* "DEVE" */

/* 0 = data in buf, 1 = EVE busy (retry), -1 = bad address/not ready. */
int      hal_eve_dump_read(uint32_t addr, void *buf, uint32_t len);

#define HAL_DISPLAY_SNAP_IDLE   0
#define HAL_DISPLAY_SNAP_BUSY   1
#define HAL_DISPLAY_SNAP_READY  2
#define HAL_DISPLAY_SNAP_ERROR  3

/* 0 = command queued, 1 = EVE busy (retry), -1 = error.  Safe from an ISR. */
int      hal_display_snapshot(void);
/* IDLE/BUSY/READY/ERROR; samples REG_CMD_READ/WRITE when the bus is free. */
int      hal_display_snapshot_state(void);
/* REG_ROTATE captured when the snapshot started (0..7). */
uint8_t  hal_display_snapshot_rotate(void);
/* Copy part of the image out of RAM_G: 0 = ok, 1 = EVE busy (retry). */
int      hal_display_snapshot_read(uint32_t off, void *buf, uint32_t len);

void     hal_init(void);
void     hal_clock_init(void);
void     hal_systick_init(void);
void     hal_ws2812_init(void);
/* Main-loop only: the frame start/cleanup halts SPI0, clears the FIFOs and
 * can spin while the last bytes drain.  A timer callback must set a request
 * flag; it must not call fill/frame/marker directly. */
void     hal_ws2812_fill(uint8_t g, uint8_t r, uint8_t b);
void     hal_ws2812_marker(uint8_t g, uint8_t r, uint8_t b);
void     hal_ws2812_frame(const uint8_t *rgb, int n);  /* n * RGB, GBR on wire */
int      hal_ws2812_busy(void);       /* 1 = previous frame still in DMA */
extern volatile uint32_t hal_ramfunc_errors;     /* .ramfunc copy verify (app.ld) */
extern volatile uint32_t hal_ramfunc_hi_errors;  /* .ramfunc_hi verify (app.ld)   */
/* Image identity: hal_app_id is the word at 0x410 that
 * tools/make_app_image.py patches with the image CRC32; hal_build_id is the
 * copy reported over USB (0 for an unpackaged image). */
extern const volatile uint32_t hal_app_id;
extern uint32_t hal_build_id;
extern volatile uint32_t hal_eve_id;
void     hal_clock_app_init(void);
void     hal_sdram_init(void);
void     hal_audio_start(hal_audio_cb cb);
void     hal_audio_amp(int on);          /* PA5 amp enable, 1 = on        */
void     hal_audio_path(uint16_t sss);     /* SGTL5000 SSS_CTRL routing */
void     hal_audio_output_set_db(float db);
void     hal_audio_output_mute(int mute);
void     hal_audio_output_select(uint32_t mask);
uint32_t hal_audio_output_gain_q15(void);
float    hal_audio_output_db(void);
uint32_t hal_audio_load(void);           /* worst callback, percent x 100 */
uint32_t hal_audio_load_avg(void);       /* mean callback, percent x 100 */
uint32_t hal_audio_load_min(void);       /* best callback, percent x 100 */
void     hal_audio_reset_stats(void);
extern volatile uint32_t hal_audio_cb_count;
extern volatile uint32_t hal_audio_irq_count;
extern volatile uint32_t hal_audio_underruns;
extern volatile uint32_t hal_audio_cb_cycles_last;
extern volatile uint32_t hal_audio_cb_cycles_max;
extern volatile uint32_t hal_audio_cb_cycles_min;
extern volatile uint32_t hal_audio_cb_cycles_sum;
extern volatile uint32_t hal_audio_convert_cycles_last;
extern volatile uint32_t hal_audio_convert_cycles_max;
extern volatile uint32_t hal_audio_convert_cycles_min;
extern volatile uint32_t hal_audio_convert_cycles_sum;
extern volatile uint32_t hal_audio_isr_cycles_last;
extern volatile uint32_t hal_audio_isr_cycles_max;
extern volatile uint32_t hal_audio_isr_cycles_min;
extern volatile uint32_t hal_audio_isr_cycles_sum;
extern volatile uint32_t hal_audio_codec_id;
extern volatile uint32_t hal_audio_codec_rc;
uint32_t hal_millis(void);
void     hal_systick_cost(uint32_t *mean, uint32_t *max, uint32_t *n);
void     hal_systick_cost_reset(void);

/* Retained boot/fault record at 0x1FFF7FF0 (SRAM_L, untouched by the app):
 * [0] stage (0xB0070000|n) or fault (0xDEAD0000|stage), [1] CFSR, [2] HFSR,
 * [3] fault PC, [4] LR, [5] xPSR, [6] heartbeat, [19] bootloader handoff MSP. */
void     hal_boot_stage(uint32_t stage);
void     hal_boot_heartbeat(void);
void     hal_boot_fault(void);            /* record a fault here and halt     */
void     hal_panic(void);                 /* same as hal_boot_fault()         */

/* --- USB device (hal_usb.c; USB-MIDI class API in hal_usb_midi.h) -------- */
void     hal_usb_init(void);
void     hal_usb_handler(void);         /* IRQ53, wired in startup.c        */
void     hal_usb_poll(void);
void     hal_usb_set_midi_sink(void (*sink)(uint8_t byte));
void     hal_usb_midi_send(const uint8_t *bytes, int n);
bool     hal_usb_configured(void);

/* --- panel event stream (producer = SysTick tick, consumer = the app) ---- */
void     hal_input_init(void);
void     hal_input_tick(void);            /* called from the 1 kHz tick       */
bool     hal_input_poll(hal_event *ev);   /* false when the queue is empty    */
void     hal_input_push(uint8_t type, uint8_t id, int16_t value);

/* --- pin-ownership guard (hal_pins.c) ------------------------------------
 * Board-owned pins are pre-claimed.  Every PORTx_PCR write in a driver that
 * shares ports with the board must call pin_claim() first.  An owned pin, or
 * a second claim of any pin, is refused and recorded: hal_pin_fault stays 0
 * while no conflict has happened.
 *   hal_pin_fault = 0x80000000 | port<<24 | pin<<16 | owner<<8 | requester
 * (owner/requester are hal_pin_owner values; owner = 0 for a bad argument). */
typedef enum {
    HAL_PIN_FREE = 0,
    HAL_PIN_SDRAM,          /* PORTB/C/D ALT5, SDRAM                    */
    HAL_PIN_SDHC,           /* PE0-PE5, ALT4                            */
    HAL_PIN_SPI0,           /* PA15-PA17, ALT2 (WS2812)                 */
    HAL_PIN_SPI2,           /* PD12-PD14, ALT2 (EVE)                    */
    HAL_PIN_EVE_CS,         /* PD15                                     */
    HAL_PIN_EVE_PDN,        /* PD11                                     */
    HAL_PIN_TFT,            /* PB19, PC18, PD10                         */
    HAL_PIN_AUDIO_AMP,      /* PA5, PE28                                */
    HAL_PIN_PULSE_IO,       /* PA14, PD8 pulse outputs                  */
    HAL_PIN_I2C0,           /* PD8/PD9, I2C0                            */
    HAL_PIN_I2C2,           /* PA14/PA11, I2C2                          */
    HAL_PIN_KEYPAD_IRQ,     /* PE26/PE27, TCA8418 INT                   */
    HAL_PIN_CONTROLS,       /* claimed at run time (hal_buttons_mux.c)  */
    HAL_PIN_UART4,          /* PE24, PE25 DIN MIDI                      */
} hal_pin_owner;

bool     pin_claim(uint8_t port, uint8_t pin, uint8_t owner);
extern volatile uint32_t hal_pin_fault;         /* 0 = no conflict          */
extern volatile uint32_t hal_pin_fault_count;   /* refused claims           */

/* --- SD card on the eSDHC (polled PIO block reads) ----------------------- */
typedef struct {
    uint32_t clock_hz;      /* 375000 or 6000000                          */
    uint32_t block_us;      /* one 512-byte block at clock_hz             */
    uint32_t cmd_us;        /* command-response deadline                  */
    uint32_t read_us;       /* read data deadline (100 ms + block + margin) */
    uint32_t write_us;      /* write data/busy deadline (500 ms + margin) */
    uint32_t busy_us;       /* DAT0 busy deadline                         */
    uint32_t dtocv;         /* SDHC SYSCTL.DTOCV actually programmed      */
} hal_sd_timing_t;

int  hal_sd_init(void);              /* 0 = card selected and ready        */
int  hal_sd_set_clock(int fast);     /* 0 = 375 kHz, 1 = 6 MHz; 0 on success */
int  hal_sd_read_block(uint32_t block, void *dst);
/* Bulk read: one CMD18 for `count` consecutive blocks, auto CMD12.  Falls
 * back to hal_sd_read_block() for count == 1.  Returns 0 on success. */
int  hal_sd_read_blocks(uint32_t block, void *dst, uint32_t count);
int  hal_sd_write_block(uint32_t block, const void *src);

/* Resumable multi-block write: CMD25 with ACMD23 pre-erase.  Start once,
 * then call step() with the next block until it returns 0.  A step spends
 * at most `budget_us` on the FIFO/card-busy waits. */
typedef struct {
    uint32_t block, count, index, words;
    uint32_t started_us;
    uint8_t  active, state, cmd12;
} hal_sd_multi_t;

int  hal_sd_write_multi_start(hal_sd_multi_t *m, uint32_t block,
                              uint32_t count);
int  hal_sd_write_multi_step(hal_sd_multi_t *m, const void *block_src,
                             uint32_t budget_us);
void hal_sd_write_multi_abort(hal_sd_multi_t *m);

/* Resumable single-block CMD24 write.  start() issues
 * the command; step() fills/polls with the caller's budget and returns busy
 * while the card programs. */
typedef struct {
    uint32_t block, words, started_us;
    const uint32_t *src;
    uint8_t  active, state;
} hal_sd_block_t;
int  hal_sd_write_block_start(hal_sd_block_t *b, uint32_t block,
                              const void *src, uint32_t budget_us);
int  hal_sd_write_block_step(hal_sd_block_t *b, uint32_t budget_us);
void hal_sd_write_block_abort(hal_sd_block_t *b);
typedef struct {
    uint32_t irqstat, prsstat;
    uint32_t micros, dwt_us, loops;
    uint32_t code, block, sub;
} hal_sd_fail_t;

void hal_sd_timing(hal_sd_timing_t *t);
void hal_sd_stats_reset(void);
extern volatile hal_sd_fail_t hal_sd_last_fail;
extern volatile uint32_t hal_sd_wbusy_last_us, hal_sd_wbusy_max_us, hal_sd_wbusy_over250;
extern volatile uint32_t hal_sd_rbusy_last_us, hal_sd_rbusy_max_us, hal_sd_rbusy_over100;
extern volatile uint32_t hal_sd_wbusy_hist[8];   /* <1/<5/<10/<25/<50/<100/<250/>=250 ms */
extern volatile uint32_t hal_sd_writes, hal_sd_reads;
int  hal_sd_ready(void);
/* Wait until the card reports READY_FOR_DATA (CMD13).  Used as the FAT
 * device's sync hook so an atomic rename cannot outrun the card cache. */
int  hal_sd_sync(void);

/* EVE frame path (hal_video.c). */
void hal_video_display_rects(void);  /* R/G/B COLOR_RGB rectangles only */
void hal_video_display_test(void);   /* 4-quadrant RGB565 bitmap only */
void hal_video_present_rgb565(const uint16_t *src);
uint32_t hal_video_frames(void);
