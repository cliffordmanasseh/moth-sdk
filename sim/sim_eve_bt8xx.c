/* SPDX-License-Identifier: MIT */
/* sim_eve_bt8xx.c -- EVE backend for the Bridgetek BT8xx emulator.
 *
 * Selected with `make SIM_EVE=bt8xxemu EVE_EMU_ROOT=<dir>`; the default
 * backend is the rasteriser (sim_eve.c).  The emulator is proprietary and
 * lives outside this repo: its headers and library are only referenced from
 * $(EVE_EMU_ROOT), never copied in.
 *
 * All EVE traffic goes over the emulator's SPI model, exactly like the
 * board: eve_cmd_* writes the RAM_CMD ring and publishes REG_CMD_WRITE,
 * eve_cmdb_* writes REG_CMDB_WRITE, RAM_G uploads use the 0x80 memory-write
 * command and register reads use the 3-byte address + dummy protocol.
 *
 * The panel is configured with the board's values (240x320 native,
 * REG_ROTATE=6, SWIZZLE=2, PCLK=9).  The Graphics callback receives the
 * unturned 240x320 panel and this file transposes it to the upright
 * 320x240 SIM_W x SIM_H frame.
 */
#include "sim.h"
#include "hal_eve_cmd.h"
#include "hal_display_upload_check.h"
#include "hal_ui.h"
#include "play_hal.h"

#include "bt8xxemu.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAMG_SIZE       (1u << 20)
#define RAM_DL_BASE     0x300000u
#define RAM_DL_SIZE     0x00002000u
#define REG_BASE        0x302000u
#define REG_SIZE        0x00001000u
#define RAM_CMD_BASE    0x308000u
#define RAM_CMD_SIZE    0x00001000u

#define REG_ID          0x302000u
#define REG_FRAMES      0x302004u
#define REG_CLOCK       0x302008u
#define REG_CPURESET    0x302020u
#define REG_HCYCLE      0x30202Cu
#define REG_HOFFSET     0x302030u
#define REG_HSIZE       0x302034u
#define REG_HSYNC0      0x302038u
#define REG_HSYNC1      0x30203Cu
#define REG_VCYCLE      0x302040u
#define REG_VOFFSET     0x302044u
#define REG_VSIZE       0x302048u
#define REG_VSYNC0      0x30204Cu
#define REG_VSYNC1      0x302050u
#define REG_DLSWAP      0x302054u
#define REG_ROTATE      0x302058u
#define REG_OUTBITS     0x30205Cu
#define REG_DITHER      0x302060u
#define REG_SWIZZLE     0x302064u
#define REG_CSPREAD     0x302068u
#define REG_PCLK_POL    0x30206Cu
#define REG_PCLK        0x302070u
#define REG_GPIO        0x302080u
#define REG_GPIO_DIR    0x302084u
#define REG_GPIOX       0x302088u
#define REG_GPIOX_DIR   0x302118u
#define REG_DISP        0x302098u
#define REG_DISP_GROUP  0x30209Cu
#define REG_PWM_HZ      0x3020D0u
#define REG_PWM_DUTY    0x3020D4u
#define REG_CMD_READ    0x3020F8u
#define REG_CMD_WRITE   0x3020FCu
#define REG_CMD_DL      0x302100u
#define REG_CMDB_SPACE  0x302574u
#define REG_CMDB_WRITE  0x302578u

static void raw_reg_write(uint32_t addr, uint32_t value);
static uint32_t raw_reg_read(uint32_t addr);

