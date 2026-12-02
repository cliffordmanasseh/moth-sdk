/* SPDX-License-Identifier: MIT */
/* sim_panel.c -- the drawn Play panel: screen, pad grid with LEDs, screen
 * keys, right buttons, encoder and the 15 knobs.  Plain shapes from a layout
 * table (no photo, no logo), so it can ship with libplay.
 *
 * Layout coordinates are schematic.  What each control sends is the
 * board mapping: pads are keypad ids (row * 20 + col), buttons are mux
 * channels matching hal_buttons_mux.c.
 */
#include "sim.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const uint8_t font_space10_start[], font_space12_start[];

#define M      16
#define CELL   34
#define GAP     4
#define XGAP   14         /* gap before the 4 right-hand keypad columns */
#define BTN_W  74
#define BTN_H  34
#define KNOB_R 22
#define KNOB_P 64

typedef struct {
    int sx, sy, sw, sh;          /* screen */
    int kx, ky, kw;              /* screen keys */
    int gx, gy;                  /* pad grid */
    int bx, by;                  /* right buttons */
    int nx, ny;                  /* knobs */
    int ex, ey;                  /* encoder centre */
} panel_layout_t;

static int drag_knob = -1, drag_y0, drag_v0;
static int held_pad = -1, held_mux = -1;

/* ---- photorealistic hardware skin (--skin file.ppm) ---------------------- */
typedef struct { int x0, y0, x1, y1; } srect_t;
static uint32_t *skin_bg;
static int skin_w, skin_h, skin_loaded;

static struct {
    srect_t glass;
    srect_t scr;
    srect_t skey[5];
    srect_t rbtn[6];
    int pad_x0[20], pad_x1[20], pad_y0[8], pad_y1[8];
    int knob_cx[15], knob_cy[15], knob_r;
    int enc_cx, enc_cy, enc_r;
} S;

static const float sk_glass[4] = { 0.119000f, 0.100271f, 0.322000f, 0.311653f };
static const float sk_scr[4]   = { 0.119500f, 0.102981f, 0.321500f, 0.308266f };
static const float sk_skey[5][4] = {
    { 0.044500f, 0.105014f, 0.098500f, 0.178862f },
    { 0.044500f, 0.226965f, 0.098500f, 0.300136f },
    { 0.126000f, 0.329268f, 0.180000f, 0.402439f },
    { 0.191500f, 0.329268f, 0.245500f, 0.402439f },
    { 0.257500f, 0.329268f, 0.311500f, 0.402439f },
};
static const float sk_rbtn[6][4] = {
    { 0.811000f, 0.093496f, 0.863000f, 0.165312f },
    { 0.900000f, 0.093496f, 0.953000f, 0.165312f },
    { 0.811000f, 0.211382f, 0.863000f, 0.283198f },
    { 0.900000f, 0.211382f, 0.953000f, 0.283198f },
    { 0.811000f, 0.329268f, 0.863000f, 0.401084f },
    { 0.900000f, 0.329268f, 0.953000f, 0.401084f },
};
static const float sk_pad_x0[20] = {
    0.053500f, 0.098500f, 0.144000f, 0.189000f, 0.235000f,
    0.280000f, 0.325000f, 0.370000f, 0.415000f, 0.460000f,
    0.505000f, 0.550500f, 0.596000f, 0.641000f, 0.686000f,
    0.731000f, 0.776000f, 0.821000f, 0.866000f, 0.911000f,
};
static const float sk_pad_x1[20] = {
    0.089500f, 0.134500f, 0.180000f, 0.225000f, 0.270000f,
    0.315000f, 0.360000f, 0.405000f, 0.450000f, 0.495000f,
    0.540000f, 0.585000f, 0.631000f, 0.676000f, 0.721000f,
    0.766500f, 0.812000f, 0.857000f, 0.902500f, 0.947500f,
};
static const float sk_pad_y0[8] = {
    0.452575f, 0.512873f, 0.573848f, 0.634824f,
    0.696477f, 0.756775f, 0.817751f, 0.878726f,
};
static const float sk_pad_y1[8] = {
    0.499322f, 0.560298f, 0.621274f, 0.682249f,
    0.744580f, 0.805556f, 0.866531f, 0.927507f,
};

#define SKIN_MAX_DIM 16384

