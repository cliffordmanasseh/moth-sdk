/* SPDX-License-Identifier: MIT */
/* libplay: hal_eve_cmd -- writers for the EVE command processor.
 * Rules: only this file writes RAM_CMD/REG_CMD_* and REG_CMDB_*;
 *        stream with flow control
 * Public API: eve_cmd_begin(), eve_cmd_word(), eve_cmd_str(), eve_cmd_end()
 *             (RAM_CMD ring, used by hal_video.c); eve_cmdb_*() (REG_CMDB
 *             path, used by hal_ui.c, hal_display.c and fonts)
 *
 * eve_cmd_*: appends a display list at the coprocessor's REG_CMD_WRITE and
 * closes it by publishing the new write pointer.  RAM_CMD is a 4 KiB ring at
 * 0x308000.  A list may be larger than the ring: the writer publishes every
 * 1 KiB and never writes within 4 bytes of REG_CMD_READ.  begin() does a
 * bounded drain poll and returns busy; end() publishes and returns.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "hal_eve_cmd.h"
#include "mk66_regs.h"

#define EVE_REG_ID         0x302000u
#define EVE_REG_CMD_READ   0x3020F8u
#define EVE_REG_CMD_WRITE  0x3020FCu
#define EVE_REG_CMD_DL     0x302100u
#define EVE_REG_CPURESET   0x302020u
#define EVE_REG_CMDB_SPACE 0x302574u
#define EVE_RAM_CMD_SIZE   0x1000u

#define EVE_CMD_PUBLISH_BYTES     1024u
#define EVE_CMD_BEGIN_TIMEOUT_US  50000u
#define EVE_CMD_SPACE_TIMEOUT_US  50000u

#ifndef DWT_CYCCNT
#define DWT_DEMCR  (*(volatile uint32_t *)0xE000EDFCu)
#define DWT_CTRL   (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)
#endif

#define EVE_CMDB_BURST_WORDS 64u
#define EVE_CMDB_BURST_BYTES (EVE_CMDB_BURST_WORDS * 4u)

static uint16_t cmd_off;         /* next RAM_CMD byte, 0 .. 0xFFF */
static uint16_t cmd_published;   /* last REG_CMD_WRITE value */
static uint32_t cmd_bytes_total;
static uint32_t cmd_bytes_since_publish;
static uint32_t cmd_space;       /* free bytes at the last REG_CMD_READ */
static uint32_t cmd_start_cycles;
static int cmd_open;             /* RAM_CMD write frame is open */
static int cmd_active;           /* between begin and end */
static int cmd_error;            /* list is incomplete/busy */
static int cmd_ptr_logged;
static uint32_t cmd_spi_to0;     /* hal_spi2_timeouts snapshot at begin */

static int cmdb_active;
static uint32_t cmdb_space;      /* cached REG_CMDB_SPACE */
static uint32_t cmdb_bytes;
static uint32_t cmdb_spi_to0;
static uint8_t  cmdb_tx[3u + EVE_CMDB_BURST_BYTES];
static uint32_t cmdb_buf_bytes;

/* Overridden by hal_ui.c so resetting the command writer also drops dl_active
 * without forcing non-UI apps to link hal_ui.o. */
#ifndef HAL_UI_ON_CMD_RESET_OVERRIDE
__attribute__((weak)) void hal_ui_on_cmd_reset(void) { }
#endif

static hal_eve_cmd_status_t cmd_status;
volatile uint32_t hal_eve_cmd_faults;
volatile uint32_t hal_eve_cmd_dl_max;

static void cs_low(void)  { GPIOD->GPIOD_PCOR = (1u << 15); }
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

static void delay_ms(int ms)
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

static void put8(uint8_t b) { (void)hal_spi2_xfer(b); }

static void write_reg(uint32_t addr, uint32_t value)
{
    cs_low();
    put8((uint8_t)(0x80u | ((addr >> 16) & 0x0Fu)));
    put8((uint8_t)(addr >> 8));
    put8((uint8_t)addr);
    for (int i = 0; i < 4; i++)
        put8((uint8_t)(value >> (8 * i)));
    cs_high();
}

