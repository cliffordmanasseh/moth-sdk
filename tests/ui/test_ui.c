/* SPDX-License-Identifier: MIT */
/* Host test for libplay/src/hal_ui.c: the EVE words each primitive emits. */
#include <stdio.h>
#include <string.h>

#include "hal_ui.h"

#define MAXW 512
static uint32_t w[MAXW];
static int nw;
static char last_str[128];

void eve_cmd_begin(void) { nw = 0; }
void eve_cmd_word(uint32_t x) { if (nw < MAXW) w[nw++] = x; }
void eve_cmd_end(void) { }

void eve_cmd_str(const char *s)
{
    snprintf(last_str, sizeof last_str, "%s", s ? s : "");
}

/* hal_ui.c writes through the CMDB ring-writer API; route it to the capture
 * buffer above. */
int eve_cmdb_begin(void) { eve_cmd_begin(); return 0; }
void eve_cmdb_word(uint32_t x) { eve_cmd_word(x); }
void eve_cmdb_str(const char *s) { eve_cmd_str(s); }
int eve_cmdb_end(void) { eve_cmd_end(); return 0; }

static int failures;

#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* Expected EVE VERTEX2F word: x in bits 15..29, y in bits 0..14, both in
 * 1/16 pixel units. */
static uint32_t v2f(int x, int y)
{
    return 0x40000000u | (((uint32_t)x * 16u) << 15) | ((uint32_t)y * 16u);
}

static void test_rect(void)
{
    eve_cmd_begin();
    hal_ui_rect(10, 20, 30, 40, 0x123456);
    CHECK(nw == 5, "rect words %d", nw);
    CHECK(w[0] == (0x04000000u | 0x123456u), "rect color %08X", w[0]);
    CHECK(w[1] == 0x1F000009u, "rect begin %08X", w[1]);
    CHECK(w[2] == v2f(10, 20), "rect v0 %08X", w[2]);
    CHECK(w[3] == v2f(30, 40), "rect v1 %08X", w[3]);
    CHECK(w[4] == 0x21000000u, "rect end %08X", w[4]);
}

static void test_line(void)
{
    eve_cmd_begin();
    hal_ui_line(1, 2, 3, 4, 0xABCDEF);
    CHECK(nw == 5, "line words %d", nw);
    CHECK(w[1] == 0x1F000003u, "line begin %08X", w[1]);
    CHECK(w[2] == v2f(1, 2) && w[3] == v2f(3, 4), "line vertices");
}

static void test_line_w(void)
{
    eve_cmd_begin();
    hal_ui_line_w(1, 2, 3, 4, 32, 0xABCDEF);
    CHECK(nw == 7, "line_w words %d", nw);
    CHECK(w[0] == (0x0E000000u | 32u), "line_w width %08X", w[0]);
    CHECK(w[1] == (0x04000000u | 0xABCDEFu), "line_w color %08X", w[1]);
    CHECK(w[2] == 0x1F000003u, "line_w begin %08X", w[2]);
    CHECK(w[3] == v2f(1, 2) && w[4] == v2f(3, 4), "line_w vertices");
    CHECK(w[5] == 0x21000000u, "line_w end %08X", w[5]);
    CHECK(w[6] == (0x0E000000u | 16u), "line_w restore %08X", w[6]);
}

static void test_strip(void)
{
    eve_cmd_begin();
    int xy[6] = { 10, 20, 30, 40, 50, 60 };
    hal_ui_strip(xy, 3, 48, 0x123456);
    CHECK(nw == 8, "strip words %d", nw);
    CHECK(w[0] == (0x0E000000u | 48u), "strip width %08X", w[0]);
    CHECK(w[1] == (0x04000000u | 0x123456u), "strip color %08X", w[1]);
    CHECK(w[2] == 0x1F000004u, "strip begin %08X", w[2]);
    for (int i = 0; i < 3; i++)
        CHECK(w[3 + i] == v2f(xy[i * 2], xy[i * 2 + 1]),
              "strip v%d %08X", i, w[3 + i]);
    CHECK(w[6] == 0x21000000u, "strip end %08X", w[6]);
    CHECK(w[7] == (0x0E000000u | 16u), "strip restore %08X", w[7]);

    eve_cmd_begin();
    hal_ui_strip(xy, 1, 32, 0xFFFFFF);
    CHECK(nw == 0, "strip n=1 emitted %d words", nw);
}

static void test_polygon(void)
{
    eve_cmd_begin();
    int xy[8] = { 10, 10, 50, 10, 50, 40, 10, 40 };
    hal_ui_polygon(xy, 4, 0x00FF00);
    CHECK(nw == 12, "polygon words %d", nw);
    /* SCISSOR_XY/SIZE are display-list words (FT81x): x<<11|y, w<<12|h. */
    CHECK(w[0] == (0x1B000000u | (10u << 11) | 10u), "poly scissor xy %08X", w[0]);
    CHECK(w[1] == (0x1C000000u | (41u << 12) | 31u), "poly scissor size %08X", w[1]);
    CHECK(w[2] == (0x04000000u | 0x00FF00u), "poly color %08X", w[2]);
    CHECK(w[3] == 0x1F000008u, "poly begin (EDGE_STRIP_B) %08X", w[3]);
    for (int i = 0; i < 4; i++) {
        CHECK(w[4 + i] == v2f(xy[i * 2], xy[i * 2 + 1]),
              "poly v%d %08X", i, w[4 + i]);
    }
    CHECK(w[8] == v2f(10, 10), "poly not closed %08X", w[8]);
    CHECK(w[9] == 0x21000000u, "poly end %08X", w[9]);
    CHECK(w[10] == 0x1B000000u, "poly scissor reset %08X", w[10]);
    CHECK(w[11] == (0x1C000000u | (320u << 12) | 240u), "poly scissor size reset %08X", w[11]);
}

