/* SPDX-License-Identifier: MIT */
/* sim_font.c -- draw with an EVE .eve font block into a host RGB buffer.
 *
 * Shared by the rasteriser backend and the BT8xx emulator backend: the
 * screen path is different, but the panel labels and the rasteriser's
 * ROM-font fallback use the same linked font objects.
 */
#include "sim.h"

int sim_font_height(const uint8_t *block)
{
    return (int)(block[0x8C] | (block[0x8D] << 8));
}

int sim_font_text(uint32_t *buf, int bw, int bh, const uint8_t *block,
                  int x, int y, uint32_t rgb, const char *s)
{
    int stride = block[0x84] | (block[0x85] << 8);
    int fw = block[0x88] | (block[0x89] << 8);
    int fh = sim_font_height(block);
    const uint8_t *glyphs = block + 0x94;
    for (; *s; s++) {
        uint8_t c = (uint8_t)*s;
        if (c < 32 || c > 126) continue;
        const uint8_t *gl = glyphs + (c - 32) * stride * fh;
        for (int j = 0; j < fh; j++) {
            for (int i = 0; i < fw; i++) {
                uint8_t v = gl[j * stride + i / 2];
                int a = ((i & 1) ? (v & 15) : (v >> 4)) * 17;
                int X = x + i, Y = y + j;
                if (a == 0 || X < 0 || Y < 0 || X >= bw || Y >= bh) continue;
                uint32_t o = buf[Y * bw + X];
                int r = (((rgb >> 16) & 255) * a + ((o >> 16) & 255) * (255 - a)) / 255;
                int gg = (((rgb >> 8) & 255) * a + ((o >> 8) & 255) * (255 - a)) / 255;
                int b = ((rgb & 255) * a + (o & 255) * (255 - a)) / 255;
                buf[Y * bw + X] = ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
            }
        }
        x += block[c];
    }
    return x;
}
