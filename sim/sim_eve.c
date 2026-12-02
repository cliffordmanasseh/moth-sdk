/* SPDX-License-Identifier: MIT */
/* sim_eve.c -- replaces hal_eve_cmd.c and hal_display_font.c.
 *
 * The real hal_ui.c / ui_fonts.c write EVE command words through
 * eve_cmd_begin/word/str/end.  This file captures each stream and executes it
 * on a small FT81x model: the coprocessor commands libplay emits and the
 * display-list words they produce, rasterized into a 320x240 frame.
 *
 * Modelled: CMD_DLSTART, CMD_SWAP, CMD_TEXT, CMD_SETFONT2, CMD_SETBITMAP;
 * DISPLAY, CLEAR, CLEAR_COLOR_RGB, COLOR_RGB, COLOR_A, LINE_WIDTH,
 * BITMAP_HANDLE, CELL, BITMAP_SOURCE/LAYOUT/SIZE(_H), VERTEX_FORMAT,
 * SCISSOR_XY, SCISSOR_SIZE (display-list words 0x1B/0x1C, FT81x field
 * widths; they clip drawing and CLEAR), BEGIN, END, VERTEX2F, VERTEX2II;
 * primitives BITMAPS, LINES, LINE_STRIP, RECTS and EDGE_STRIP_A/B/L/R;
 * bitmap formats L1, L4, L8, RGB565, ARGB4 and ARGB1555.
 * Choices where the datasheet leaves room are in sim/README.md.
 * Every other word is counted (status bar), never dropped silently.
 */
#include "sim.h"
#include "hal_eve_cmd.h"
#include "hal_display_upload_check.h"
#include "hal_ui.h"
#include "play_hal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define RAMG_SIZE (1u << 20)
static uint8_t ramg[RAMG_SIZE];

static uint32_t cmd[32768];
static int ncmd, cmd_overflow;

static uint32_t back[SIM_W * SIM_H];
static uint32_t front[SIM_W * SIM_H];
static pthread_mutex_t fb_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t swaps;
static volatile uint32_t n_unknown, n_unmodelled, n_rom_text, last_unknown;
static uint64_t last_swap_us;

/* Bitmap handle properties persist across frames (EVE hardware state). */
typedef struct { uint32_t src; int fmt, stride, lh, w, h; } bmh_t;
static bmh_t bmh[32];
static uint32_t font_addr[32];
static uint8_t font_set[32];

/* Graphics context: reset at CMD_DLSTART. */
static struct {
    uint32_t rgb, clear_rgb;
    int a, lw, prim, handle, cell, vfmt;
    int nv;
    int vx, vy;             /* previous vertex, 1/16 px */
    int sx, sy, sw, sh;     /* scissor rectangle, pixels */
} g;

static void ctx_reset(void)
{
    memset(&g, 0, sizeof g);
    g.rgb = 0xFFFFFF;
    g.a = 255;
    g.lw = 16;
    g.vfmt = 4;
    g.sx = 0; g.sy = 0; g.sw = SIM_W; g.sh = SIM_H;
}

/* ---- pixels ------------------------------------------------------------- */
static void px(int x, int y, uint32_t rgb, int a)
{
    if ((unsigned)x >= SIM_W || (unsigned)y >= SIM_H || a <= 0) return;
    if (x < g.sx || y < g.sy || x >= g.sx + g.sw || y >= g.sy + g.sh) return;
    uint32_t *d = &back[y * SIM_W + x];
    if (a >= 255) { *d = rgb; return; }
    uint32_t o = *d;
    int r = (((rgb >> 16) & 255) * a + ((o >> 16) & 255) * (255 - a)) / 255;
    int gg = (((rgb >> 8) & 255) * a + ((o >> 8) & 255) * (255 - a)) / 255;
    int b = ((rgb & 255) * a + (o & 255) * (255 - a)) / 255;
    *d = ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
}

static int fl16(int v) { return v >= 0 ? v / 16 : -((-v + 15) / 16); }