static void close_frame(void)
{
    if (cmd_open) {
        cs_high();
        cmd_open = 0;
    }
}

static void open_frame(void)
{
    cs_low();
    put8(0xB0);                              /* write RAM_CMD */
    put8((uint8_t)(0x80u | ((cmd_off >> 8) & 0x0Fu)));
    put8((uint8_t)(cmd_off & 0xFFu));
    cmd_open = 1;
}

/* Publish the current write pointer in its own CS frame.  The coprocessor
 * can then execute everything up to this offset while the host continues. */
static void publish_write(uint16_t off)
{
    off &= 0xFFFu;
    close_frame();
    cs_low();
    put8(0xB0); put8(0x20); put8(0xFC);
    put8((uint8_t)off);
    put8((uint8_t)(off >> 8));
    put8(0);
    put8(0);
    cs_high();
    cmd_published = off;
    cmd_bytes_since_publish = 0;
    cmd_status.publishes++;
    cmd_status.last_write = off;
    hal_debug_video[5] = off;
}

/* Append one byte, closing the SPI frame at the 4 KiB wrap and reopening it
 * at zero.  Writing across 0x1000 in one frame makes the EVE read stale RAM
 * after the last byte of RAM_CMD. */
static void put_byte(uint8_t b)
{
    if (cmd_off >= EVE_RAM_CMD_SIZE) {
        close_frame();
        cmd_off = 0;
        cmd_status.wraps++;
    }
    if (!cmd_open)
        open_frame();
    put8(b);
    cmd_off++;
}

static uint16_t read_cmd_read(void)
{
    uint16_t rd = (uint16_t)(hal_eve_read_reg(EVE_REG_CMD_READ) & 0xFFFu);
    cmd_status.last_read = rd;
    return rd;
}

static uint16_t read_cmd_write(void)
{
    return (uint16_t)(hal_eve_read_reg(EVE_REG_CMD_WRITE) & 0xFFFu);
}

/* FT81x guide 5.6 fault recovery: hold the coprocessor in reset, clear the
 * command pointers and display-list offset, then release.  Only faults and
 * explicit reset call this; a merely busy ring is never reset here. */
static void eve_cmd_recover(void)
{
    close_frame();
    write_reg(EVE_REG_CPURESET, 1);
    delay_ms(5);
    write_reg(EVE_REG_CMD_READ, 0);
    write_reg(EVE_REG_CMD_WRITE, 0);
    write_reg(EVE_REG_CMD_DL, 0);
    delay_ms(5);
    write_reg(EVE_REG_CPURESET, 0);
    delay_ms(10);

    /* Escalate: CPURESET only resets the coprocessor.  If the register file
     * or display config is gone (REG_ID != 0x7C), run the full PD_N bring-up. */
    {
        uint32_t id = hal_eve_read_reg(EVE_REG_ID);
        if ((id & 0xFFu) != 0x7Cu)
            (void)hal_display_recover();
    }

    cmd_off = 0;
    cmd_published = 0;
    cmd_active = 0;
    cmd_error = 0;
    cmd_bytes_since_publish = 0;
    cmd_bytes_total = 0;
    cmd_status.faults++;
    hal_eve_cmd_faults++;
    hal_debug_sd[15]++;                   /* command-processor resets */
}

/* Free bytes in the ring, reserving 4 bytes before REG_CMD_READ.  Returns
 * 0xFFFFFFFF when the read pointer reports the 0xFFF fault. */
static uint32_t cmd_free(void)
{
    uint16_t rd = read_cmd_read();
    if (rd == 0xFFFu)
        return 0xFFFFFFFFu;
    uint16_t wr = (uint16_t)(cmd_off & 0xFFFu);
    uint32_t used = (uint32_t)((uint16_t)(wr - rd) & 0xFFFu);
    if (used > EVE_RAM_CMD_SIZE - 4u)
        return 0;
    return EVE_RAM_CMD_SIZE - 4u - used;
}