/* Board display programming, matching hal_display.c. */
static void display_setup(void)
{
    raw_reg_write(REG_DISP_GROUP, (raw_reg_read(REG_DISP_GROUP) & 0xFFFFu) | 0x8000u);
    raw_reg_write(REG_DISP, (raw_reg_read(REG_DISP) & 0xFFFFu) | 0x8000u);

    raw_reg_write(REG_HSIZE, 240);
    raw_reg_write(REG_HCYCLE, 280);
    raw_reg_write(REG_HOFFSET, 30);
    raw_reg_write(REG_HSYNC0, 0);
    raw_reg_write(REG_HSYNC1, 10);
    raw_reg_write(REG_VSIZE, 320);
    raw_reg_write(REG_VCYCLE, 328);
    raw_reg_write(REG_VOFFSET, 4);
    raw_reg_write(REG_VSYNC0, 0);
    raw_reg_write(REG_VSYNC1, 4);
    raw_reg_write(REG_SWIZZLE, 2);
    raw_reg_write(REG_PCLK_POL, 0);
    raw_reg_write(REG_CSPREAD, 0);
    raw_reg_write(REG_ROTATE, 6);
    raw_reg_write(REG_DITHER, 1);
    raw_reg_write(REG_OUTBITS, 0);
    raw_reg_write(REG_GPIOX_DIR, 0x4B0u);
    raw_reg_write(REG_GPIO, 0);
    raw_reg_write(REG_GPIO_DIR, 0);
    raw_reg_write(REG_GPIOX, 0x6000u);
    raw_reg_write(REG_PCLK, 9);
    raw_reg_write(REG_PWM_HZ, 9000);
    raw_reg_write(REG_PWM_DUTY, 128);
}

/* ---- SPI model ---------------------------------------------------------- */

static BT8XXEMU_Emulator *E;
static pthread_mutex_t bus_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t emu_once = PTHREAD_ONCE_INIT;
static int emu_shutdown_done;

static void raw_reg_write(uint32_t addr, uint32_t value)
{
    pthread_mutex_lock(&bus_lock);
    if (E) {
        BT8XXEMU_chipSelect(E, 1);
        BT8XXEMU_transfer(E, (uint8_t)(0x80u | (addr >> 16)));
        BT8XXEMU_transfer(E, (uint8_t)(addr >> 8));
        BT8XXEMU_transfer(E, (uint8_t)addr);
        for (int i = 0; i < 4; i++)
            BT8XXEMU_transfer(E, (uint8_t)(value >> (8 * i)));
        BT8XXEMU_chipSelect(E, 0);
    }
    pthread_mutex_unlock(&bus_lock);
}

static uint32_t raw_reg_read(uint32_t addr)
{
    uint32_t value = 0;
    pthread_mutex_lock(&bus_lock);
    if (E) {
        BT8XXEMU_chipSelect(E, 1);
        BT8XXEMU_transfer(E, (uint8_t)(addr >> 16));
        BT8XXEMU_transfer(E, (uint8_t)(addr >> 8));
        BT8XXEMU_transfer(E, (uint8_t)addr);
        BT8XXEMU_transfer(E, 0);
        for (int i = 0; i < 4; i++)
            value |= (uint32_t)BT8XXEMU_transfer(E, 0) << (8 * i);
        BT8XXEMU_chipSelect(E, 0);
    }
    pthread_mutex_unlock(&bus_lock);
    return value;
}

static void raw_mem_write(uint32_t addr, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    if (!p || !len) return;
    pthread_mutex_lock(&bus_lock);
    if (E) {
        BT8XXEMU_chipSelect(E, 1);
        BT8XXEMU_transfer(E, (uint8_t)(0x80u | (addr >> 16)));
        BT8XXEMU_transfer(E, (uint8_t)(addr >> 8));
        BT8XXEMU_transfer(E, (uint8_t)addr);
        for (uint32_t i = 0; i < len; i++)
            BT8XXEMU_transfer(E, p[i]);
        BT8XXEMU_chipSelect(E, 0);
    }
    pthread_mutex_unlock(&bus_lock);
}

static void raw_mem_read(uint32_t addr, void *data, uint32_t len)
{
    uint8_t *p = (uint8_t *)data;
    if (!p || !len) return;
    pthread_mutex_lock(&bus_lock);
    if (E) {
        BT8XXEMU_chipSelect(E, 1);
        BT8XXEMU_transfer(E, (uint8_t)(addr >> 16));
        BT8XXEMU_transfer(E, (uint8_t)(addr >> 8));
        BT8XXEMU_transfer(E, (uint8_t)addr);
        BT8XXEMU_transfer(E, 0);
        for (uint32_t i = 0; i < len; i++)
            p[i] = BT8XXEMU_transfer(E, 0);
        BT8XXEMU_chipSelect(E, 0);
    }
    pthread_mutex_unlock(&bus_lock);
}