static void draw_rect(int x0, int y0, int x1, int y1)
{
    /* Inclusive pixel bounds at the default 1 px line width; wider lines
     * grow the rectangle by (width - 1 px) with square corners. */
    int ax = fl16(x0), ay = fl16(y0), bx = fl16(x1), by = fl16(y1);
    if (bx < ax) { int t = ax; ax = bx; bx = t; }
    if (by < ay) { int t = ay; ay = by; by = t; }
    int grow = (g.lw > 16) ? (g.lw - 16) / 16 : 0;
    ax -= grow; ay -= grow; bx += grow; by += grow;
    for (int y = ay; y <= by; y++)
        for (int x = ax; x <= bx; x++) px(x, y, g.rgb, g.a);
}

static void draw_line(int x0, int y0, int x1, int y1)
{
    int ax = fl16(x0), ay = fl16(y0), bx = fl16(x1), by = fl16(y1);
    int dx = bx > ax ? bx - ax : ax - bx, sx = ax < bx ? 1 : -1;
    int dy = by > ay ? ay - by : by - ay, sy = ay < by ? 1 : -1;
    int err = dx + dy;
    int w = g.lw / 16; if (w < 1) w = 1;
    for (;;) {
        for (int oy = 0; oy < w; oy++)
            for (int ox = 0; ox < w; ox++)
                px(ax + ox - (w - 1) / 2, ay + oy - (w - 1) / 2, g.rgb, g.a);
        if (ax == bx && ay == by) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; ax += sx; }
        if (e2 <= dx) { err += dx; ay += sy; }
    }
}

/* EDGE_STRIP_A fills from the segment up to the top of the screen, B down
 * to the bottom, L left to x=0, R right to the edge; each segment covers the
 * half-open span between its two vertices. */
static void draw_edge(int x0, int y0, int x1, int y1, int prim)
{
    double fx0 = x0 / 16.0, fy0 = y0 / 16.0, fx1 = x1 / 16.0, fy1 = y1 / 16.0;
    if (prim == 7 || prim == 8) {            /* A, B: per column */
        if (fx0 == fx1) return;
        if (fx1 < fx0) { double t = fx0; fx0 = fx1; fx1 = t; t = fy0; fy0 = fy1; fy1 = t; }
        for (int x = (int)(fx0 + 0.999999); x < fx1 && x < SIM_W; x++) {
            if (x < 0) continue;
            double yl = fy0 + (x - fx0) * (fy1 - fy0) / (fx1 - fx0);
            if (prim == 7) { for (int y = 0; y <= (int)yl && y < SIM_H; y++) px(x, y, g.rgb, g.a); }
            else           { for (int y = (int)(yl + 0.999999); y < SIM_H; y++) px(x, y, g.rgb, g.a); }
        }
    } else {                                 /* L (6), R (5): per row */
        if (fy0 == fy1) return;
        if (fy1 < fy0) { double t = fy0; fy0 = fy1; fy1 = t; t = fx0; fx0 = fx1; fx1 = t; }
        for (int y = (int)(fy0 + 0.999999); y < fy1 && y < SIM_H; y++) {
            if (y < 0) continue;
            double xl = fx0 + (y - fy0) * (fx1 - fx0) / (fy1 - fy0);
            if (prim == 6) { for (int x = 0; x <= (int)xl && x < SIM_W; x++) px(x, y, g.rgb, g.a); }
            else           { for (int x = (int)(xl + 0.999999); x < SIM_W; x++) px(x, y, g.rgb, g.a); }
        }
    }
}

static int fmt_stride(int fmt, int w)
{
    switch (fmt) {
    case 1: return (w + 7) / 8;              /* L1 */
    case 2: return (w + 1) / 2;              /* L4 */
    case 3: return w;                        /* L8 */
    case 4: case 5: return w;                /* RGB332, ARGB2 */
    case 0: case 6: case 7: return w * 2;    /* ARGB1555, ARGB4, RGB565 */
    default: return w;
    }
}

