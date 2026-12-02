/* SPDX-License-Identifier: MIT */
/* libplay: hal_video -- 320x200 RGB565 frame path to the EVE/FT81x panel.
 * Rules: all RAM_CMD writes go through hal_eve_cmd.c; format 7 is RGB565;
 *        needs the .sdram_video window (video.ld or app.ld)
 * Public API: hal_video_display_rects(), hal_video_display_test(),
 *             hal_video_present_rgb565(), hal_video_frames()
 *
 * A frame is 320x200 RGB565 (128,000 bytes), copied to an SDRAM staging
 * buffer, uploaded to one of two RAM_G buffers and drawn at y=20.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "hal_eve_cmd.h"
#include "mk66_regs.h"

#define FRAME_W 320
#define FRAME_H 200
/* Two RAM_G buffers: the EVE may still be reading the previous frame
 * while the next one is uploaded. */
#define FRAME_ADDR0 0x00010000u
#define FRAME_ADDR1 0x00030000u
#define FRAME_STRIDE (FRAME_W * 2)

/* SDRAM: see libplay/video.ld (.sdram_video). */
static uint16_t frame_rgb[FRAME_W * FRAME_H]
    __attribute__((section(".sdram_video")));

static uint32_t frame_addr = FRAME_ADDR0;
static volatile uint32_t video_frames;

/* All SPI2 traffic goes through hal_spi2_xfer(): one synchronous byte at a
 * time, like the hardware.  No FIFO pacing or TCF handling here, so nothing is
 * left queued when CS# rises and no stale flag can misalign the next read. */
static inline void spi_push8(uint8_t b) { (void)hal_spi2_xfer(b); }

/* EVE CS# is PD15, exactly as in hal_display.c. */
static void eve_cs_low(void)  { GPIOD->GPIOD_PCOR = (1u << 15); }
static void eve_cs_high(void) { GPIOD->GPIOD_PSOR = (1u << 15); }

static void ram_g_header(uint32_t addr)
{
    spi_push8((uint8_t)(0x80u | ((addr >> 16) & 0x0Fu)));
    spi_push8((uint8_t)(addr >> 8));
    spi_push8((uint8_t)addr);
}

static void upload_frame(void)
{
    const uint8_t *p = (const uint8_t *)frame_rgb;

    /* Byte frames, exactly like the hardware EVE stream (CTAR FMSZ=7). */
    hal_eve_busy_enter();
    eve_cs_low();
    ram_g_header(frame_addr);
    for (uint32_t i = 0; i < FRAME_W * FRAME_H * 2; i++)
        spi_push8(p[i]);
    eve_cs_high();
    hal_eve_busy_leave();
}

/* Hand the list to the one command-FIFO writer.  eve_cmd_begin() waits for
 * the coprocessor to drain the previous page; eve_cmd_end() splits at the
 * 4 KiB wrap and publishes REG_CMD_WRITE in its own CS frame. */
static void write_cmd_list(const uint32_t *words, uint32_t nwords)
{
    eve_cmd_begin();
    for (uint32_t i = 0; i < nwords; i++)
        eve_cmd_word(words[i]);
    eve_cmd_end();
}

static void draw_frame(void)
{
    uint32_t words[] = {
        0xFFFFFF00u,                              /* CMD_DLSTART */
        0x02000000u,                              /* CLEAR_COLOR_RGB black */
        0x26000007u,                              /* CLEAR */
        0x04000000u | 0x00FFFFFFu,                /* COLOR_RGB white */
        0x05000000u,                              /* BITMAP_HANDLE 0 */
        0x01000000u | frame_addr,                 /* BITMAP_SOURCE */
        0x07000000u | (7u << 19) | (FRAME_STRIDE << 9) | FRAME_H,  /* format 7 = RGB565 (FT81x) */
        0x08000000u | (FRAME_W << 9) | FRAME_H,     /* BITMAP_SIZE */
        0x1F000001u,                              /* BEGIN(BITMAPS) */
        0x40000000u | (0u << 15) | (20u * 16u),   /* VERTEX2F(0,20) */
        0x21000000u,                              /* END */
        0x00000000u,                              /* DISPLAY */
        0xFFFFFF01u,                              /* CMD_SWAP */
    };
    write_cmd_list(words, sizeof(words) / 4);
    hal_debug_video[6] = hal_eve_read_reg(frame_addr); /* first RAM_G word */
    hal_debug_video[7] = hal_eve_read_reg(0x302000u);  /* EVE REG_ID */
    frame_addr = (frame_addr == FRAME_ADDR0) ? FRAME_ADDR1 : FRAME_ADDR0;
}