/* ---- frame capture ------------------------------------------------------ */

static uint32_t frame[SIM_W * SIM_H];
static pthread_mutex_t fb_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t swaps;

static int gfx(BT8XXEMU_Emulator *sender, void *context, int output,
               const argb8888 *buffer, uint32_t hsize, uint32_t vsize,
               BT8XXEMU_FrameFlags flags)
{
    (void)sender;
    (void)context;
    if (!output || !buffer || !(flags & BT8XXEMU_FrameBufferComplete))
        return 1;
    if (!(flags & BT8XXEMU_FrameSwap))
        return 1;

    pthread_mutex_lock(&fb_lock);
    if (hsize == SIM_W && vsize == SIM_H) {
        for (uint32_t i = 0; i < (uint32_t)SIM_W * SIM_H; i++)
            frame[i] = (uint32_t)buffer[i] & 0xFFFFFFu;
    } else if (hsize == SIM_H && vsize == SIM_W) {
        /* The panel is 240x320 and REG_ROTATE=6 scans it as the upright
         * 320x240: dst(x,y) = src(y,x). */
        for (uint32_t y = 0; y < SIM_H; y++)
            for (uint32_t x = 0; x < SIM_W; x++)
                frame[y * SIM_W + x] =
                    (uint32_t)buffer[x * hsize + y] & 0xFFFFFFu;
    } else {
        /* Unexpected geometry: letterbox the raw buffer so a mistake is
         * visible instead of silently copying the wrong stride. */
        for (uint32_t i = 0; i < (uint32_t)SIM_W * SIM_H; i++)
            frame[i] = 0x200020u;
    }
    swaps++;
    pthread_mutex_unlock(&fb_lock);
    return 1;
}

static void emu_shutdown(void)
{
    if (emu_shutdown_done) return;
    emu_shutdown_done = 1;
    if (E) {
        BT8XXEMU_stop(E);
        BT8XXEMU_destroy(E);
        E = 0;
    }
}

static void emu_init_once(void)
{
    BT8XXEMU_EmulatorParameters p;
    BT8XXEMU_defaults(BT8XXEMU_VERSION_API, &p, BT8XXEMU_EmulatorFT810);
    p.Flags = BT8XXEMU_EmulatorEnableCoprocessor;
    p.Graphics = gfx;
    p.UserContext = 0;
    BT8XXEMU_run(BT8XXEMU_VERSION_API, &E, &p);
    if (!E) {
        fprintf(stderr, "play-sim: BT8xx emulator failed to start\n");
        abort();
    }
    atexit(emu_shutdown);
    display_setup();
}

static void emu_init(void)
{
    pthread_once(&emu_once, emu_init_once);
}

/* ---- RAM_CMD ring ------------------------------------------------------- */

static int cmd_open;
static uint32_t cmd_off;
static uint32_t cmd_bytes;
static int cmd_error;
static uint32_t cmd_faults;
static uint32_t cmd_busy;
static uint32_t cmd_publishes;
static uint32_t cmd_wraps;
static uint32_t cmd_last_bytes;
static uint32_t cmd_last_read;

volatile uint32_t hal_display_upload_retries;
volatile uint32_t hal_display_upload_failures;

static int corrupt_fast;
static int corrupt_slow;
static uint32_t font_bound_mask;

void sim_eve_bt8xx_corrupt_uploads(int fast, int slow)
{
    corrupt_fast = fast;
    corrupt_slow = slow;
}

int sim_eve_bt8xx_font_bound(int handle)
{
    return handle >= 0 && handle <= 31 &&
           (font_bound_mask & (1u << handle)) != 0;
}

static void cmd_publish(void)
{
    raw_reg_write(REG_CMD_WRITE, cmd_off);
    cmd_publishes++;
}

/* Wait until `need` bytes are free between READ and our write pointer.
 * Publishes the part already written so the coprocessor can advance READ. */
