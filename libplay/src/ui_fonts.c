/* SPDX-License-Identifier: MIT */
/* libplay: ui_fonts
 *
 * Rules: fixed RAM_G bases; upload once after hal_display_init()
 * Public API: hal_ui_fonts_init()
 */
/* ui_fonts.c -- the built-in UI fonts and kanji atlas, uploaded to RAM_G.
 *
 * tools/eve_font.py converts the SIL OFL fonts to EVE 148-byte
 * font blocks (L4, ASCII 32..126).  tools/kanji_atlas.py makes one row of 13
 * L8 128x128 cells.  The binaries are linked into this object with objcopy,
 * so only a UI app that calls hal_ui_fonts_init() carries the ~290 KiB.
 *
 * RAM_G map:
 *   0x00050000 Archivo Black 28   (HAL_UI_FONT_TITLE)
 *   0x0005B000 Archivo Black 18   (HAL_UI_FONT_HEAD)
 *   0x00060000 Space Mono 16      (HAL_UI_FONT_BODY)
 *   0x00064000 Space Mono 12      (HAL_UI_FONT_SMALL)
 *   0x00068000 Space Mono 10      (HAL_UI_FONT_TINY)
 *   0x00070000 kanji atlas, 13 * 128 * 128 L8 (ends 0xA4000)
 *
 * An app can load its own OFL font block above the kanji with
 * hal_ui_font_load(); 0xA4000 is the first free base.  assets/fonts/
 * archivo48_digits.eve is the digits-only 48 px example (first=48).
 */
#include "hal_ui.h"
#include "play_hal.h"

extern const uint8_t font_archivo28_start[], font_archivo28_end[];
extern const uint8_t font_archivo18_start[], font_archivo18_end[];
extern const uint8_t font_space16_start[], font_space16_end[];
extern const uint8_t font_space12_start[], font_space12_end[];
extern const uint8_t font_space10_start[], font_space10_end[];
extern const uint8_t font_kanji128_start[], font_kanji128_end[];

static uint32_t font_len(const uint8_t *start, const uint8_t *end)
{
    return (uint32_t)(end - start);
}

static void upload_font(int handle, uint32_t base,
                        const uint8_t *start, const uint8_t *end)
{
    if (hal_display_upload_ramg(base, start, font_len(start, end)) == 0)
        hal_ui_font_note(handle, base, 32);
}

void hal_ui_fonts_init(void)
{
    /* Upload only.  CMD_SETFONT2 is emitted by hal_ui_begin() inside the
     * current display list; sending it here (outside a DL) never binds. */
    upload_font(HAL_UI_FONT_TITLE, 0x00050000u,
                font_archivo28_start, font_archivo28_end);
    upload_font(HAL_UI_FONT_HEAD, 0x0005B000u,
                font_archivo18_start, font_archivo18_end);
    upload_font(HAL_UI_FONT_BODY, 0x00060000u,
                font_space16_start, font_space16_end);
    upload_font(HAL_UI_FONT_SMALL, 0x00064000u,
                font_space12_start, font_space12_end);
    upload_font(HAL_UI_FONT_TINY, 0x00068000u,
                font_space10_start, font_space10_end);

    /* The kanji atlas is a plain RAM_G block, not a font handle. */
    (void)hal_display_upload_ramg(HAL_UI_KANJI_BASE, font_kanji128_start,
                                  font_len(font_kanji128_start,
                                           font_kanji128_end));
}
