/* SPDX-License-Identifier: MIT */
/* libplay: hal_ui_font
 *
 * Rules: RAM_G upload only; CMD_SETFONT2 through hal_display_font.c
 * Public API: hal_ui_font_load()
 */
/* hal_ui_font.c -- load an application-supplied EVE custom font at runtime.
 *
 * The built-in hal_ui_fonts_init() uploads the five fixed UI fonts.  This
 * loader lets an app upload an OFL font block built by tools/eve_font.py at a
 * free RAM_G base and use it through any handle 0..14 or 16..31 (handle 15
 * is the coprocessor scratch).  The block uses the same 0x94-byte L4 layout
 * as the built-in UI fonts; `first` is the ASCII code of the first glyph
 * (32 for full ASCII, 48 for a digits-only block).
 */
#include "hal_ui.h"
#include "play_hal.h"

#define FONT_HEADER 0x94u
#define RAM_G_END   0x00100000u

/* Handle 0..31 -> block base/first code.  The bind is emitted inside a
 * display list by hal_ui_font_bind(); CMD_SETFONT2 outside a DL is useless.
 * Handle 15 is reserved for the coprocessor scratch. */
static struct {
    uint8_t used;
    uint8_t first;
    uint32_t base;
} bindings[32];

static int handle_ok(int handle)
{
    return handle >= 0 && handle <= 31 && handle != HAL_UI_FONT_RESERVED;
}

void hal_ui_font_note(int handle, uint32_t base, uint32_t first)
{
    if (!handle_ok(handle))
        return;
    bindings[handle].used = 1;
    bindings[handle].base = base;
    bindings[handle].first = (uint8_t)first;
}

int hal_ui_font_bind(int handle)
{
    if (!handle_ok(handle) || !bindings[handle].used)
        return -1;
    if (!hal_ui_dl_active())
        return -1;
    hal_display_set_font((uint32_t)handle, bindings[handle].base,
                         bindings[handle].first);
    return 0;
}

void hal_ui_font_bind_all(void)
{
    for (int h = 0; h <= 31; h++)
        if (h != HAL_UI_FONT_RESERVED && bindings[h].used)
            (void)hal_ui_font_bind(h);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int hal_ui_font_load(int handle, uint32_t base, const void *block,
                     uint32_t len, uint32_t first)
{
    const uint8_t *b = (const uint8_t *)block;

    if (!handle_ok(handle)) return -1;
    if (b == 0 || len < FONT_HEADER) return -1;
    if ((base & 3u) != 0 || base >= RAM_G_END || len > RAM_G_END - base)
        return -1;
    if (first > 255u) return -1;
    if (rd32(b + 0x80) != 2u) return -1;            /* L4 format */
    uint32_t stride = rd32(b + 0x84);
    uint32_t width = rd32(b + 0x88);
    uint32_t height = rd32(b + 0x8C);
    if (width == 0 || height == 0 || stride != (width + 1u) / 2u)
        return -1;
    uint32_t glyph = stride * height;
    if (glyph == 0 || (len - FONT_HEADER) % glyph != 0)
        return -1;
    if (rd32(b + 0x90) != base + FONT_HEADER)       /* absolute glyph base */
        return -1;

    int rc = hal_display_upload_ramg(base, b, len);
    if (rc != 0) {
        bindings[handle].used = 0;      /* do not bind a failed block */
        return rc;                      /* -1 range, -2 CRC mismatch */
    }
    hal_ui_font_note(handle, base, first);
    return 0;
}
