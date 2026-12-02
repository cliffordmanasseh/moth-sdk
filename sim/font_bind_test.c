/* SPDX-License-Identifier: MIT */
/* font_bind_test.c -- host test for the font-handle and binding API.
 *
 *   make SIM_EVE=bt8xxemu EVE_EMU_ROOT=<dir> sim-font-bind
 *
 * Loads Space Mono 16 at handles 1, 7, 14 and 26 (low, middle and high
 * handles), refuses the reserved handle 15, binds inside the DL, and draws a
 * native ROM-font string on handle 30 next to the custom ones.  main()
 * returns the result; play-sim waits for it (sim_app_finite).
 */
#include "hal_ui.h"
#include "play_hal.h"
#include "sim.h"

#include <stdio.h>
#include <string.h>

extern const uint8_t font_space16_start[], font_space16_end[];

#define BASE1 0x000E8000u
#define BASE7 0x000EC000u
#define BASE14 0x000F0000u
#define BASE26 0x000F4000u

const int sim_app_finite = 1;

static uint8_t block[16384];

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int load_at(int handle, uint32_t base)
{
    uint32_t len = (uint32_t)(font_space16_end - font_space16_start);
    if (len > sizeof block)
        return -1;
    memcpy(block, font_space16_start, len);
    put32(block + 0x90, base + 0x94);       /* absolute glyph pointer */
    return hal_ui_font_load(handle, base, block, len, 32);
}

int main(void)
{
    int bad = 0;

    if (load_at(1, BASE1) != 0) bad = 1;
    if (load_at(7, BASE7) != 0) bad = 1;
    if (load_at(14, BASE14) != 0) bad = 1;
    if (load_at(26, BASE26) != 0) bad = 1;

    /* Handle 15 is the coprocessor scratch; it must be refused. */
    if (load_at(HAL_UI_FONT_RESERVED, BASE1) != -1) bad = 1;

    /* No display list: the bind must be refused. */
    if (hal_ui_font_bind(1) != -1) bad = 1;

    hal_ui_begin(0x000000);
    if (hal_ui_font_bind(1) != 0) bad = 1;

    if (!sim_eve_bt8xx_font_bound(1) ||
        !sim_eve_bt8xx_font_bound(7) ||
        !sim_eve_bt8xx_font_bound(14) ||
        !sim_eve_bt8xx_font_bound(26))
        bad = 1;

    /* Handle 30 is left as a ROM font.  It must not be bound by the SDK. */
    if (sim_eve_bt8xx_font_bound(30)) bad = 1;

    hal_ui_text(8, 10, 1, 0xFFFFFF, "ONE");
    hal_ui_text(8, 40, 7, 0xFFFFFF, "SEVEN");
    hal_ui_text(8, 70, 14, 0xFFFFFF, "FOURTEEN");
    hal_ui_text(8, 100, 26, 0xFFFFFF, "TWENTYSIX");
    hal_ui_text(8, 140, 30, 0xFFC533, "ROM 30");
    hal_ui_end();

    uint32_t s = sim_display_swaps();
    for (int i = 0; i < 2000 && sim_display_swaps() == s; i++)
        sim_sleep_us(1000);

    printf("font-bind: %s (bound 1/7/14/26=%d/%d/%d/%d rom30=%d)\n",
           bad ? "FAIL" : "PASS",
           sim_eve_bt8xx_font_bound(1), sim_eve_bt8xx_font_bound(7),
           sim_eve_bt8xx_font_bound(14), sim_eve_bt8xx_font_bound(26),
           sim_eve_bt8xx_font_bound(30));
    fflush(stdout);
    return bad ? 1 : 0;
}