/* Wait until the ring has room for one word.  If there are unpublished bytes,
 * publish them first so the coprocessor can start consuming.  The wait is a
 * bounded DWT deadline, not a sleep loop. */
static int cmd_wait_space(uint32_t need)
{
    uint32_t t0 = DWT_CYCCNT;

    /* REG_CMD_READ is a register read: the RAM_CMD write frame must be
     * closed first.  put_byte() reopens it at cmd_off after the check. */
    close_frame();

    for (;;) {
        uint32_t free = cmd_free();
        if (free == 0xFFFFFFFFu) {
            cmd_error = 1;
            cmd_status.error = 1;
            return -1;                    /* next begin recovers + counts */
        }
        if (free >= need) {
            cmd_space = free;
            return 0;
        }

        if (cmd_off != cmd_published)
            publish_write(cmd_off);

        if ((uint32_t)(DWT_CYCCNT - t0) >= EVE_CMD_SPACE_TIMEOUT_US * 180u) {
            cmd_status.busy++;
            cmd_error = 1;
            cmd_status.error = 1;
            return -1;
        }
    }
}

int eve_cmd_begin(void)
{
    if (cmd_active)
        (void)eve_cmd_end();

    hal_eve_busy_enter();
    cmd_error = 0;
    cmd_status.error = 0;

    uint16_t rd = read_cmd_read();
    uint16_t wr = read_cmd_write();
    if (rd == 0xFFFu || wr == 0xFFFu) {
        eve_cmd_recover();
        rd = 0;
        wr = 0;
    }

    /* Bounded drain poll: no 100 ms sleep, and no coprocessor reset just
     * because the previous list is still running. */
    uint32_t t0 = DWT_CYCCNT;
    while ((rd & 0xFFFu) != (wr & 0xFFFu)) {
        if ((uint32_t)(DWT_CYCCNT - t0) >= EVE_CMD_BEGIN_TIMEOUT_US * 180u) {
            cmd_status.busy++;
            cmd_active = 0;
            cmd_error = 1;
            cmd_status.active = 0;
            cmd_status.error = 1;
            hal_eve_busy_leave();
            return -1;
        }
        rd = read_cmd_read();
        if (rd == 0xFFFu) {
            eve_cmd_recover();
            rd = 0;
            wr = 0;
            break;
        }
    }

    cmd_off = (uint16_t)(wr & 0xFFCu);
    cmd_published = cmd_off;
    cmd_bytes_total = 0;
    cmd_bytes_since_publish = 0;
    cmd_space = cmd_free();
    if (cmd_space == 0xFFFFFFFFu) {
        cmd_space = 0;
        cmd_error = 1;
        cmd_active = 0;
        cmd_status.active = 0;
        cmd_status.error = 1;
        hal_eve_busy_leave();
        return -1;
    }
    cmd_start_cycles = DWT_CYCCNT;
    cmd_spi_to0 = hal_spi2_timeouts;
    cmd_active = 1;
    cmd_error = 0;
    cmd_open = 0;
    cmd_status.active = 1;
    cmd_status.error = 0;
    cmd_status.off = cmd_off;
    cmd_status.published = cmd_published;

    if (!cmd_ptr_logged) {
        hal_debug_video[8] = rd;
        hal_debug_video[9] = wr;
        cmd_ptr_logged = 1;
    }
    return 0;
}

void eve_cmd_word(uint32_t word)
{
    if (!cmd_active) {
        if (cmd_error)
            return;                       /* do not retry begin for every word */
        if (eve_cmd_begin() != 0)
            return;
    }
    if (cmd_error)
        return;
    if (hal_spi2_timeouts != cmd_spi_to0) {
        cmd_error = 1;
        cmd_status.error = 1;
        return;
    }

    if (cmd_space < 4u) {
        if (cmd_wait_space(4u) != 0)
            return;
    }

    put_byte((uint8_t)word);
    put_byte((uint8_t)(word >> 8));
    put_byte((uint8_t)(word >> 16));
    put_byte((uint8_t)(word >> 24));

    if (cmd_space >= 4u)
        cmd_space -= 4u;
    cmd_bytes_total += 4u;
    cmd_bytes_since_publish += 4u;
    cmd_status.off = cmd_off;

    /* Publish at least every 1 KiB, as the coprocessor executes the prefix. */
    if (cmd_bytes_since_publish >= EVE_CMD_PUBLISH_BYTES)
        publish_write(cmd_off);
}