static void test_text(void)
{
    eve_cmd_begin();
    hal_ui_text(5, 6, HAL_UI_FONT_TITLE, 0xABCDEF, "Hi");
    CHECK(nw == 4, "text words %d", nw);
    CHECK(w[0] == (0x04000000u | 0xABCDEFu), "text color %08X", w[0]);
    CHECK(w[1] == 0xFFFFFF0Cu, "text cmd %08X", w[1]);
    CHECK(w[2] == (((uint32_t)6 << 16) | 5u), "text xy %08X", w[2]);
    CHECK(w[3] == HAL_UI_FONT_TITLE, "text font %08X", w[3]);
    CHECK(strcmp(last_str, "Hi") == 0, "text string %s", last_str);

    /* App font handles 0..14 pass through; 15 (scratch) and out-of-range
     * handles fall back to ROM font 20. */
    static const int in[]  = { 0, 7, 14, 15, 26, 31, 32, -1 };
    static const int out[] = { 0, 7, 14, 20, 26, 31, 20, 20 };
    for (unsigned i = 0; i < sizeof in / sizeof in[0]; i++) {
        eve_cmd_begin();
        hal_ui_text(0, 0, in[i], 0xFFFFFF, "x");
        CHECK(w[3] == (uint32_t)out[i], "font %d -> %u, want %d",
              in[i], (unsigned)w[3], out[i]);
    }
}

static void test_bitmap(void)
{
    eve_cmd_begin();
    hal_ui_bitmap(7, 8, 0x00070000u, 128, 128, 3, 0xFFFFFF);
    CHECK(nw == 8, "bitmap words %d", nw);
    CHECK(w[0] == 0xFFFFFF43u, "bitmap cmd %08X", w[0]);
    CHECK(w[1] == 0x00070000u, "bitmap src %08X", w[1]);
    CHECK(w[2] == ((128u << 16) | 3u), "bitmap fmt/w %08X", w[2]);
    CHECK(w[3] == 128u, "bitmap h %u", w[3]);
    CHECK(w[4] == (0x04000000u | 0xFFFFFFu), "bitmap color %08X", w[4]);
    CHECK(w[5] == 0x1F000001u, "bitmap begin %08X", w[5]);
    CHECK(w[6] == (0x80000000u | (7u << 21) | (8u << 12)),
          "bitmap vertex %08X", w[6]);
    CHECK(w[7] == 0x21000000u, "bitmap end %08X", w[7]);
}

static void test_kanji(void)
{
    eve_cmd_begin();
    hal_ui_kanji(1, 2, 5, 0xFFFFFF);
    CHECK(nw == 8, "kanji words %d", nw);
    uint32_t src = HAL_UI_KANJI_BASE + 5u * HAL_UI_KANJI_CELL * HAL_UI_KANJI_CELL;
    CHECK(w[1] == src, "kanji src %08X want %08X", w[1], src);
    CHECK(w[2] == ((128u << 16) | 3u), "kanji fmt/w %08X", w[2]);
}

static void test_frame(void)
{
    hal_ui_begin(0x112233);
    CHECK(nw == 4, "begin words %d", nw);
    CHECK(w[0] == 0xFFFFFF00u, "DLSTART %08X", w[0]);
    CHECK(w[1] == (0x02000000u | 0x112233u), "begin clear color %08X", w[1]);
    CHECK(w[2] == 0x26000007u, "CLEAR %08X", w[2]);
    CHECK(w[3] == (0x04000000u | 0xFFFFFFu), "begin white %08X", w[3]);
    hal_ui_end();
    CHECK(nw == 6, "end words %d", nw);
    CHECK(w[4] == 0x00000000u, "DISPLAY %08X", w[4]);
    CHECK(w[5] == 0xFFFFFF01u, "SWAP %08X", w[5]);
}

static void test_themes(void)
{
    for (int i = 0; i < 4; i++) {
        const hal_ui_theme_t *t = hal_ui_theme(i);
        CHECK(t != 0, "theme %d null", i);
        CHECK(t->bg != t->panel, "theme %d bg==panel", i);
    }
}

int main(void)
{
    test_rect();
    test_line();
    test_line_w();
    test_strip();
    test_polygon();
    test_text();
    test_bitmap();
    test_kanji();
    test_frame();
    test_themes();
    if (failures) {
        printf("ui-test: %d failures\n", failures);
        return 1;
    }
    printf("ui-test: all checks passed\n");
    return 0;
}