static int cmd_room(uint32_t need)
{
    for (int i = 0; i < 1000; i++) {
        uint32_t rd = raw_reg_read(REG_CMD_READ) & 0xFFFu;
        if (rd == 0xFFFu) {                   /* coprocessor fault */
            cmd_faults++;
            hal_eve_cmd_faults = cmd_faults;
            raw_reg_write(REG_CMD_READ, 0);
            raw_reg_write(REG_CMD_WRITE, 0);
            cmd_off = 0;
            rd = 0;
        }
        cmd_last_read = rd;
        if (((cmd_off - rd) & 0xFFFu) + need <= (RAM_CMD_SIZE - 8u))
            return 0;
        cmd_publish();
        sim_sleep_us(500);
    }
    cmd_busy++;
    cmd_error = 1;
    return -1;
}

int eve_cmd_begin(void)
{
    emu_init();
    if (cmd_open)
        (void)eve_cmd_end();

    uint32_t rd = raw_reg_read(REG_CMD_READ) & 0xFFFu;
    if (rd == 0xFFFu) {
        cmd_faults++;
        hal_eve_cmd_faults = cmd_faults;
        raw_reg_write(REG_CMD_READ, 0);
        raw_reg_write(REG_CMD_WRITE, 0);
        rd = 0;
    }
    uint32_t wr = raw_reg_read(REG_CMD_WRITE) & 0xFFFu;
    cmd_off = wr;
    cmd_bytes = 0;
    cmd_error = 0;
    cmd_open = 1;
    cmd_last_read = rd;
    return 0;
}

void eve_cmd_word(uint32_t word)
{
    if (!cmd_open && eve_cmd_begin() != 0)
        return;
    if (cmd_error)
        return;
    if (cmd_room(4) != 0)
        return;

    uint32_t a = RAM_CMD_BASE + cmd_off;
    raw_mem_write(a, &word, 4);
    cmd_off = (cmd_off + 4u) & (RAM_CMD_SIZE - 1u);
    if (cmd_off == 0) cmd_wraps++;
    cmd_bytes += 4;

    /* Publish at least every 1 KiB, like hal_eve_cmd.c, so a long list can
     * never fill the ring without the coprocessor seeing the write pointer. */
    if ((cmd_bytes & 0x3FFu) == 0)
        cmd_publish();
}

void eve_cmd_str(const char *s)
{
    uint32_t w = 0;
    int k = 0;
    if (!s) s = "";
    for (;; s++) {
        w |= (uint32_t)(uint8_t)*s << (8 * k);
        if (++k == 4) { eve_cmd_word(w); w = 0; k = 0; }
        if (*s == 0) break;
    }
    if (k) eve_cmd_word(w);
}

int eve_cmd_end(void)
{
    if (!cmd_open)
        return cmd_error ? -1 : 0;
    if (!cmd_error) {
        cmd_publish();
        cmd_last_bytes = cmd_bytes;
    }
    cmd_open = 0;
    return cmd_error ? -1 : 0;
}

void eve_cmd_reset(void)
{
    emu_init();
    (void)eve_cmd_wait_idle(100000);
    raw_reg_write(REG_CMD_WRITE, 0);
    raw_reg_write(REG_CMD_READ, 0);
    cmd_off = 0;
    cmd_bytes = 0;
    cmd_open = 0;
    cmd_error = 0;
}

void eve_cmd_engine_reset(void)
{
    eve_cmd_reset();
}

int eve_cmd_wait_idle(uint32_t timeout_us)
{
    emu_init();
    uint64_t deadline = sim_now_us() + timeout_us;
    for (;;) {
        uint32_t rd = raw_reg_read(REG_CMD_READ) & 0xFFFu;
        uint32_t wr = raw_reg_read(REG_CMD_WRITE) & 0xFFFu;
        cmd_last_read = rd;
        if (rd == 0xFFFu) return -1;
        if (rd == wr) return 0;
        if (sim_now_us() >= deadline) return -1;
        sim_sleep_us(100);
    }
}

/* ---- CMDB path ---------------------------------------------------------- */

static int cmdb_open;
static uint32_t cmdb_space;

int eve_cmdb_begin(void)
{
    emu_init();
    if (cmdb_open)
        (void)eve_cmdb_end();
    uint32_t s = raw_reg_read(REG_CMDB_SPACE);
    if (s > RAM_CMD_SIZE) {
        cmd_busy++;
        return -1;
    }
    cmdb_space = s;
    cmdb_open = 1;
    return 0;
}