static int ppm_next_int(FILE *f, int *out, int max_val, int strict_ws)
{
    int c;
    for (;;) {
        c = fgetc(f);
        if (c == EOF) return -1;
        if (c == '#') {
            while ((c = fgetc(f)) != EOF && c != '\n') {}
            continue;
        }
        if (!isspace((unsigned char)c)) break;
    }
    if (!isdigit((unsigned char)c)) return -1;
    int v = 0;
    while (c != EOF && isdigit((unsigned char)c)) {
        int d = c - '0';
        if (v > (max_val - d) / 10) return -1;
        v = v * 10 + d;
        c = fgetc(f);
    }
    if (c == EOF) return -1;
    if (strict_ws) {
        if (!isspace((unsigned char)c)) return -1;
    } else if (!isspace((unsigned char)c)) {
        if (c != '#') return -1;
        ungetc(c, f);
    }
    *out = v;
    return 0;
}

static srect_t scale_rect(const float r[4], int w, int h)
{
    srect_t sr = {
        (int)lroundf(r[0] * (float)w),
        (int)lroundf(r[1] * (float)h),
        (int)lroundf(r[2] * (float)w),
        (int)lroundf(r[3] * (float)h),
    };
    return sr;
}

int sim_panel_load_skin(const char *path)
{
    if (!path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "play-sim: cannot open skin %s\n", path);
        return -1;
    }
    char magic[3] = {0};
    if (fread(magic, 1, 2, f) != 2 || magic[0] != 'P' || magic[1] != '6') {
        fprintf(stderr, "play-sim: %s is not a binary PPM (P6)\n", path);
        fclose(f);
        return -1;
    }
    int sep = fgetc(f);
    if (sep == EOF || (!isspace((unsigned char)sep) && sep != '#')) {
        fprintf(stderr, "play-sim: invalid PPM header in %s\n", path);
        fclose(f);
        return -1;
    }
    if (sep == '#') ungetc(sep, f);
    int w = 0, h = 0, maxv = 0;
    if (ppm_next_int(f, &w, SKIN_MAX_DIM, 0) != 0 ||
        ppm_next_int(f, &h, SKIN_MAX_DIM, 0) != 0 ||
        ppm_next_int(f, &maxv, 255, 1) != 0 ||
        w <= 0 || h <= 0 || maxv != 255) {
        fprintf(stderr, "play-sim: invalid PPM header in %s\n", path);
        fclose(f);
        return -1;
    }
    size_t n = (size_t)w * (size_t)h;
    uint8_t *raw = malloc(n * 3);
    uint32_t *px = malloc(n * sizeof(uint32_t));
    if (!raw || !px || fread(raw, 1, n * 3, f) != n * 3) {
        fprintf(stderr, "play-sim: failed reading PPM pixels from %s\n", path);
        free(raw); free(px); fclose(f);
        return -1;
    }
    fclose(f);
    for (size_t i = 0; i < n; i++) {
        px[i] = ((uint32_t)raw[i * 3] << 16) |
                ((uint32_t)raw[i * 3 + 1] << 8) |
                (uint32_t)raw[i * 3 + 2];
    }
    free(raw);
    free(skin_bg);
    skin_bg = px;
    skin_w = w;
    skin_h = h;

    S.glass = scale_rect(sk_glass, skin_w, skin_h);
    S.scr = scale_rect(sk_scr, skin_w, skin_h);
    /* Snap to exact 1:1 320x240 when the skin screen is within 4 px. */
    int sw = S.scr.x1 - S.scr.x0, sh = S.scr.y1 - S.scr.y0;
    if (abs(sw - SIM_W) <= 4 && abs(sh - SIM_H) <= 4) {
        S.scr.x0 += (sw - SIM_W) / 2;
        S.scr.y0 += (sh - SIM_H) / 2;
        S.scr.x1 = S.scr.x0 + SIM_W;
        S.scr.y1 = S.scr.y0 + SIM_H;
    }
    for (int i = 0; i < 5; i++) S.skey[i] = scale_rect(sk_skey[i], skin_w, skin_h);
    for (int i = 0; i < 6; i++) S.rbtn[i] = scale_rect(sk_rbtn[i], skin_w, skin_h);
    for (int c = 0; c < 20; c++) {
        S.pad_x0[c] = (int)lroundf(sk_pad_x0[c] * (float)skin_w);
        S.pad_x1[c] = (int)lroundf(sk_pad_x1[c] * (float)skin_w);
    }
    for (int r = 0; r < 8; r++) {
        S.pad_y0[r] = (int)lroundf(sk_pad_y0[r] * (float)skin_h);
        S.pad_y1[r] = (int)lroundf(sk_pad_y1[r] * (float)skin_h);
    }
    for (int k = 0; k < 15; k++) {
        float nx = 0.380750f + (float)(k % 5) * 0.092250f;
        float ny = 0.123306f + (float)(k / 5) * 0.120766f;
        S.knob_cx[k] = (int)lroundf(nx * (float)skin_w);
        S.knob_cy[k] = (int)lroundf(ny * (float)skin_h);
    }
    S.knob_r = (int)lroundf(0.018000f * (float)skin_w);
    S.enc_cx = (int)lroundf(0.063250f * (float)skin_w);
    S.enc_cy = (int)lroundf(0.364160f * (float)skin_h);
    S.enc_r  = (int)lroundf(0.022000f * (float)skin_w);

    skin_loaded = 1;
    return 0;
}

