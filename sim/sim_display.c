/* SPDX-License-Identifier: MIT */
/* play-sim: host implementation of the text page API.
 *
 * The board's hal_display.c talks to SPI2/DMA.  The simulator replaces the
 * EVE command writer (sim_eve.c), so a page here is just the same command
 * words the real driver sends: DLSTART, CLEAR, CMD_TEXT per line, DISPLAY,
 * SWAP.
 */
#include "play_hal.h"
#include "hal_eve_cmd.h"
#include <string.h>

#define CMD_DLSTART 0xFFFFFF00u
#define CMD_SWAP    0xFFFFFF01u
#define CLEAR       0x26000007u
#define CLEAR_COLOR 0x02000000u
#define COLOR_RGB   0x04000000u
#define CMD_TEXT    0xFFFFFF0Cu
#define FONT        20u

static void page_begin(uint32_t rgb)
{
    eve_cmdb_begin();
    eve_cmdb_word(CMD_DLSTART);
    eve_cmdb_word(CLEAR_COLOR | (rgb & 0xFFFFFFu));
    eve_cmdb_word(CLEAR);
    eve_cmdb_word(COLOR_RGB | 0xFFFFFFu);
}

static void page_end(void)
{
    eve_cmdb_word(0x00000000u);      /* DISPLAY */
    eve_cmdb_word(CMD_SWAP);
    eve_cmdb_end();
}

static void text_line(int x, int y, const char *s)
{
    eve_cmdb_word(CMD_TEXT);
    eve_cmdb_word(((uint32_t)(uint16_t)y << 16) | (uint16_t)x);
    eve_cmdb_word(FONT);
    eve_cmdb_str(s ? s : "");
}

void hal_display_lines(const char *lines[], int n)
{
    if (n <= 0) return;
    if (n > 10) n = 10;
    page_begin(0x000000u);
    for (int i = 0; i < n; i++) text_line(8, 6 + i * 26, lines[i]);
    page_end();
}

void hal_display_lines_bg(const char *lines[], int n, uint32_t rgb)
{
    if (n <= 0) return;
    if (n > 10) n = 10;
    page_begin(rgb);
    for (int i = 0; i < n; i++) text_line(8, 6 + i * 26, lines[i]);
    page_end();
}

void hal_display_message(const char *l1, const char *l2,
                         const char *l3, const char *l4)
{
    const char *lines[4] = { l1, l2, l3, l4 };
    hal_display_lines_bg(lines, 4, 0x101820u);
}

/* The selftest probes REG_ID/PCLK/swizzle and draws the video test page.
 * The rasteriser does not expose those registers; return expected values so
 * the test exercises the same branches, and keep the video test a no-op.
 * The bt8xxemu backend defines the real register read instead. */
#ifndef SIM_EVE_BT8XX
uint32_t hal_eve_read_reg(uint32_t addr)
{
    switch (addr) {
    case 0x302000u: return 0x7Cu;   /* REG_ID */
    case 0x302070u: return 9u;      /* REG_PCLK */
    case 0x302064u: return 2u;      /* REG_SWIZZLE */
    default: return 0u;
    }
}
#endif

void hal_video_display_test(void) { }