void eve_cmd_str(const char *s)
{
    uint32_t n = 0;
    uint32_t padded;

    if (!cmd_active) {
        if (cmd_error)
            return;
        if (eve_cmd_begin() != 0)
            return;
    }
    if (cmd_error)
        return;

    if (!s)
        s = "";
    while (s[n] && n < 255u)
        n++;

    /* Include the NUL terminator and pad with zeros to a 32-bit boundary. */
    padded = (n + 1u + 3u) & ~3u;
    for (uint32_t i = 0; i < padded; i += 4) {
        uint32_t w = 0;
        for (uint32_t j = 0; j < 4u; j++) {
            uint32_t k = i + j;
            if (k < n)
                w |= (uint32_t)(uint8_t)s[k] << (8u * j);
        }
        eve_cmd_word(w);
    }
}

int eve_cmd_end(void)
{
    if (!cmd_active)
        return cmd_error ? -1 : 0;

    if (cmd_error || hal_spi2_timeouts != cmd_spi_to0) {
        close_frame();
        cmd_active = 0;
        cmd_status.active = 0;
        cmd_status.error = 1;
        if (hal_spi2_timeouts != cmd_spi_to0)
            cmd_status.busy++;
        hal_eve_busy_leave();
        return -1;
    }

    if (cmd_off != cmd_published)
        publish_write(cmd_off);
    if (hal_spi2_timeouts != cmd_spi_to0) {
        /* The publish frame itself can time out; do not report success with
         * a REG_CMD_WRITE value the EVE may not have accepted. */
        close_frame();
        cmd_active = 0;
        cmd_status.active = 0;
        cmd_status.error = 1;
        cmd_status.busy++;
        hal_eve_busy_leave();
        return -1;
    }
    close_frame();

    cmd_active = 0;
    uint32_t us = (uint32_t)((DWT_CYCCNT - cmd_start_cycles) / 180u);
    cmd_status.active = 0;
    cmd_status.off = cmd_off;
    cmd_status.published = cmd_published;
    cmd_status.last_bytes = cmd_bytes_total;
    cmd_status.last_write_us = us;
    if (us > cmd_status.max_write_us)
        cmd_status.max_write_us = us;

    /* One read for the debug block; the actual drain belongs to the next
     * begin(), which polls with a bounded timeout. */
    cmd_status.last_read = read_cmd_read();
    cmd_status.last_write = cmd_published;
    cmd_status.last_dl = hal_eve_read_reg(EVE_REG_CMD_DL);
    if (cmd_status.last_dl > cmd_status.max_dl)
        cmd_status.max_dl = cmd_status.last_dl;
    if (cmd_status.last_dl > hal_eve_cmd_dl_max)
        hal_eve_cmd_dl_max = cmd_status.last_dl;
    hal_debug_video[4] = cmd_status.last_read;
    hal_debug_video[5] = cmd_status.last_write;
    hal_eve_busy_leave();
    return 0;
}

void eve_cmd_engine_reset(void)
{
    int was_cmd = cmd_active;
    int was_cmdb = cmdb_active;

    hal_eve_busy_enter();
    close_frame();
    write_reg(EVE_REG_CPURESET, 1);
    delay_ms(5);
    write_reg(EVE_REG_CMD_READ, 0);
    write_reg(EVE_REG_CMD_WRITE, 0);
    write_reg(EVE_REG_CMD_DL, 0);
    delay_ms(5);
    write_reg(EVE_REG_CPURESET, 0);
    delay_ms(10);
    cmd_off = 0;
    cmd_published = 0;
    cmd_active = 0;
    cmd_error = 0;
    cmd_bytes_since_publish = 0;
    cmd_bytes_total = 0;
    cmd_space = 0;
    cmdb_active = 0;
    cmdb_space = 0;
    cmdb_bytes = 0;
    cmdb_buf_bytes = 0;
    cmd_status.active = 0;
    cmd_status.error = 0;
    cmd_status.off = 0;
    cmd_status.published = 0;
    hal_ui_on_cmd_reset();
    if (was_cmd) hal_eve_busy_leave();
    if (was_cmdb) hal_eve_busy_leave();
    hal_eve_busy_leave();
}