static void calc_layout(int scale, panel_layout_t *l, int *w, int *h)
{
    if (scale < 1) scale = 1;
    l->sx = M; l->sy = M; l->sw = SIM_W * scale; l->sh = SIM_H * scale;
    l->kx = M; l->ky = l->sy + l->sh + 12; l->kw = l->sw / 5;
    l->gx = l->sx + l->sw + 32; l->gy = M + 18;
    int gw = 20 * CELL + XGAP;
    l->bx = l->gx + gw + 20; l->by = l->gy;
    l->nx = l->gx + KNOB_R + 4; l->ny = l->gy + 8 * CELL + 30 + KNOB_R;
    l->ex = l->nx + 5 * KNOB_P + 40; l->ey = l->ny + KNOB_P;
    if (w) *w = l->bx + BTN_W + M;
    if (h) {
        int h1 = l->ky + BTN_H + 70;
        int h2 = l->ny + 2 * KNOB_P + KNOB_R + 24;
        *h = (h1 > h2 ? h1 : h2) + 24;
    }
}

void sim_panel_layout(sim_panel_t *p, int scale)
{
    p->scale = scale;
    if (skin_loaded) {
        p->w = skin_w;
        p->h = skin_h;
        return;
    }
    panel_layout_t l;
    calc_layout(scale, &l, &p->w, &p->h);
}

static void fill(uint32_t *b, int bw, int bh, int x0, int y0, int x1, int y1, uint32_t c)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > bw) x1 = bw;
    if (y1 > bh) y1 = bh;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) b[y * bw + x] = c;
}

static void frame(uint32_t *b, int bw, int bh, int x0, int y0, int x1, int y1, uint32_t c)
{
    fill(b, bw, bh, x0, y0, x1, y0 + 1, c);
    fill(b, bw, bh, x0, y1 - 1, x1, y1, c);
    fill(b, bw, bh, x0, y0, x0 + 1, y1, c);
    fill(b, bw, bh, x1 - 1, y0, x1, y1, c);
}

static void disc(uint32_t *b, int bw, int bh, int cx, int cy, int r, uint32_t c)
{
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++)
            if (x * x + y * y <= r * r && cx + x >= 0 && cy + y >= 0 && cx + x < bw && cy + y < bh)
                b[(cy + y) * bw + cx + x] = c;
}

static void text(uint32_t *b, int bw, int bh, int x, int y, uint32_t c, const char *s)
{
    sim_font_text(b, bw, bh, font_space10_start, x, y, c, s);
}