void eve_cmdb_word(uint32_t word)
{
    if (!cmdb_open && eve_cmdb_begin() != 0)
        return;
    for (int i = 0; i < 1000 && cmdb_space < 4; i++) {
        cmdb_space = raw_reg_read(REG_CMDB_SPACE);
        if (cmdb_space > RAM_CMD_SIZE) {
            cmd_busy++;
            cmdb_open = 0;
            return;
        }
        sim_sleep_us(100);
    }
    if (cmdb_space < 4) {
        cmd_busy++;
        cmdb_open = 0;
        return;
    }
    raw_reg_write(REG_CMDB_WRITE, word);
    cmdb_space -= 4;
}

void eve_cmdb_str(const char *s)
{
    uint32_t w = 0;
    int k = 0;
    if (!s) s = "";
    for (;; s++) {
        w |= (uint32_t)(uint8_t)*s << (8 * k);
        if (++k == 4) { eve_cmdb_word(w); w = 0; k = 0; }
        if (*s == 0) break;
    }
    if (k) eve_cmdb_word(w);
}

int eve_cmdb_end(void)
{
    cmdb_open = 0;
    return 0;
}

void hal_eve_cmd_get_status(hal_eve_cmd_status_t *out)
{
    if (!out) return;
    uint32_t rd = E ? (raw_reg_read(REG_CMD_READ) & 0xFFFu) : 0;
    uint32_t wr = E ? (raw_reg_read(REG_CMD_WRITE) & 0xFFFu) : 0;
    out->faults = cmd_faults;
    out->busy = cmd_busy;
    out->publishes = cmd_publishes;
    out->wraps = cmd_wraps;
    out->last_bytes = cmd_last_bytes;
    out->last_write_us = 0;
    out->max_write_us = 0;
    out->last_read = rd;
    out->last_write = wr;
    out->last_dl = E ? raw_reg_read(REG_CMD_DL) : 0;
    out->max_dl = out->last_dl;
    out->cmdb_space = E ? raw_reg_read(REG_CMDB_SPACE) : 0;
    out->cmdb_ok = out->cmdb_space <= RAM_CMD_SIZE;
    out->active = (uint32_t)cmd_open;
    out->error = (uint32_t)cmd_error;
    out->off = cmd_off;
    out->published = wr;
}

void hal_eve_cmd_clear_status(void)
{
    cmd_faults = cmd_busy = cmd_publishes = cmd_wraps = 0;
    cmd_last_bytes = 0;
}

volatile uint32_t hal_eve_cmd_faults;

/* ---- hal_display_font.c -------------------------------------------------- */

static void corrupt_one_byte(uint32_t addr, uint32_t len)
{
    uint8_t b = 0;
    uint32_t at = addr + len / 2u;
    raw_mem_read(at, &b, 1);
    b ^= 0x01u;
    raw_mem_write(at, &b, 1);
}

int hal_display_upload_ramg_raw(uint32_t addr, const void *data, uint32_t len,
                                int slow)
{
    emu_init();
    if (!data || !len || addr >= RAMG_SIZE || len > RAMG_SIZE - addr)
        return -1;

    const uint8_t *p = (const uint8_t *)data;
    if (!slow) {
        raw_mem_write(addr, data, len);
        if (corrupt_fast)
            corrupt_one_byte(addr, len);
    } else {
        for (uint32_t off = 0; off < len; off += 64u) {
            uint32_t n = len - off;
            if (n > 64u) n = 64u;
            raw_mem_write(addr + off, p + off, n);
            sim_sleep_us(2);
        }
        if (corrupt_slow)
            corrupt_one_byte(addr, len);
    }

    /* Round the write up to a 4-byte boundary when there is room. */
    uint32_t pad = (4u - (len & 3u)) & 3u;
    if (pad && addr + len + pad <= RAMG_SIZE) {
        static const uint8_t zeros[4] = { 0, 0, 0, 0 };
        raw_mem_write(addr + len, zeros, pad);
    }
    return 0;
}