void eve_cmd_reset(void)
{
    int was_cmd = cmd_active;
    int was_cmdb = cmdb_active;

    close_frame();
    cmd_off = 0;
    cmd_published = 0;
    cmd_open = 0;
    cmd_active = 0;
    cmd_error = 0;
    cmd_bytes_since_publish = 0;
    cmd_bytes_total = 0;
    cmd_ptr_logged = 0;
    cmdb_active = 0;
    cmdb_space = 0;
    cmdb_bytes = 0;
    cmdb_buf_bytes = 0;
    cmd_status.active = 0;
    cmd_status.error = 0;
    cmd_status.off = 0;
    cmd_status.published = 0;
    hal_ui_on_cmd_reset();
    if (was_cmd) hal_eve_busy_leave();
    if (was_cmdb) hal_eve_busy_leave();
}

static uint32_t read_cmdb_space(void)
{
    uint32_t s = hal_eve_read_reg(EVE_REG_CMDB_SPACE);
    cmd_status.cmdb_space = s;
    cmd_status.cmdb_ok = (s <= EVE_RAM_CMD_SIZE) ? 1u : 0u;
    return s;
}

int eve_cmd_idle(void)
{
    uint16_t rd = read_cmd_read();
    uint16_t wr = read_cmd_write();
    if (rd == 0xFFFu)
        return -1;
    return ((rd & 0xFFFu) == (wr & 0xFFFu)) ? 1 : 0;
}

int eve_cmd_cmdb_available(void)
{
    return (read_cmdb_space() <= EVE_RAM_CMD_SIZE) ? 1 : 0;
}

int eve_cmdb_begin(void)
{
    if (cmdb_active)
        (void)eve_cmdb_end();

    hal_eve_busy_enter();
    uint32_t space = read_cmdb_space();
    if (space > EVE_RAM_CMD_SIZE) {
        cmd_status.busy++;
        cmd_status.error = 1;
        hal_eve_busy_leave();
        return -1;
    }
    if (read_cmd_read() == 0xFFFu) {
        eve_cmd_recover();
        space = read_cmdb_space();
        if (space > EVE_RAM_CMD_SIZE) {
            cmd_status.busy++;
            cmd_status.error = 1;
            hal_eve_busy_leave();
            return -1;
        }
    }

    cmdb_space = space;
    cmdb_bytes = 0;
    cmdb_buf_bytes = 0;
    cmdb_active = 1;
    cmdb_spi_to0 = hal_spi2_timeouts;
    cmd_start_cycles = DWT_CYCCNT;
    cmd_status.error = 0;
    cmd_status.active = 1;
    return 0;
}

static int cmdb_ensure(uint32_t need)
{
    uint32_t t0 = DWT_CYCCNT;
    for (;;) {
        if (cmdb_space >= need)
            return 0;
        uint32_t s = read_cmdb_space();
        if (s > EVE_RAM_CMD_SIZE) {
            cmd_status.busy++;
            cmd_status.error = 1;
            return -1;
        }
        if (s >= need) {
            cmdb_space = s;
            return 0;
        }
        if ((uint32_t)(DWT_CYCCNT - t0) >= EVE_CMD_SPACE_TIMEOUT_US * 180u) {
            cmd_status.busy++;
            cmd_status.error = 1;
            return -1;
        }
    }
}

