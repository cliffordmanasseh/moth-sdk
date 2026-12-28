/* SPDX-License-Identifier: MIT */
/* libplay: hal_ui -- small EVE display-list toolkit (API in hal_ui.h).
 * Rules: EVE command path only; the UI never touches SPI2 directly
 *
 * The command writer is hal_eve_cmd; this file only appends display-list
 * words.  Coordinates are 320x240 landscape; the panel is rotated by
 * hal_display_init (REG_ROTATE=6).  Rectangles and lines use the same EVE
 * opcodes as hal_video.c.
 */
#include "hal_ui.h"
#include "hal_eve_cmd.h"

#define CMD_DLSTART 0xFFFFFF00u
#define CMD_SWAP    0xFFFFFF01u
#define CLEAR       0x26000007u
#define CLEAR_COLOR_RGB 0x02000000u
#define COLOR_RGB   0x04000000u
#define BEGIN_RECTS 0x1F000009u
#define BEGIN_LINES 0x1F000003u
#define BEGIN_LINE_STRIP 0x1F000004u
#define BEGIN_BITMAPS 0x1F000001u
#define BEGIN_EDGE_B 0x1F000008u
/* Display-list words (FT81x): x/y 11 bits each, width/height 12 bits each. */
#define SCISSOR_XY(x, y)   (0x1B000000u | (((uint32_t)(x) & 0x7FFu) << 11) | \
                            ((uint32_t)(y) & 0x7FFu))
#define SCISSOR_SIZE(w, h) (0x1C000000u | (((uint32_t)(w) & 0xFFFu) << 12) | \
                            ((uint32_t)(h) & 0xFFFu))
#define END         0x21000000u
#define LINE_WIDTH  0x0E000000u
#define VERTEX2F    0x40000000u
#define VERTEX2II   0x80000000u
#define CMD_SETBITMAP 0xFFFFFF43u

static const hal_ui_theme_t themes[4] = {
    {0x1A37F2u, 0xE53A4Cu, 0xFFC533u, 0xF6ECD6u, 0xFFF3DCu, 0x2A0D10u},
    {0xE53A4Cu, 0x1A37F2u, 0xFFC533u, 0xFFF3DCu, 0xFFF3DCu, 0x1A0A2Eu},
    {0xFFC533u, 0xE53A4Cu, 0x1A37F2u, 0x2A0D10u, 0xFFF3DCu, 0x2A0D10u},
    {0x16161Au, 0x1A37F2u, 0xFFC533u, 0xF6ECD6u, 0xFFF3DCu, 0x000000u},
};

const hal_ui_theme_t *hal_ui_theme(int index)
{
    if (index < 0 || index > 3) index = 0;
    return &themes[index];
}

static int dl_active;

/* Apps that use hal_ui.c without hal_ui_font.c (the host ui-test) still
 * link; the strong definition in hal_ui_font.c overrides this no-op. */
__attribute__((weak)) void hal_ui_font_bind_all(void) { }

int hal_ui_dl_active(void) { return dl_active; }

void hal_ui_on_cmd_reset(void) { dl_active = 0; }

void hal_ui_abort(void)
{
    if (!dl_active)
        return;
    dl_active = 0;
    (void)eve_cmdb_end();
}

void hal_ui_begin(uint32_t bg)
{
    if (eve_cmdb_begin() != 0) {
        dl_active = 0;
        return;
    }
    dl_active = 1;
    eve_cmdb_word(CMD_DLSTART);
    /* EVE clears with CLEAR_COLOR_RGB, not COLOR_RGB. */
    eve_cmdb_word(CLEAR_COLOR_RGB | (bg & 0xFFFFFFu));
    eve_cmdb_word(CLEAR);
    eve_cmdb_word(COLOR_RGB | 0xFFFFFFu);

    /* CMD_SETFONT2 must be inside this DL.  Binding it once at startup (or
     * outside a DL) never reaches a rendered list. */
    hal_ui_font_bind_all();
}

void hal_ui_end(void)
{
    if (!dl_active)
        return;
    eve_cmdb_word(0x00000000u);   /* DISPLAY */
    eve_cmdb_word(CMD_SWAP);
    eve_cmdb_end();
    dl_active = 0;
}

static uint32_t v2f(int x, int y)
{
    return VERTEX2F | (((uint32_t)x * 16u) << 15) | ((uint32_t)y * 16u);
}

void hal_ui_rect(int x0, int y0, int x1, int y1, uint32_t rgb)
{
    if (x1 < x0) { int t = x0; x0 = x1; x1 = t; }
    if (y1 < y0) { int t = y0; y0 = y1; y1 = t; }
    eve_cmdb_word(COLOR_RGB | (rgb & 0xFFFFFFu));
    eve_cmdb_word(BEGIN_RECTS);
    eve_cmdb_word(v2f(x0, y0));
    eve_cmdb_word(v2f(x1, y1));
    eve_cmdb_word(END);
}

static int line_width(int w)
{
    if (w < 1) return 1;
    if (w > 4095) return 4095;
    return w;
}

static void set_line_width(int w)
{
    eve_cmdb_word(LINE_WIDTH | (uint32_t)line_width(w));
}