int hal_display_upload_ramg(uint32_t addr, const void *data, uint32_t len)
{
    return hal_upload_checked(addr, data, len, hal_display_upload_ramg_raw);
}

int hal_display_read_ramg(uint32_t addr, void *data, uint32_t len)
{
    emu_init();
    if (!data || !len || addr >= RAMG_SIZE || len > RAMG_SIZE - addr)
        return -1;
    raw_mem_read(addr, data, len);
    return 0;
}

int hal_display_crc_ramg_ex(uint32_t addr, uint32_t len, uint32_t *crc)
{
    emu_init();
    if (!crc || !len || addr >= RAMG_SIZE || len > RAMG_SIZE - addr)
        return -1;

    uint8_t buf[128];
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t off = 0; off < len; off += sizeof buf) {
        uint32_t n = len - off;
        if (n > sizeof buf) n = sizeof buf;
        raw_mem_read(addr + off, buf, n);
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

int hal_display_bus_recover(void)
{
    sim_sleep_us(2);
    return 0;
}

void hal_display_set_font(uint32_t handle, uint32_t addr, uint32_t first)
{
    if (!hal_ui_dl_active())
        return;
    if (handle <= 31)
        font_bound_mask |= 1u << handle;
    eve_cmdb_word(0xFFFFFF3Bu);       /* CMD_SETFONT2 inside the current DL */
    eve_cmdb_word(handle);
    eve_cmdb_word(addr);
    eve_cmdb_word(first);
}

uint32_t hal_eve_read_reg(uint32_t addr)
{
    emu_init();
    return raw_reg_read(addr);
}

/* ---- runner API --------------------------------------------------------- */

void sim_display_front(uint32_t *dst)
{
    pthread_mutex_lock(&fb_lock);
    memcpy(dst, frame, sizeof frame);
    pthread_mutex_unlock(&fb_lock);
}

uint32_t sim_display_swaps(void) { return swaps; }
uint32_t sim_eve_unknown(void) { return 0; }
uint32_t sim_eve_unmodelled(void) { return 0; }
uint32_t sim_eve_rom_text(void) { return 0; }
uint32_t sim_eve_last_unknown(void) { return 0; }

/* ---- state dump / replay ------------------------------------------------ */

#define DUMP_MAGIC "EVEDUMP1"
#define DUMP_HDR   64u
#define DUMP_VER   1u

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
    }
    return ~c;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static size_t dump_size(void)
{
    return DUMP_HDR + RAMG_SIZE + RAM_DL_SIZE + REG_SIZE;
}

static void dump_header(uint8_t *h, uint32_t crc)
{
    memset(h, 0, DUMP_HDR);
    memcpy(h, DUMP_MAGIC, 8);
    put32(h + 8, DUMP_VER);
    put32(h + 12, RAMG_SIZE);
    put32(h + 16, RAM_DL_SIZE);
    put32(h + 20, REG_BASE);
    put32(h + 24, REG_SIZE);
    put32(h + 28, 0);                  /* flags */
    put32(h + 32, DUMP_HDR);
    put32(h + 36, DUMP_HDR);
    put32(h + 40, DUMP_HDR + RAMG_SIZE);
    put32(h + 44, DUMP_HDR + RAMG_SIZE + RAM_DL_SIZE);
    put32(h + 48, (uint32_t)dump_size());
    put32(h + 52, crc);
}

int sim_eve_bt8xx_save_dump(const char *path)
{
    if (!path) return -1;
    emu_init();
    size_t total = dump_size();
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;
    uint8_t *ramg = buf + DUMP_HDR;
    uint8_t *ramdl = ramg + RAMG_SIZE;
    uint8_t *regs = ramdl + RAM_DL_SIZE;

    /* The emulator keeps the DL it has just rendered in a shadow until the
     * next swap; RAM_DL then holds the previous list.  Re-swap the current
     * list so RAM_DL matches the frame the Graphics callback last showed.
     * (The board's RAM_DL is already current; its 0x4D handler does not do
     * this.)  Read the DL first, then the registers, then the bulk RAM_G. */
    raw_reg_write(REG_DLSWAP, 2);
    sim_sleep_us(20000);
    raw_mem_read(RAM_DL_BASE, ramdl, RAM_DL_SIZE);
    for (uint32_t off = 0; off < REG_SIZE; off += 4)
        put32(regs + off, raw_reg_read(REG_BASE + off));
    raw_mem_read(0, ramg, RAMG_SIZE);

    uint32_t crc = crc32_buf(ramg, RAMG_SIZE + RAM_DL_SIZE + REG_SIZE);
    dump_header(buf, crc);

    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "play-sim: cannot write %s: %s\n", path, strerror(errno));
        free(buf);
        return -1;
    }
    size_t n = fwrite(buf, 1, total, f);
    fclose(f);
    free(buf);
    if (n != total) return -1;
    printf("dump %s  RAM_G %u  RAM_DL %u  regs %u  crc %08X\n",
           path, RAMG_SIZE, RAM_DL_SIZE, REG_SIZE, crc);
    return 0;
}