static int cmdb_flush(void)
{
    uint32_t off = 0u;
    while (off < cmdb_buf_bytes) {
        uint32_t rem = cmdb_buf_bytes - off;
        if (cmd_status.error) {
            cmdb_buf_bytes = 0u;
            return -1;
        }
        if (hal_spi2_timeouts != cmdb_spi_to0) {
            cmd_status.busy++;
            cmd_status.error = 1;
            cmdb_buf_bytes = 0u;
            return -1;
        }
        if (cmdb_ensure(4u) != 0) {
            cmdb_buf_bytes = 0u;
            return -1;
        }
        if (hal_spi2_timeouts != cmdb_spi_to0) {
            cmd_status.busy++;
            cmd_status.error = 1;
            cmdb_buf_bytes = 0u;
            return -1;
        }
        uint32_t chunk = cmdb_space & ~3u;
        if (chunk > rem) chunk = rem;
        if (chunk == 0u) {
            cmd_status.busy++;
            cmd_status.error = 1;
            cmdb_buf_bytes = 0u;
            return -1;
        }
        /* For off > 0, bytes cmdb_tx[off..off+2] were already sent in the
         * previous burst, so staging the 3-byte REG_CMDB_WRITE header right
         * before cmdb_tx[3+off..] avoids any extra copy. */
        uint8_t *p = &cmdb_tx[off];
        p[0] = 0xB0u;
        p[1] = 0x25u;
        p[2] = 0x78u;
        cs_low();
        int rc = hal_spi2_write_buf(p, 3u + chunk);
        cs_high();
        if (rc != 0 || hal_spi2_timeouts != cmdb_spi_to0) {
            cmd_status.busy++;
            cmd_status.error = 1;
            cmdb_buf_bytes = 0u;
            return -1;
        }
        cmdb_space -= chunk;
        off += chunk;
    }
    cmdb_buf_bytes = 0u;
    return 0;
}

void eve_cmdb_word(uint32_t word)
{
    if (!cmdb_active) {
        if (cmd_status.error)
            return;
        if (eve_cmdb_begin() != 0)
            return;
    }
    if (cmd_status.error)
        return;
    if (hal_spi2_timeouts != cmdb_spi_to0) {
        cmd_status.busy++;
        cmd_status.error = 1;
        cmdb_buf_bytes = 0u;
        return;
    }
    if (cmdb_buf_bytes + 4u > EVE_CMDB_BURST_BYTES) {
        if (cmdb_flush() != 0)
            return;
    }

    uint8_t *dst = &cmdb_tx[3u + cmdb_buf_bytes];
    dst[0] = (uint8_t)word;
    dst[1] = (uint8_t)(word >> 8);
    dst[2] = (uint8_t)(word >> 16);
    dst[3] = (uint8_t)(word >> 24);
    cmdb_buf_bytes += 4u;
    cmdb_bytes += 4u;
    cmd_status.off = cmdb_bytes;
}

void eve_cmdb_write_burst(const uint32_t *words, uint32_t n)
{
    if (words == 0 || n == 0u)
        return;
    for (uint32_t i = 0u; i < n; i++) {
        eve_cmdb_word(words[i]);
        if (cmd_status.error)
            return;
    }
}

void eve_cmdb_str(const char *s)
{
    uint32_t n = 0;
    uint32_t padded;

    if (!cmdb_active) {
        if (cmd_status.error)
            return;
        if (eve_cmdb_begin() != 0)
            return;
    }
    if (cmd_status.error)
        return;

    if (!s)
        s = "";
    while (s[n] && n < 255u)
        n++;
    padded = (n + 1u + 3u) & ~3u;
    for (uint32_t i = 0; i < padded; i += 4) {
        uint32_t w = 0;
        for (uint32_t j = 0; j < 4u; j++) {
            uint32_t k = i + j;
            if (k < n)
                w |= (uint32_t)(uint8_t)s[k] << (8u * j);
        }
        eve_cmdb_word(w);
    }
}

