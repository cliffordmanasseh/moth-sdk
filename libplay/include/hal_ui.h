/* SPDX-License-Identifier: MIT */
/* libplay: hal_ui -- small EVE display-list toolkit.
 * Rules: EVE command path only; the UI never touches SPI2 directly
 * Public API: hal_ui_begin(), hal_ui_end(), hal_ui_rect(), hal_ui_line(),
 *             hal_ui_polygon(), hal_ui_text(), hal_ui_bitmap(),
 *             hal_ui_kanji(), hal_ui_fonts_init(), hal_ui_font_load(),
 *             hal_ui_theme()
 */
#pragma once

#include <stdint.h>

/* Built-in font handles (CMD_SETFONT2).  EVE VERTEX2II carries five handle
 * bits, so handles are 0..31.  These five are uploaded by
 * hal_ui_fonts_init() at the fixed RAM_G bases below. */
#define HAL_UI_FONT_TITLE 16      /* Archivo Black 28, base 0x00050000 */
#define HAL_UI_FONT_HEAD  17      /* Archivo Black 18, base 0x0005B000 */
#define HAL_UI_FONT_BODY  18      /* Space Mono 16,    base 0x00060000 */
#define HAL_UI_FONT_SMALL 19      /* Space Mono 12,    base 0x00064000 */
#define HAL_UI_FONT_TINY  20      /* Space Mono 10,    base 0x00068000 */

/* CMD_SETFONT2 accepts 0..31.  Handle 15 is the coprocessor scratch and must
 * not be used.  The built-ins above use 16..20; 0..14 and 21..31 are free
 * for application fonts.  Handles 16..31 stay ROM
 * fonts unless a custom block is bound to that handle. */
#define HAL_UI_FONT_RESERVED   15
#define HAL_UI_FONT_CUSTOM_MIN 0
#define HAL_UI_FONT_CUSTOM_MAX 31
#define HAL_UI_RAM_G_END 0x00100000u

#define HAL_UI_KANJI_BASE  0x00070000u
#define HAL_UI_KANJI_CELL  128
#define HAL_UI_KANJI_COUNT 13

typedef struct {
    uint32_t bg;
    uint32_t panel;
    uint32_t acc;
    uint32_t text;
    uint32_t ptext;
    uint32_t ink;
} hal_ui_theme_t;

const hal_ui_theme_t *hal_ui_theme(int index);   /* 0 blue, 1 red, 2 yellow, 3 ink */

void hal_ui_fonts_init(void);                    /* upload the fixed fonts + kanji atlas */

/* Upload an application EVE font block (tools/eve_font.py) at a free RAM_G
 * base and remember it for a later bind.  This does NOT send CMD_SETFONT2:
 * a SETFONT2 outside a display list never reaches a rendered DL.  Call
 * hal_ui_font_bind() inside hal_ui_begin()/hal_ui_end(); hal_ui_begin()
 * also calls hal_ui_font_bind_all() automatically.  If you load a font while
 * a DL is already open, call hal_ui_font_bind(handle) before drawing with it.
 *
 * `first` is 32 for full ASCII or 48 for a digits-only block.  Returns 0 on
 * success, -1 on a bad handle/base/block, -2 when the RAM_G upload still
 * fails its CRC after the slow retry. */
int hal_ui_font_load(int handle, uint32_t base, const void *block,
                     uint32_t len, uint32_t first);

/* 1 while a display list is open between hal_ui_begin() and hal_ui_end(). */
int  hal_ui_dl_active(void);

/* Record a font block for binding.  Used by hal_ui_fonts_init(); apps should
 * normally use hal_ui_font_load(). */
void hal_ui_font_note(int handle, uint32_t base, uint32_t first);

/* Emit CMD_SETFONT2 for one font / every recorded font inside the current
 * display list.  Returns 0, or -1 if the handle is unknown or no DL is open.
 * Fonts must be bound in every DL; hal_ui_begin() does bind_all for you. */
int  hal_ui_font_bind(int handle);
void hal_ui_font_bind_all(void);

void hal_ui_begin(uint32_t bg);
void hal_ui_end(void);
void hal_ui_abort(void);
void hal_ui_rect(int x0, int y0, int x1, int y1, uint32_t rgb);
void hal_ui_line(int x0, int y0, int x1, int y1, uint32_t rgb);
/* Width is in EVE 1/16 px units (16 = 1 px).  The normal 1 px width is
 * restored after the primitive. */
void hal_ui_line_w(int x0, int y0, int x1, int y1, int width_16th_px,
                   uint32_t rgb);
/* Connected line strip through n (x,y) pairs; n >= 2. */
void hal_ui_strip(const int *xy, int n, int width_16th_px, uint32_t rgb);
void hal_ui_polygon(const int *xy, int n, uint32_t rgb);  /* convex, xy pairs */
void hal_ui_text(int x, int y, int font, uint32_t rgb, const char *s);
void hal_ui_bitmap(int x, int y, uint32_t src, int w, int h, int fmt,
                   uint32_t rgb);
void hal_ui_kanji(int x, int y, int index, uint32_t rgb);
