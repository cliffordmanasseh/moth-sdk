/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/hal_ui_font.c (no EVE hardware). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hal_ui.h"

#define BASE 0x000A4000u
#define FW 8u
#define FH 8u
#define STRIDE 4u
#define NGLYPHS 10u
#define LEN (0x94u + STRIDE * FH * NGLYPHS)

static int uploads, sets, upload_rc, dl_active = 1;
static uint32_t up_addr, up_len, set_handle, set_addr, set_first;

int hal_ui_dl_active(void) { return dl_active; }

int hal_display_upload_ramg(uint32_t addr, const void *data, uint32_t len)
{
    (void)data;
    uploads++;
    up_addr = addr;
    up_len = len;
    return upload_rc;
}

void hal_display_set_font(uint32_t handle, uint32_t addr, uint32_t first)
{
    sets++;
    set_handle = handle;
    set_addr = addr;
    set_first = first;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void make_block(uint8_t *b, uint32_t base, uint32_t fmt,
                       uint32_t stride, uint32_t w, uint32_t h)
{
    memset(b, 0, LEN);
    put32(b + 0x80, fmt);
    put32(b + 0x84, stride);
    put32(b + 0x88, w);
    put32(b + 0x8C, h);
    put32(b + 0x90, base + 0x94u);
}

static int failures;
#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

int main(void)
{
    uint8_t block[LEN];
    make_block(block, BASE, 2, STRIDE, FW, FH);

    uploads = sets = 0;
    upload_rc = 0;
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == 0, "valid load");
    CHECK(uploads == 1 && up_addr == BASE && up_len == LEN, "upload args");
    CHECK(sets == 0, "load does not emit SETFONT2");

    CHECK(hal_ui_font_bind(21) == 0, "bind known handle");
    CHECK(sets == 1 && set_handle == 21 && set_addr == BASE && set_first == 48,
          "bind args");
    CHECK(hal_ui_font_bind(22) == -1, "bind unknown handle");

    dl_active = 0;
    CHECK(hal_ui_font_bind(21) == -1, "bind outside a DL");
    dl_active = 1;

    hal_ui_font_bind_all();
    CHECK(sets == 2 && set_handle == 21, "bind_all re-emits");

    upload_rc = -2;
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == -2,
          "upload failure propagates");
    CHECK(hal_ui_font_bind(21) == -1, "failed upload clears the binding");
    upload_rc = 0;

    CHECK(hal_ui_font_load(0, BASE, block, LEN, 48) == 0, "handle 0 load");
    CHECK(hal_ui_font_bind(0) == 0, "handle 0 bind");

    CHECK(hal_ui_font_load(15, BASE, block, LEN, 48) == -1,
          "reserved handle 15");
    CHECK(hal_ui_font_load(32, BASE, block, LEN, 48) == -1, "handle high");
    CHECK(hal_ui_font_load(21, BASE + 2, block, LEN, 48) == -1, "unaligned base");
    CHECK(hal_ui_font_load(21, HAL_UI_RAM_G_END - 4, block, LEN, 48) == -1,
          "past RAM_G");
    CHECK(hal_ui_font_load(21, BASE, 0, LEN, 48) == -1, "null block");
    CHECK(hal_ui_font_load(21, BASE, block, 0x90, 48) == -1, "short block");
    CHECK(hal_ui_font_load(21, BASE, block, LEN - 1, 48) == -1, "partial glyph");

    make_block(block, BASE, 1, STRIDE, FW, FH);
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == -1, "not L4");
    make_block(block, BASE, 2, STRIDE + 1, FW, FH);
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == -1, "bad stride");
    make_block(block, BASE, 2, STRIDE, 0, FH);
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == -1, "zero width");
    make_block(block, BASE, 2, STRIDE, FW, 0);
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == -1, "zero height");
    make_block(block, BASE + 0x100, 2, STRIDE, FW, FH);
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 48) == -1, "glyph ptr");
    make_block(block, BASE, 2, STRIDE, FW, FH);
    CHECK(hal_ui_font_load(21, BASE, block, LEN, 256) == -1, "first range");

    if (failures) {
        printf("custom-font-test: %d failures\n", failures);
        return 1;
    }
    printf("custom-font-test: all checks passed\n");
    return 0;
}