static void draw_bitmap(int x, int y, int handle, int cell)
{
    const bmh_t *b = &bmh[handle & 31];
    if (b->w <= 0 || b->h <= 0) return;
    uint32_t base = b->src + (uint32_t)cell * (uint32_t)b->stride * (uint32_t)b->lh;
    int cr = (g.rgb >> 16) & 255, cg = (g.rgb >> 8) & 255, cb = g.rgb & 255;
    for (int j = 0; j < b->h && j < b->lh; j++) {
        for (int i = 0; i < b->w; i++) {
            int a = 0, r = cr, gg = cg, bl = cb;
            uint32_t row = (base + (uint32_t)(j * b->stride)) & (RAMG_SIZE - 1);
            switch (b->fmt) {
            case 1:
                if (i / 8 >= b->stride) continue;
                a = (ramg[(row + (uint32_t)(i / 8)) & (RAMG_SIZE - 1)] >> (7 - (i & 7))) & 1 ? 255 : 0;
                break;
            case 2: {
                if (i / 2 >= b->stride) continue;
                uint8_t v = ramg[(row + (uint32_t)(i / 2)) & (RAMG_SIZE - 1)];
                a = ((i & 1) ? (v & 15) : (v >> 4)) * 17;
                break;
            }
            case 3:
                if (i >= b->stride) continue;
                a = ramg[(row + (uint32_t)i) & (RAMG_SIZE - 1)];
                break;
            case 0: case 6: case 7: {
                if (i * 2 + 1 >= b->stride) continue;
                uint32_t o = (row + (uint32_t)(i * 2)) & (RAMG_SIZE - 1);
                uint16_t v = (uint16_t)(ramg[o] | (ramg[(o + 1) & (RAMG_SIZE - 1)] << 8));
                int R, G, B;
                if (b->fmt == 7) { R = (v >> 11) * 255 / 31; G = ((v >> 5) & 63) * 255 / 63; B = (v & 31) * 255 / 31; a = 255; }
                else if (b->fmt == 6) { a = (v >> 12) * 17; R = ((v >> 8) & 15) * 17; G = ((v >> 4) & 15) * 17; B = (v & 15) * 17; }
                else { a = (v >> 15) ? 255 : 0; R = ((v >> 10) & 31) * 255 / 31; G = ((v >> 5) & 31) * 255 / 31; B = (v & 31) * 255 / 31; }
                r = R * cr / 255; gg = G * cg / 255; bl = B * cb / 255;
                break;
            }
            default:
                n_unmodelled++;
                return;
            }
            px(x + i, y + j, ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)bl,
               a * g.a / 255);
        }
    }
}

static void vertex(int x16, int y16, int handle, int cell)
{
    switch (g.prim) {
    case 1: draw_bitmap(fl16(x16), fl16(y16), handle, cell); break;
    case 3:                                   /* LINES: pairs */
        if (g.nv & 1) draw_line(g.vx, g.vy, x16, y16);
        break;
    case 4:                                   /* LINE_STRIP */
        if (g.nv) draw_line(g.vx, g.vy, x16, y16);
        break;
    case 9:                                   /* RECTS: pairs */
        if (g.nv & 1) draw_rect(g.vx, g.vy, x16, y16);
        break;
    case 5: case 6: case 7: case 8:           /* EDGE_STRIP_R/L/A/B */
        if (g.nv) draw_edge(g.vx, g.vy, x16, y16, g.prim);
        break;
    case 0:
        break;
    default:                                  /* POINTS etc. */
        n_unmodelled++;
        break;
    }
    g.vx = x16;
    g.vy = y16;
    g.nv++;
}