static uint32_t lit(uint32_t led, uint32_t off)
{
    if (led == 0) return off;
    /* Show dim LED values visibly: scale so the brightest channel is >= 96. */
    int r = (led >> 16) & 255, g = (led >> 8) & 255, bl = led & 255;
    int mx = r > g ? (r > bl ? r : bl) : (g > bl ? g : bl);
    if (mx < 96) { r = r * 96 / mx; g = g * 96 / mx; bl = bl * 96 / mx; }
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

static void blend_px(uint32_t *dst, uint32_t rgb, int a)
{
    uint32_t bg = *dst;
    int br = (bg >> 16) & 255, bgc = (bg >> 8) & 255, bb = bg & 255;
    int fr = (rgb >> 16) & 255, fg = (rgb >> 8) & 255, fb = rgb & 255;
    int ia = 255 - a;
    int rr = (br * ia + fr * a) / 255;
    int rg = (bgc * ia + fg * a) / 255;
    int rb = (bb * ia + fb * a) / 255;
    *dst = ((uint32_t)rr << 16) | ((uint32_t)rg << 8) | (uint32_t)rb;
}

static void draw_aa_line(uint32_t *buf, int bw, int bh,
                         float x0, float y0, float x1, float y1,
                         float rad, uint32_t rgb)
{
    int minx = (int)floorf((x0 < x1 ? x0 : x1) - rad - 1.0f);
    int maxx = (int)ceilf((x0 > x1 ? x0 : x1) + rad + 1.0f);
    int miny = (int)floorf((y0 < y1 ? y0 : y1) - rad - 1.0f);
    int maxy = (int)ceilf((y0 > y1 ? y0 : y1) + rad + 1.0f);
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= bw) maxx = bw - 1;
    if (maxy >= bh) maxy = bh - 1;
    float vx = x1 - x0, vy = y1 - y0;
    float len2 = vx * vx + vy * vy;
    if (len2 < 1e-4f) return;
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float wx = (float)x - x0, wy = (float)y - y0;
            float t = (wx * vx + wy * vy) / len2;
            if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
            float dx = wx - t * vx, dy = wy - t * vy;
            float d = sqrtf(dx * dx + dy * dy);
            if (d < rad + 1.0f) {
                float cov = rad + 0.5f - d;
                if (cov > 1.0f) cov = 1.0f;
                if (cov > 0.0f) blend_px(&buf[y * bw + x], rgb, (int)(cov * 255.0f));
            }
        }
    }
}

static void draw_aa_ring(uint32_t *buf, int bw, int bh,
                         float cx, float cy, float rad, float thick,
                         uint32_t rgb, int alpha)
{
    int minx = (int)floorf(cx - rad - thick - 1.0f);
    int maxx = (int)ceilf(cx + rad + thick + 1.0f);
    int miny = (int)floorf(cy - rad - thick - 1.0f);
    int maxy = (int)ceilf(cy + rad + thick + 1.0f);
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= bw) maxx = bw - 1;
    if (maxy >= bh) maxy = bh - 1;
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float dx = (float)x - cx, dy = (float)y - cy;
            float d = fabsf(sqrtf(dx * dx + dy * dy) - rad);
            if (d < thick + 1.0f) {
                float cov = thick + 0.5f - d;
                if (cov > 1.0f) cov = 1.0f;
                if (cov > 0.0f) blend_px(&buf[y * bw + x], rgb, (int)(cov * (float)alpha));
            }
        }
    }
}