static void draw_bitmap_list(uint32_t addr)
{
    uint32_t words[] = {
        0xFFFFFF00u,                              /* CMD_DLSTART */
        0x02000000u,                              /* CLEAR_COLOR_RGB black */
        0x26000007u,                              /* CLEAR */
        0x04000000u | 0x00FFFFFFu,                /* COLOR_RGB white */
        0x05000000u,                              /* BITMAP_HANDLE 0 */
        0x01000000u | addr,                       /* BITMAP_SOURCE */
        0x07000000u | (7u << 19) | (FRAME_STRIDE << 9) | FRAME_H,  /* format 7 = RGB565 (FT81x) */
        0x08000000u | (FRAME_W << 9) | FRAME_H,     /* BITMAP_SIZE */
        0x1F000001u,                              /* BEGIN(BITMAPS) */
        0x40000000u | (0u << 15) | (20u * 16u),   /* VERTEX2F(0,20) */
        0x21000000u,                              /* END */
        0x00000000u,                              /* DISPLAY */
        0xFFFFFF01u,                              /* CMD_SWAP */
    };
    write_cmd_list(words, sizeof(words) / 4);
    hal_debug_video[6] = hal_eve_read_reg(addr);   /* first RAM_G word */
    hal_debug_video[7] = hal_eve_read_reg(0x302000u); /* EVE REG_ID */
}

static void draw_rect_list(void)
{
    uint32_t words[] = {
        0xFFFFFF00u,                              /* CMD_DLSTART */
        0x02000000u,                              /* CLEAR_COLOR_RGB black */
        0x26000007u,                              /* CLEAR */

        0x04000000u | 0x000000FFu,                /* COLOR_RGB value 1 */
        0x1F000009u,                              /* BEGIN(RECTS=9) */
        0x40000000u | (0u << 15) | (240u * 16u),
        0x40000000u | ((40u * 16u) << 15) | (280u * 16u),
        0x21000000u,

        0x04000000u | 0x0000FF00u,                /* COLOR_RGB value 2 */
        0x1F000009u,
        0x40000000u | ((60u * 16u) << 15) | (240u * 16u),
        0x40000000u | ((100u * 16u) << 15) | (280u * 16u),
        0x21000000u,

        0x04000000u | 0x00FF0000u,                /* COLOR_RGB value 3 */
        0x1F000009u,
        0x40000000u | ((120u * 16u) << 15) | (240u * 16u),
        0x40000000u | ((160u * 16u) << 15) | (280u * 16u),
        0x21000000u,

        0x00000000u,                              /* DISPLAY */
        0xFFFFFF01u,                              /* CMD_SWAP */
    };
    write_cmd_list(words, sizeof(words) / 4);
    hal_debug_video[6] = 0;
    hal_debug_video[7] = hal_eve_read_reg(0x302000u); /* EVE REG_ID */
}

/* Prove the EVE is answering before any RAM_G/RAM_CMD traffic.  If REG_ID
 * is not 0x7C, hal_display_recover() re-runs the hardware bring-up (local reset,
 * no board power cycle).  A failed recovery skips the frame instead of
 * streaming 128 KiB into a chip that is not there. */
static int eve_sync(void)
{
    if (!hal_display_check()) {
        if (hal_display_recover() != 0)
            return 0;
    }
    return 1;
}

void hal_video_display_rects(void)
{
    if (!eve_sync()) return;
    draw_rect_list();
}

void hal_video_display_test(void)
{
    if (!eve_sync()) return;

    /* Four quadrants in the visible left 240 columns; the right 80
     * columns stay black because the panel is 240 wide. */
    for (uint32_t y = 0; y < FRAME_H; y++) {
        for (uint32_t x = 0; x < FRAME_W; x++) {
            uint16_t c = 0x0000u;
            if (x < 120u && y < 100u)
                c = 0xF800u;                      /* red   */
            else if (x >= 120u && x < 240u && y < 100u)
                c = 0x07E0u;                      /* green */
            else if (x < 120u && y >= 100u)
                c = 0x001Fu;                      /* blue  */
            else if (x >= 120u && x < 240u && y >= 100u)
                c = 0xFFFFu;                      /* white */
            frame_rgb[y * FRAME_W + x] = c;
        }
    }

    uint32_t addr = frame_addr;
    upload_frame();
    draw_bitmap_list(addr);
    frame_addr = (frame_addr == FRAME_ADDR0) ? FRAME_ADDR1 : FRAME_ADDR0;
}

void hal_video_test_colour(uint16_t c)
{
    if (!eve_sync()) return;
    for (uint32_t i = 0; i < FRAME_W * FRAME_H; i++)
        frame_rgb[i] = c;
    upload_frame();
    draw_frame();
}

void hal_video_present_rgb565(const uint16_t *src)
{
    if (!eve_sync()) return;
    for (uint32_t i = 0; i < FRAME_W * FRAME_H; i++)
        frame_rgb[i] = src[i];
    upload_frame();
    draw_frame();
    video_frames++;
}

uint32_t hal_video_frames(void) { return video_frames; }