static void dl_word(uint32_t w)
{
    if ((w >> 30) == 1) {                     /* VERTEX2F */
        int x = (int)((w >> 15) & 0x7FFF); if (x & 0x4000) x -= 0x8000;
        int y = (int)(w & 0x7FFF);         if (y & 0x4000) y -= 0x8000;
        int sh = 4 - g.vfmt;                  /* to 1/16 px */
        if (sh >= 0) { x <<= sh; y <<= sh; } else { x >>= -sh; y >>= -sh; }
        vertex(x, y, g.handle, g.cell);
        return;
    }
    if ((w >> 30) == 2) {                     /* VERTEX2II */
        int x = (int)((w >> 21) & 0x1FF), y = (int)((w >> 12) & 0x1FF);
        vertex(x * 16, y * 16, (int)((w >> 7) & 31), (int)(w & 127));
        return;
    }
    uint32_t op = w >> 24;
    switch (op) {
    case 0x00: break;                                   /* DISPLAY */
    case 0x01: bmh[g.handle].src = w & 0x3FFFFF; break; /* BITMAP_SOURCE */
    case 0x02: g.clear_rgb = w & 0xFFFFFF; break;       /* CLEAR_COLOR_RGB */
    case 0x04: g.rgb = w & 0xFFFFFF; break;             /* COLOR_RGB */
    case 0x05: g.handle = (int)(w & 31); break;         /* BITMAP_HANDLE */
    case 0x06: g.cell = (int)(w & 127); break;          /* CELL */
    case 0x07:                                          /* BITMAP_LAYOUT */
        bmh[g.handle].fmt = (int)((w >> 19) & 31);
        bmh[g.handle].stride = (int)((w >> 9) & 1023);
        bmh[g.handle].lh = (int)(w & 511);
        break;
    case 0x08:                                          /* BITMAP_SIZE */
        bmh[g.handle].w = (int)((w >> 9) & 511);
        bmh[g.handle].h = (int)(w & 511);
        if (!bmh[g.handle].w) bmh[g.handle].w = 512;
        if (!bmh[g.handle].h) bmh[g.handle].h = 512;
        break;
    case 0x0E: g.lw = (int)(w & 0xFFF); break;          /* LINE_WIDTH */
    case 0x10: g.a = (int)(w & 255); break;             /* COLOR_A */
    case 0x1B:                                          /* SCISSOR_XY */
        g.sx = (int)((w >> 11) & 0x7FFu);
        g.sy = (int)(w & 0x7FFu);
        break;
    case 0x1C:                                          /* SCISSOR_SIZE */
        g.sw = (int)((w >> 12) & 0xFFFu);
        g.sh = (int)(w & 0xFFFu);
        break;
    case 0x1F: g.prim = (int)(w & 15); g.nv = 0; break; /* BEGIN */
    case 0x21: g.prim = 0; g.nv = 0; break;             /* END */
    case 0x26:                                          /* CLEAR, scissored */
        if (w & 4)
            for (int y = g.sy; y < g.sy + g.sh && y < SIM_H; y++)
                for (int x = g.sx; x < g.sx + g.sw && x < SIM_W; x++)
                    back[y * SIM_W + x] = g.clear_rgb;
        break;
    case 0x27: g.vfmt = (int)(w & 7); break;            /* VERTEX_FORMAT */
    case 0x28: case 0x29: break;  /* LAYOUT_H/SIZE_H: high bits, 0 at 320x240 */
    case 0x03: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
    case 0x0F: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A:
    case 0x20: case 0x22: case 0x23: case 0x2A: case 0x2B:
    case 0x2C: case 0x2D:
        n_unmodelled++;               /* valid FT81x words, not modelled */
        break;
    default:
        n_unknown++;
        last_unknown = w;
        break;
    }
}

static uint32_t rd32(uint32_t a)
{
    a &= RAMG_SIZE - 1;
    return (uint32_t)ramg[a] | ((uint32_t)ramg[(a + 1) & (RAMG_SIZE - 1)] << 8) |
           ((uint32_t)ramg[(a + 2) & (RAMG_SIZE - 1)] << 16) |
           ((uint32_t)ramg[(a + 3) & (RAMG_SIZE - 1)] << 24);
}

extern const uint8_t font_space16_start[];

static void cmd_text(int x, int y, int font, int opt, const char *s)
{
    font &= 31;
    if (!font_set[font]) {            /* ROM font: glyphs are not available */
        n_rom_text++;
        /* Draw a host font instead of only counting, so text pages stay
         * readable in screenshots.  Shapes are space16, not the EVE ROM
         * font; the status bar still reports the substitution. */
        (void)sim_font_text(back, SIM_W, SIM_H, font_space16_start,
                            x, y, g.rgb, s);
        return;
    }
    uint32_t fa = font_addr[font];
    int fh = (int)rd32(fa + 0x8C);
    int total = 0;
    for (const char *p = s; *p; p++) total += ramg[(fa + (uint8_t)*p) & (RAMG_SIZE - 1)] * ((uint8_t)*p < 128);
    if (opt & 2048) x -= total;                 /* OPT_RIGHTX */
    else if (opt & 512) x -= total / 2;         /* OPT_CENTERX */
    if (opt & 1024) y -= fh / 2;                /* OPT_CENTERY */
    for (; *s; s++) {
        uint8_t c = (uint8_t)*s;
        if (c >= 128) continue;
        draw_bitmap(x, y, font, c);
        x += ramg[(fa + c) & (RAMG_SIZE - 1)];
    }
    g.prim = 1;                                 /* the coprocessor leaves BITMAPS */
    g.nv = 0;
}