static void draw_skin_screen(uint32_t *buf, int bw, int bh, const uint32_t *scr)
{
    fill(buf, bw, bh, S.glass.x0, S.glass.y0, S.glass.x1, S.glass.y1, 0x0A0C0E);
    int sw = S.scr.x1 - S.scr.x0, sh = S.scr.y1 - S.scr.y0;
    if (sw <= 0 || sh <= 0) return;
    if (sw == SIM_W && sh == SIM_H) {
        for (int y = 0; y < SIM_H; y++)
            memcpy(&buf[(S.scr.y0 + y) * bw + S.scr.x0], &scr[y * SIM_W], SIM_W * 4);
        return;
    }
    for (int y = 0; y < sh; y++) {
        float sy = ((float)y + 0.5f) * (float)SIM_H / (float)sh - 0.5f;
        int y0 = (int)floorf(sy), y1 = y0 + 1;
        float fy = sy - (float)y0;
        if (y0 < 0) { y0 = 0; fy = 0.0f; }
        if (y1 >= SIM_H) y1 = SIM_H - 1;
        uint32_t *row = &buf[(S.scr.y0 + y) * bw + S.scr.x0];
        for (int x = 0; x < sw; x++) {
            float sx = ((float)x + 0.5f) * (float)SIM_W / (float)sw - 0.5f;
            int x0 = (int)floorf(sx), x1 = x0 + 1;
            float fx = sx - (float)x0;
            if (x0 < 0) { x0 = 0; fx = 0.0f; }
            if (x1 >= SIM_W) x1 = SIM_W - 1;
            uint32_t c00 = scr[y0 * SIM_W + x0], c10 = scr[y0 * SIM_W + x1];
            uint32_t c01 = scr[y1 * SIM_W + x0], c11 = scr[y1 * SIM_W + x1];
            float w00 = (1.0f - fx) * (1.0f - fy);
            float w10 = fx * (1.0f - fy);
            float w01 = (1.0f - fx) * fy;
            float w11 = fx * fy;
            int r = (int)(((c00 >> 16) & 255) * w00 + ((c10 >> 16) & 255) * w10 +
                          ((c01 >> 16) & 255) * w01 + ((c11 >> 16) & 255) * w11);
            int g = (int)(((c00 >> 8) & 255) * w00 + ((c10 >> 8) & 255) * w10 +
                          ((c01 >> 8) & 255) * w01 + ((c11 >> 8) & 255) * w11);
            int b = (int)((c00 & 255) * w00 + (c10 & 255) * w10 +
                          (c01 & 255) * w01 + (c11 & 255) * w11);
            row[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}

static void draw_skin_btn(uint32_t *buf, int bw, int bh, srect_t r, int ch, uint32_t led)
{
    int down = sim_mux_down(ch);
    if (!down && !led) return;
    uint32_t c = down ? 0xFFFFFF : lit(led, 0);
    int alpha = down ? 72 : 120;
    for (int y = r.y0 + 2; y < r.y1 - 2; y++)
        for (int x = r.x0 + 2; x < r.x1 - 2; x++)
            blend_px(&buf[y * bw + x], c, alpha);
    if (down)
        frame(buf, bw, bh, r.x0 + 1, r.y0 + 1, r.x1 - 1, r.y1 - 1, 0xFFC533);
}

static void draw_skin_panel(const sim_panel_t *p, uint32_t *buf)
{
    int bw = p->w, bh = p->h;
    memcpy(buf, skin_bg, (size_t)bw * (size_t)bh * 4);

    uint32_t *scr = malloc((size_t)SIM_W * SIM_H * sizeof(uint32_t));
    if (scr) {
        sim_display_front(scr);
        draw_skin_screen(buf, bw, bh, scr);
        free(scr);
    }

    /* 5 screen keys & 6 right buttons */
    for (int i = 0; i < 5; i++)
        draw_skin_btn(buf, bw, bh, S.skey[i], sim_screen_key_ch[i], 0);
    for (int i = 0; i < 6; i++)
        draw_skin_btn(buf, bw, bh, S.rbtn[i], sim_right_btn_ch[i], sim_led_button(i));

    /* 8x20 silicone RGB pads */
    for (int r = 0; r < 8; r++) {
        int y0 = S.pad_y0[r], y1 = S.pad_y1[r];
        for (int c = 0; c < 20; c++) {
            int x0 = S.pad_x0[c], x1 = S.pad_x1[c];
            uint32_t led = sim_led_pad(r, c);
            if (led != 0) {
                int lr = (led >> 16) & 255, lg = (led >> 8) & 255, lb = led & 255;
                int mx = lr > lg ? (lr > lb ? lr : lb) : (lg > lb ? lg : lb);
                if (mx > 0) {
                    /* Lift dim LEDs visibly and push bright steps to vivid neon glow. */
                    int target = mx < 36 ? 115 : (175 + (mx - 36) * 80 / 219);
                    if (target > 255) target = 255;
                    lr = lr * target / mx;
                    lg = lg * target / mx;
                    lb = lb * target / mx;
                    if (lr > 255) lr = 255;
                    if (lg > 255) lg = 255;
                    if (lb > 255) lb = 255;
                }
                uint32_t glow_rgb = ((uint32_t)lr << 16) | ((uint32_t)lg << 8) | (uint32_t)lb;
                /* Soft 2px outer bezel glow */
                int gy0 = y0 > 1 ? y0 - 2 : 0, gy1 = y1 + 2 < bh ? y1 + 2 : bh;
                int gx0 = x0 > 1 ? x0 - 2 : 0, gx1 = x1 + 2 < bw ? x1 + 2 : bw;
                for (int y = gy0; y < gy1; y++) {
                    for (int x = gx0; x < gx1; x++) {
                        if (x >= x0 && x < x1 && y >= y0 && y < y1) continue;
                        blend_px(&buf[y * bw + x], glow_rgb, 48);
                    }
                }
                for (int y = y0; y < y1; y++) {
                    for (int x = x0; x < x1; x++) {
                        uint32_t bg = buf[y * bw + x];
                        int bgr = (bg >> 16) & 255, bgg = (bg >> 8) & 255, bgb = bg & 255;
                        int lum = (bgr + bgg + bgb) / 3;
                        /* Preserve rounded pad corners via photo luminance. */
                        int a = (lum - 40) * 255 / 140;
                        if (a <= 0) continue;
                        if (a > 255) a = 255;
                        int tr = (lr * (115 + lum)) / 310;
                        int tg = (lg * (115 + lum)) / 310;
                        int tb = (lb * (115 + lum)) / 310;
                        if (tr > 255) tr = 255;
                        if (tg > 255) tg = 255;
                        if (tb > 255) tb = 255;
                        uint32_t lit_rgb = ((uint32_t)tr << 16) | ((uint32_t)tg << 8) | (uint32_t)tb;
                        blend_px(&buf[y * bw + x], lit_rgb, a * 245 / 255);
                    }
                }
            }
            if (sim_pad_down(r, c))
                frame(buf, bw, bh, x0, y0, x1, y1, 0xFFFFFF);
        }
    }

    /* 15 knobs */
    int dk = __atomic_load_n(&drag_knob, __ATOMIC_RELAXED);
    for (int k = 0; k < 15; k++) {
        float cx = (float)S.knob_cx[k], cy = (float)S.knob_cy[k];
        float rad = (float)S.knob_r;
        int v = sim_knob_get(k);
        float ang = -2.3561945f + ((float)v / 4095.0f) * 4.7123890f;
        float dx = sinf(ang), dy = -cosf(ang);
        draw_aa_line(buf, bw, bh,
                     cx + dx * (rad * 0.25f), cy + dy * (rad * 0.25f),
                     cx + dx * (rad * 0.85f), cy + dy * (rad * 0.85f),
                     1.4f, dk == k ? 0xFFC533 : 0xE8E8EE);
        if (dk == k)
            draw_aa_ring(buf, bw, bh, cx, cy, rad + 2.0f, 1.3f, 0xFFC533, 210);
    }

    /* encoder push ring */
    if (sim_mux_down(SIM_ENC_PUSH_CH))
        draw_aa_ring(buf, bw, bh, (float)S.enc_cx, (float)S.enc_cy,
                     (float)S.enc_r + 1.0f, 1.8f, 0xFFC533, 220);
}

void sim_panel_draw(const sim_panel_t *p, uint32_t *buf, const char *status)
{
    if (skin_loaded) {
        (void)status;
        draw_skin_panel(p, buf);
        return;
    }
    panel_layout_t L;
    calc_layout(p->scale, &L, NULL, NULL);
    int bw = p->w, bh = p->h, s = p->scale;
    fill(buf, bw, bh, 0, 0, bw, bh, 0x1C1C20);

    /* screen */
    uint32_t *scr = malloc((size_t)SIM_W * SIM_H * sizeof(uint32_t));
    if (scr) {
        sim_display_front(scr);
        frame(buf, bw, bh, L.sx - 2, L.sy - 2, L.sx + L.sw + 2, L.sy + L.sh + 2, 0x000000);
        for (int y = 0; y < SIM_H * s; y++) {
            uint32_t *row = &buf[(L.sy + y) * bw + L.sx];
            const uint32_t *src = &scr[(y / s) * SIM_W];
            for (int x = 0; x < SIM_W * s; x++) row[x] = src[x / s];
        }
        free(scr);
    }

    /* screen keys */
    for (int i = 0; i < 5; i++) {
        int x0 = L.kx + i * L.kw + 3, x1 = L.kx + (i + 1) * L.kw - 3;
        int ch = sim_screen_key_ch[i];
        fill(buf, bw, bh, x0, L.ky, x1, L.ky + BTN_H, sim_mux_down(ch) ? 0x8A8A96 : 0x3A3A42);
        char l[32];
        snprintf(l, sizeof l, "F%d  mux %d", i + 1, ch);
        text(buf, bw, bh, x0 + 6, L.ky + 10, 0xE0E0E0, l);
    }
    text(buf, bw, bh, L.kx, L.ky + BTN_H + 8, 0x9090A0,
         "screen keys F1-F5   right buttons 1-6   encoder: wheel / Up Down, push = Enter");
    text(buf, bw, bh, L.kx, L.ky + BTN_H + 24, 0x9090A0,
         "pads row 1: QWERTYUI ASDFGHJK   F12 screenshot   Esc quit");

    /* pad grid: keypad ids, row * 20 + col; columns 16..19 are right-hand pads */
    text(buf, bw, bh, L.gx, L.gy - 16, 0x9090A0, "PADS 8 x 20  (LED colours via hal_leds.c)");
    text(buf, bw, bh, L.gx + 16 * CELL + XGAP, L.gy - 16, 0x9090A0, "cols 16-19 = 4 right pads");
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 20; c++) {
            int x0 = L.gx + c * CELL + (c >= 16 ? XGAP : 0), y0 = L.gy + r * CELL;
            uint32_t off = c >= 16 ? 0x26262C : 0x34343C;
            fill(buf, bw, bh, x0, y0, x0 + CELL - GAP, y0 + CELL - GAP, lit(sim_led_pad(r, c), off));
            if (sim_pad_down(r, c))
                frame(buf, bw, bh, x0, y0, x0 + CELL - GAP, y0 + CELL - GAP, 0xFFFFFF);
        }

    /* right buttons */
    for (int i = 0; i < 6; i++) {
        int y0 = L.by + i * (BTN_H + 8), ch = sim_right_btn_ch[i];
        fill(buf, bw, bh, L.bx, y0, L.bx + BTN_W, y0 + BTN_H,
             sim_mux_down(ch) ? 0x8A8A96 : lit(sim_led_button(i), 0x3A3A42));
        char l[24];
        snprintf(l, sizeof l, "%d mux %d", i + 1, ch);
        text(buf, bw, bh, L.bx + 6, y0 + 10, 0xE0E0E0, l);
    }

    /* knobs */
    int dk = __atomic_load_n(&drag_knob, __ATOMIC_RELAXED);
    for (int k = 0; k < 15; k++) {
        int cx = L.nx + (k % 5) * KNOB_P, cy = L.ny + (k / 5) * KNOB_P;
        disc(buf, bw, bh, cx, cy, KNOB_R, dk == k ? 0x5A5A66 : 0x3A3A42);
        int v = sim_knob_get(k);
        int len = (KNOB_R * 2 - 6) * v / 4095;
        fill(buf, bw, bh, cx - KNOB_R + 3, cy + KNOB_R - 6, cx - KNOB_R + 3 + len, cy + KNOB_R - 3, 0xFFC533);
        char l[16];
        snprintf(l, sizeof l, "K%d", k + 1);
        text(buf, bw, bh, cx - 8, cy - 8, 0xE0E0E0, l);
    }
    text(buf, bw, bh, L.nx - KNOB_R, L.ny - KNOB_R - 18, 0x9090A0, "KNOBS 1-15: drag up/down or wheel");

    /* encoder */
    disc(buf, bw, bh, L.ex, L.ey, 34, sim_mux_down(SIM_ENC_PUSH_CH) ? 0x8A8A96 : 0x44444E);
    disc(buf, bw, bh, L.ex, L.ey, 26, 0x2A2A30);
    text(buf, bw, bh, L.ex - 22, L.ey - 8, 0xE0E0E0, "ENC");
    text(buf, bw, bh, L.ex - 40, L.ey + 40, 0x9090A0, "click = push");

    /* status bar */
    fill(buf, bw, bh, 0, bh - 22, bw, bh, 0x101014);
    text(buf, bw, bh, 8, bh - 18, 0xFFC533, status);
}

static int in_rect(srect_t r, int x, int y)
{
    return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
}

static int hit_pad(const panel_layout_t *L, int x, int y)
{
    if (skin_loaded) {
        for (int r = 0; r < 8; r++) {
            if (y < S.pad_y0[r] || y >= S.pad_y1[r]) continue;
            for (int c = 0; c < 20; c++)
                if (x >= S.pad_x0[c] && x < S.pad_x1[c]) return r * 20 + c;
        }
        return -1;
    }
    for (int c = 0; c < 20; c++) {
        int x0 = L->gx + c * CELL + (c >= 16 ? XGAP : 0);
        if (x < x0 || x >= x0 + CELL - GAP) continue;
        int r = (y - L->gy) / CELL;
        if (y < L->gy || r >= 8 || (y - L->gy) % CELL >= CELL - GAP) return -1;
        return r * 20 + c;
    }
    return -1;
}

static int hit_mux(const panel_layout_t *L, int x, int y)
{
    if (skin_loaded) {
        for (int i = 0; i < 5; i++)
            if (in_rect(S.skey[i], x, y)) return sim_screen_key_ch[i];
        for (int i = 0; i < 6; i++)
            if (in_rect(S.rbtn[i], x, y)) return sim_right_btn_ch[i];
        int dx = x - S.enc_cx, dy = y - S.enc_cy;
        if (dx * dx + dy * dy <= S.enc_r * S.enc_r) return SIM_ENC_PUSH_CH;
        return -1;
    }
    if (y >= L->ky && y < L->ky + BTN_H && x >= L->kx && x < L->kx + 5 * L->kw)
        return sim_screen_key_ch[(x - L->kx) / L->kw];
    if (x >= L->bx && x < L->bx + BTN_W && y >= L->by) {
        int i = (y - L->by) / (BTN_H + 8);
        if (i < 6 && (y - L->by) % (BTN_H + 8) < BTN_H) return sim_right_btn_ch[i];
    }
    int dx = x - L->ex, dy = y - L->ey;
    if (dx * dx + dy * dy <= 34 * 34) return SIM_ENC_PUSH_CH;
    return -1;
}

static int hit_knob(const panel_layout_t *L, int x, int y)
{
    if (skin_loaded) {
        for (int k = 0; k < 15; k++) {
            int dx = x - S.knob_cx[k], dy = y - S.knob_cy[k];
            if (dx * dx + dy * dy <= S.knob_r * S.knob_r) return k;
        }
        return -1;
    }
    for (int k = 0; k < 15; k++) {
        int dx = x - (L->nx + (k % 5) * KNOB_P), dy = y - (L->ny + (k / 5) * KNOB_P);
        if (dx * dx + dy * dy <= KNOB_R * KNOB_R) return k;
    }
    return -1;
}

void sim_panel_mouse(const sim_panel_t *p, int x, int y, int button, int down)
{
    panel_layout_t L;
    if (!skin_loaded) calc_layout(p->scale, &L, NULL, NULL);
    if (button == 4 || button == 5) {                 /* wheel */
        if (!down) return;
        int d = button == 4 ? 1 : -1;
        int k = hit_knob(&L, x, y);
        if (k >= 0) { sim_knob_set(k, sim_knob_get(k) + d * 64); return; }
        sim_encoder_turn(d);
        return;
    }
    if (button != 1) return;
    if (down) {
        int pad = hit_pad(&L, x, y);
        if (pad >= 0) { held_pad = pad; sim_pad(pad / 20, pad % 20, 1); return; }
        int ch = hit_mux(&L, x, y);
        if (ch >= 0) { held_mux = ch; sim_mux(ch, 1); return; }
        int k = hit_knob(&L, x, y);
        if (k >= 0) {
            __atomic_store_n(&drag_knob, k, __ATOMIC_RELAXED);
            drag_y0 = y; drag_v0 = sim_knob_get(k);
            sim_knob_touch(k, 1);
        }
    } else {
        if (held_pad >= 0) { sim_pad(held_pad / 20, held_pad % 20, 0); held_pad = -1; }
        if (held_mux >= 0) { sim_mux(held_mux, 0); held_mux = -1; }
        int dk = __atomic_load_n(&drag_knob, __ATOMIC_RELAXED);
        if (dk >= 0) {
            sim_knob_touch(dk, 0);
            __atomic_store_n(&drag_knob, -1, __ATOMIC_RELAXED);
        }
    }
}

void sim_panel_motion(const sim_panel_t *p, int x, int y)
{
    (void)p; (void)x;
    int dk = __atomic_load_n(&drag_knob, __ATOMIC_RELAXED);
    if (dk >= 0) sim_knob_set(dk, drag_v0 + (drag_y0 - y) * 16);
}
