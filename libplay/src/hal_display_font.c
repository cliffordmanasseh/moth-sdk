/* SPDX-License-Identifier: MIT */
/* libplay: hal_display_font
 *
 * Rules: RAM_G upload only; CMD_SETFONT2 through hal_eve_cmd
 * Public API: hal_display_upload_ramg(), hal_display_set_font()
 */
/* hal_display_font.c -- the RAM_G font upload path.
 *
 * Kept separate from hal_display.c so non-UI apps do not link the UI font
 * code.  It uses the same SPI2 byte transport (hal_spi2_xfer) and EVE CS#
 * (PD15) as hal_display.c; only UI apps link this object.
 *
 * Every upload is verified by reading RAM_G back and comparing a CRC-32 the
 * MCU computes from the source.  A mismatch retries once through a slow path:
 * SPI2 idle first, 64-byte CS frames, and a CS-high gap measured with
 * hal_micros() rather than a cycle-count loop.  The 0x42 reply carries the
 * retry/failure counters.
 */
#include "play_hal.h"
#include "hal_ui.h"
#include "mk66_regs.h"
#include "hal_eve_cmd.h"
#include "hal_timer.h"
#include "hal_display_upload_check.h"

#define UPLOAD_SLOW_CHUNK 64u

static void cs_low(void)  { GPIOD->GPIOD_PCOR = (1u << 15); }

static void cs_high(void)
{
    GPIOD->GPIOD_PSOR = (1u << 15);
    for (volatile int i = 0; i < 20; i++) { }   /* short CS-high gap, fast path */
}

/* Slow-path CS high: the datasheet minimum is a time, not a loop count.
 * hal_micros() is the SysTick/DWT timer; one call already costs more than
 * 1 us on this part, so this also documents the guarantee. */
static void cs_high_timer(void)
{
    GPIOD->GPIOD_PSOR = (1u << 15);
    uint32_t t0 = (uint32_t)hal_micros();
    while ((uint32_t)hal_micros() - t0 < 1u) { }
}

static int upload_frame(uint32_t addr, const uint8_t *p, uint32_t len,
                        uint32_t pad, int slow)
{
    uint32_t to0 = hal_spi2_timeouts;

    uint8_t h = (uint8_t)(0x80u | ((addr >> 16) & 0x0Fu));
    hal_eve_busy_enter();
    cs_low();
    (void)hal_spi2_xfer(h);
    (void)hal_spi2_xfer((uint8_t)(addr >> 8));
    (void)hal_spi2_xfer((uint8_t)addr);
    for (uint32_t i = 0; i < len; i++) (void)hal_spi2_xfer(p[i]);
    for (uint32_t i = 0; i < pad; i++) (void)hal_spi2_xfer(0);
    if (slow)
        cs_high_timer();
    else
        cs_high();
    hal_eve_busy_leave();

    return hal_spi2_timeouts == to0 ? 0 : -1;
}

int hal_display_upload_ramg_raw(uint32_t addr, const void *data, uint32_t len,
                                int slow)
{
    const uint8_t *p = (const uint8_t *)data;
    if (p == 0 || len == 0 || addr >= 0x00100000u ||
        len > 0x00100000u - addr)
        return -1;

    uint32_t pad = (4u - (len & 3u)) & 3u;
    if (pad > 0x00100000u - addr - len)
        pad = 0;                            /* no room for the pad bytes */

    if (!slow)
        return upload_frame(addr, p, len, pad, 0);

    for (uint32_t off = 0; off < len; off += UPLOAD_SLOW_CHUNK) {
        uint32_t n = len - off;
        if (n > UPLOAD_SLOW_CHUNK) n = UPLOAD_SLOW_CHUNK;
        if (hal_display_bus_recover() != 0)
            return -1;
        uint32_t chunk_pad = (off + n == len) ? pad : 0u;
        if (upload_frame(addr + off, p + off, n, chunk_pad, 1) != 0)
            return -1;
    }
    return hal_display_bus_recover();
}

int hal_display_upload_ramg(uint32_t addr, const void *data, uint32_t len)
{
    return hal_upload_checked(addr, data, len, hal_display_upload_ramg_raw);
}

/* Emit CMD_SETFONT2 into the current display list.  The caller must have
 * hal_ui_begin()/an open CMDB frame; outside a DL the command never reaches
 * a rendered list, so it is refused here. */
void hal_display_set_font(uint32_t handle, uint32_t addr, uint32_t first)
{
    if (!hal_ui_dl_active())
        return;
    eve_cmdb_word(0xFFFFFF3Bu);       /* CMD_SETFONT2 */
    eve_cmdb_word(handle);
    eve_cmdb_word(addr);
    eve_cmdb_word(first);
}