static void set_font(int handle, uint32_t addr, uint32_t first)
{
    handle &= 31;
    bmh_t *b = &bmh[handle];
    b->fmt = (int)rd32(addr + 0x80);
    b->stride = (int)rd32(addr + 0x84);
    b->w = (int)rd32(addr + 0x88);
    b->h = (int)rd32(addr + 0x8C);
    b->lh = b->h;
    b->src = rd32(addr + 0x90) - first * (uint32_t)b->stride * (uint32_t)b->lh;
    font_addr[handle] = addr;
    font_set[handle] = 1;
}

static void swap(void)
{
    /* CMD_SWAP: publish the frame.  Pace to the panel's ~60 Hz refresh. */
    uint64_t now = sim_now_us();
    if (now - last_swap_us < 16000) sim_sleep_us((uint32_t)(16000 - (now - last_swap_us)));
    last_swap_us = sim_now_us();
    pthread_mutex_lock(&fb_lock);
    memcpy(front, back, sizeof front);
    swaps++;
    pthread_mutex_unlock(&fb_lock);
}

static void exec_stream(void)
{
    int i = 0;
    while (i < ncmd) {
        uint32_t w = cmd[i++];
        if ((w & 0xFFFFFF00u) != 0xFFFFFF00u) { dl_word(w); continue; }
        switch (w & 0xFF) {
        case 0x00:                                  /* CMD_DLSTART */
            ctx_reset();
            memset(back, 0, sizeof back);
            break;
        case 0x01: swap(); break;                   /* CMD_SWAP */
        case 0x0C: {                                /* CMD_TEXT */
            if (i + 2 > ncmd) return;
            uint32_t xy = cmd[i++], fo = cmd[i++];
            const char *s = (const char *)&cmd[i];
            int len = (int)strnlen(s, (size_t)(ncmd - i) * 4u);
            i += len / 4 + 1;
            cmd_text((int16_t)(xy & 0xFFFF), (int16_t)(xy >> 16),
                     (int)(fo & 0xFFFF), (int)(fo >> 16), s);
            break;
        }
        case 0x3B:                                  /* CMD_SETFONT2 */
            if (i + 3 > ncmd) return;
            set_font((int)cmd[i], cmd[i + 1], cmd[i + 2]);
            i += 3;
            break;
        case 0x43: {                                /* CMD_SETBITMAP */
            if (i + 3 > ncmd) return;
            uint32_t src = cmd[i], fw = cmd[i + 1], h = cmd[i + 2] & 0xFFFF;
            i += 3;
            bmh_t *b = &bmh[g.handle];
            b->src = src;
            b->fmt = (int)(fw & 0xFFFF);
            b->w = (int)(fw >> 16);
            b->h = (int)h;
            b->lh = (int)h;
            b->stride = fmt_stride(b->fmt, b->w);
            break;
        }
        default:
            /* Unknown coprocessor command: its length is unknown, so the
             * rest of this stream cannot be parsed. */
            n_unknown++;
            last_unknown = w;
            return;
        }
    }
}

/* ---- hal_eve_cmd.h ------------------------------------------------------- */
int eve_cmd_begin(void) { ncmd = 0; cmd_overflow = 0; return 0; }

void eve_cmd_word(uint32_t word)
{
    if (ncmd < (int)(sizeof cmd / sizeof cmd[0])) cmd[ncmd++] = word;
    else cmd_overflow = 1;
}

void eve_cmd_str(const char *s)
{
    uint32_t w = 0;
    int k = 0;
    for (;; s++) {
        w |= (uint32_t)(uint8_t)*s << (8 * k);
        if (++k == 4) { eve_cmd_word(w); w = 0; k = 0; }
        if (*s == 0) break;
    }
    if (k) eve_cmd_word(w);
}