void hal_ui_line(int x0, int y0, int x1, int y1, uint32_t rgb)
{
    eve_cmdb_word(COLOR_RGB | (rgb & 0xFFFFFFu));
    eve_cmdb_word(BEGIN_LINES);
    eve_cmdb_word(v2f(x0, y0));
    eve_cmdb_word(v2f(x1, y1));
    eve_cmdb_word(END);
}

void hal_ui_line_w(int x0, int y0, int x1, int y1, int width_16th_px,
                   uint32_t rgb)
{
    set_line_width(width_16th_px);
    hal_ui_line(x0, y0, x1, y1, rgb);
    set_line_width(16);
}

void hal_ui_strip(const int *xy, int n, int width_16th_px, uint32_t rgb)
{
    if (xy == 0 || n < 2) return;
    set_line_width(width_16th_px);
    eve_cmdb_word(COLOR_RGB | (rgb & 0xFFFFFFu));
    eve_cmdb_word(BEGIN_LINE_STRIP);
    for (int i = 0; i < n; i++)
        eve_cmdb_word(v2f(xy[i * 2], xy[i * 2 + 1]));
    eve_cmdb_word(END);
    set_line_width(16);
}

/* A convex polygon via the EVE edge-strip primitive.  EDGE_STRIP_A fills
 * upward to y=0, which would paint everything above the polygon.  Use
 * EDGE_STRIP_B (fills down) clipped to the polygon's bounding box instead;
 * the bottom/side edges then fill only inside the box. */
void hal_ui_polygon(const int *xy, int n, uint32_t rgb)
{
    if (xy == 0 || n < 3) return;
    int xmin = xy[0], xmax = xy[0], ymin = xy[1], ymax = xy[1];
    for (int i = 1; i < n; i++) {
        int x = xy[i * 2], y = xy[i * 2 + 1];
        if (x < xmin) xmin = x;
        if (x > xmax) xmax = x;
        if (y < ymin) ymin = y;
        if (y > ymax) ymax = y;
    }
    if (xmin < 0) xmin = 0;
    if (ymin < 0) ymin = 0;
    if (xmax > 319) xmax = 319;
    if (ymax > 239) ymax = 239;
    if (xmax < xmin || ymax < ymin) return;

    eve_cmdb_word(SCISSOR_XY(xmin, ymin));
    eve_cmdb_word(SCISSOR_SIZE(xmax - xmin + 1, ymax - ymin + 1));
    eve_cmdb_word(COLOR_RGB | (rgb & 0xFFFFFFu));
    eve_cmdb_word(BEGIN_EDGE_B);
    for (int i = 0; i < n; i++) {
        eve_cmdb_word(v2f(xy[i * 2], xy[i * 2 + 1]));
    }
    eve_cmdb_word(v2f(xy[0], xy[1]));
    eve_cmdb_word(END);
    /* Restore the full-screen scissor for the next primitive. */
    eve_cmdb_word(SCISSOR_XY(0, 0));
    eve_cmdb_word(SCISSOR_SIZE(320, 240));
}

void hal_ui_text(int x, int y, int font, uint32_t rgb, const char *s)
{
    if (s == 0 || *s == 0) return;
    /* 0..14 and 16..31 are valid handles (hal_ui.h); 15 is the
     * coprocessor scratch handle. */
    if (font < 0 || font > 31 || font == HAL_UI_FONT_RESERVED) font = 20;
    eve_cmdb_word(COLOR_RGB | (rgb & 0xFFFFFFu));
    eve_cmdb_word(0xFFFFFF0Cu);   /* CMD_TEXT */
    eve_cmdb_word(((uint32_t)(uint16_t)y << 16) | (uint16_t)x);
    eve_cmdb_word((uint32_t)font);
    eve_cmdb_str(s);
}

/* One L8/ARGB bitmap from RAM_G.  CMD_SETBITMAP sets the source/layout/size;
 * the BITMAPS vertex then draws one cell at 1:1. */
void hal_ui_bitmap(int x, int y, uint32_t src, int w, int h, int fmt,
                   uint32_t rgb)
{
    if (w <= 0 || h <= 0) return;
    eve_cmdb_word(CMD_SETBITMAP);
    eve_cmdb_word(src);
    eve_cmdb_word(((uint32_t)(w & 0xFFFF) << 16) | ((uint32_t)fmt & 0xFFFF));
    eve_cmdb_word((uint32_t)h);
    eve_cmdb_word(COLOR_RGB | (rgb & 0xFFFFFFu));
    eve_cmdb_word(BEGIN_BITMAPS);
    eve_cmdb_word(VERTEX2II | (((uint32_t)x & 0x1FFu) << 21) |
                 (((uint32_t)y & 0x1FFu) << 12));
    eve_cmdb_word(END);
}

void hal_ui_kanji(int x, int y, int index, uint32_t rgb)
{
    if (index < 0 || index >= HAL_UI_KANJI_COUNT) return;
    uint32_t cell = (uint32_t)HAL_UI_KANJI_CELL;
    hal_ui_bitmap(x, y,
                  HAL_UI_KANJI_BASE + (uint32_t)index * cell * cell,
                  HAL_UI_KANJI_CELL, HAL_UI_KANJI_CELL, 3, rgb);
}