int eve_cmdb_end(void)
{
    if (!cmdb_active)
        return cmd_status.error ? -1 : 0;
    if (!cmd_status.error && cmdb_buf_bytes > 0u)
        (void)cmdb_flush();
    else
        cmdb_buf_bytes = 0u;
    cmdb_active = 0;
    cmd_status.active = 0;
    if (cmd_status.error || hal_spi2_timeouts != cmdb_spi_to0) {
        if (hal_spi2_timeouts != cmdb_spi_to0)
            cmd_status.busy++;
        cmd_status.error = 1;
        hal_eve_busy_leave();
        return -1;
    }

    uint32_t us = (uint32_t)((DWT_CYCCNT - cmd_start_cycles) / 180u);
    cmd_status.last_bytes = cmdb_bytes;
    cmd_status.last_write_us = us;
    if (us > cmd_status.max_write_us)
        cmd_status.max_write_us = us;
    cmd_status.last_read = read_cmd_read();
    cmd_status.last_write = read_cmd_write();
    cmd_status.last_dl = hal_eve_read_reg(EVE_REG_CMD_DL);
    if (cmd_status.last_dl > cmd_status.max_dl)
        cmd_status.max_dl = cmd_status.last_dl;
    if (cmd_status.last_dl > hal_eve_cmd_dl_max)
        hal_eve_cmd_dl_max = cmd_status.last_dl;
    hal_eve_busy_leave();
    return 0;
}

int eve_cmdb_wait_idle(uint32_t timeout_us)
{
    uint32_t t0 = DWT_CYCCNT;
    for (;;) {
        uint16_t rd = read_cmd_read();
        uint16_t wr = read_cmd_write();
        if (rd == 0xFFFu)
            return -1;
        if ((rd & 0xFFFu) == (wr & 0xFFFu)) {
            cmd_status.last_dl = hal_eve_read_reg(EVE_REG_CMD_DL);
            if (cmd_status.last_dl > cmd_status.max_dl)
                cmd_status.max_dl = cmd_status.last_dl;
            if (cmd_status.last_dl > hal_eve_cmd_dl_max)
                hal_eve_cmd_dl_max = cmd_status.last_dl;
            return 0;
        }
        if ((uint32_t)(DWT_CYCCNT - t0) >= timeout_us * 180u)
            return -1;
    }
}

int eve_cmd_wait_idle(uint32_t timeout_us)
{
    uint32_t t0 = DWT_CYCCNT;
    for (;;) {
        uint16_t rd = read_cmd_read();
        if (rd == 0xFFFu)
            return -1;
        if ((rd & 0xFFFu) == (cmd_published & 0xFFFu)) {
            cmd_status.last_dl = hal_eve_read_reg(EVE_REG_CMD_DL);
            if (cmd_status.last_dl > cmd_status.max_dl)
                cmd_status.max_dl = cmd_status.last_dl;
            if (cmd_status.last_dl > hal_eve_cmd_dl_max)
                hal_eve_cmd_dl_max = cmd_status.last_dl;
            return 0;
        }
        if ((uint32_t)(DWT_CYCCNT - t0) >= timeout_us * 180u)
            return -1;
    }
}

void hal_eve_cmd_get_status(hal_eve_cmd_status_t *out)
{
    if (!out)
        return;
    *out = cmd_status;
    out->active = (uint32_t)(cmd_active || cmdb_active);
    out->error = (uint32_t)(cmd_error || cmd_status.error);
    out->off = cmd_off;
    out->published = cmd_published;
}

void hal_eve_cmd_clear_status(void)
{
    cmd_status.faults = 0;
    cmd_status.busy = 0;
    cmd_status.publishes = 0;
    cmd_status.wraps = 0;
    cmd_status.last_bytes = 0;
    cmd_status.last_write_us = 0;
    cmd_status.max_write_us = 0;
    cmd_status.last_read = 0;
    cmd_status.last_write = 0;
    cmd_status.last_dl = 0;
    cmd_status.max_dl = 0;
    cmd_status.cmdb_space = 0;
    cmd_status.cmdb_ok = 0;
    cmd_status.active = (uint32_t)(cmd_active || cmdb_active);
    cmd_status.error = (uint32_t)cmd_error;
    cmd_status.off = cmd_off;
    cmd_status.published = cmd_published;
    hal_eve_cmd_faults = 0;
    hal_eve_cmd_dl_max = 0;
}