static uint32_t replay_reg_value(const uint8_t *regs, uint32_t off)
{
    return get32(regs + off);
}

int sim_eve_bt8xx_replay(const char *dump, const char *png)
{
    if (!dump || !png) return -1;
    FILE *f = fopen(dump, "rb");
    if (!f) {
        fprintf(stderr, "play-sim: cannot open %s: %s\n", dump, strerror(errno));
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz != (long)dump_size()) {
        fprintf(stderr, "play-sim: %s is %ld bytes, expected %zu\n",
                dump, sz, dump_size());
        fclose(f);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f); free(buf); return -1;
    }
    fclose(f);

    if (memcmp(buf, DUMP_MAGIC, 8) != 0 || get32(buf + 8) != DUMP_VER ||
        get32(buf + 12) != RAMG_SIZE || get32(buf + 16) != RAM_DL_SIZE ||
        get32(buf + 20) != REG_BASE || get32(buf + 24) != REG_SIZE) {
        fprintf(stderr, "play-sim: %s is not an EVEDUMP1 dump for this target\n", dump);
        free(buf);
        return -1;
    }
    uint8_t *ramg = buf + DUMP_HDR;
    uint8_t *ramdl = ramg + RAMG_SIZE;
    uint8_t *regs = ramdl + RAM_DL_SIZE;
    uint32_t crc = crc32_buf(ramg, RAMG_SIZE + RAM_DL_SIZE + REG_SIZE);
    if (crc != get32(buf + 52)) {
        fprintf(stderr, "play-sim: %s CRC mismatch (file %08X, computed %08X)\n",
                dump, get32(buf + 52), crc);
        free(buf);
        return -1;
    }

    emu_init();
    raw_mem_write(0, ramg, RAMG_SIZE);
    raw_mem_write(RAM_DL_BASE, ramdl, RAM_DL_SIZE);

    /* Apply the display/timing registers only.  The command pointers, REG_ID,
     * FRAMES/CLOCK and the CMDB/touch state are deliberately left alone. */
    static const uint16_t keep[] = {
        0x02C, 0x030, 0x034, 0x038, 0x03C, 0x040, 0x044, 0x048,
        0x04C, 0x050, 0x058, 0x05C, 0x060, 0x064, 0x068, 0x06C,
        0x070, 0x080, 0x084, 0x088, 0x098, 0x09C, 0x0D0, 0x0D4,
        0x100, 0x118,
    };
    for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++)
        raw_reg_write(REG_BASE + keep[i], replay_reg_value(regs, keep[i]));

    raw_reg_write(REG_CMD_WRITE, 0);
    raw_reg_write(REG_CMD_READ, 0);
    raw_reg_write(REG_DLSWAP, 2);

    uint32_t start = swaps;
    for (int i = 0; i < 2000 && swaps == start; i++)
        sim_sleep_us(1000);
    if (swaps == start) {
        fprintf(stderr, "play-sim: replay produced no swapped frame\n");
        free(buf);
        return -1;
    }

    uint32_t rgb[SIM_W * SIM_H];
    sim_display_front(rgb);
    int rc = sim_png_write(png, rgb, SIM_W, SIM_H, SIM_W);
    printf("replay %s -> %s  (%ux%u after REG_ROTATE=6)\n",
           dump, png, SIM_W, SIM_H);
    free(buf);
    return rc;
}