int eve_cmd_end(void)
{
    if (cmd_overflow) { n_unknown++; last_unknown = 0xFFFFFFFFu; }
    exec_stream();
    ncmd = 0;
    return 0;
}

/* hal_ui.c drives the CMDB writer; alias it to the ring-writer capture so
 * the simulator records one stream. */
int eve_cmdb_begin(void) { return eve_cmd_begin(); }
void eve_cmdb_word(uint32_t word) { eve_cmd_word(word); }
void eve_cmdb_str(const char *s) { eve_cmd_str(s); }
int eve_cmdb_end(void) { return eve_cmd_end(); }


void eve_cmd_reset(void) { ncmd = 0; cmd_overflow = 0; }
void eve_cmd_engine_reset(void) { ncmd = 0; cmd_overflow = 0; }

int eve_cmd_wait_idle(uint32_t timeout_us) { (void)timeout_us; return 0; }

void hal_eve_cmd_get_status(hal_eve_cmd_status_t *out)
{
    if (out) {
        memset(out, 0, sizeof *out);
        out->cmdb_ok = 1;             /* no CMDB space to get wrong here */
    }
}

void hal_eve_cmd_clear_status(void) { }

volatile uint32_t hal_eve_cmd_faults;

/* ---- hal_display_font.c -------------------------------------------------- */
volatile uint32_t hal_display_upload_retries;
volatile uint32_t hal_display_upload_failures;

int hal_display_upload_ramg_raw(uint32_t addr, const void *data, uint32_t len,
                                int slow)
{
    (void)slow;
    if (data == 0 || len == 0 || addr >= RAMG_SIZE || len > RAMG_SIZE - addr)
        return -1;
    memcpy(&ramg[addr], data, len);
    uint32_t pad = (4u - (len & 3u)) & 3u;
    if (pad && addr + len + pad <= RAMG_SIZE)
        memset(&ramg[addr + len], 0, pad);
    return 0;
}

int hal_display_upload_ramg(uint32_t addr, const void *data, uint32_t len)
{
    return hal_upload_checked(addr, data, len, hal_display_upload_ramg_raw);
}

int hal_display_read_ramg(uint32_t addr, void *data, uint32_t len)
{
    if (data == 0 || len == 0 || addr >= RAMG_SIZE || len > RAMG_SIZE - addr)
        return -1;
    memcpy(data, &ramg[addr], len);
    return 0;
}

int hal_display_crc_ramg_ex(uint32_t addr, uint32_t len, uint32_t *crc)
{
    if (crc == 0 || len == 0 || addr >= RAMG_SIZE || len > RAMG_SIZE - addr)
        return -1;
    *crc = hal_upload_crc32(&ramg[addr], len);
    return 0;
}

uint32_t hal_display_crc_ramg(uint32_t addr, uint32_t len)
{
    uint32_t crc = 0;
    return hal_display_crc_ramg_ex(addr, len, &crc) == 0 ? crc : 0xFFFFFFFFu;
}

int hal_display_bus_recover(void) { return 0; }

void hal_display_set_font(uint32_t handle, uint32_t addr, uint32_t first)
{
    if (!hal_ui_dl_active())
        return;
    eve_cmd_word(0xFFFFFF3Bu);       /* CMD_SETFONT2 inside the current DL */
    eve_cmd_word(handle);
    eve_cmd_word(addr);
    eve_cmd_word(first);
}

/* ---- for the runner ------------------------------------------------------ */
void sim_display_front(uint32_t *dst)
{
    pthread_mutex_lock(&fb_lock);
    memcpy(dst, front, sizeof front);
    pthread_mutex_unlock(&fb_lock);
}

uint32_t sim_display_swaps(void) { return swaps; }
uint32_t sim_eve_unknown(void) { return n_unknown; }
uint32_t sim_eve_unmodelled(void) { return n_unmodelled; }
uint32_t sim_eve_rom_text(void) { return n_rom_text; }
uint32_t sim_eve_last_unknown(void) { return last_unknown; }
