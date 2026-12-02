/* SPDX-License-Identifier: MIT */
/* hal_debug.h -- diagnostics that libplay exposes over USB EP0.
 *
 * Every libplay image answers these vendor IN requests (bmRequestType 0xC0)
 * on EP0, in both the plain and the USB-MIDI build.  The host tools use them:
 * tools/play_flash.py (0x42, 0x48), tools/selftest_read.py (0x42) and
 * tools/play_screenshot.py (0x49, 0x4A).  All words are little-endian.
 *
 *   0x42  status block, up to 256 bytes (layout below)
 *   0x48  app flash read-back: wValue = 64-byte chunk index, 0..0xB0FFF.
 *         Any host with USB access can read the application image.
 *   0x49  screen snapshot data: wValue = chunk; 4-byte header
 *         (0xA5A50000|chunk = data, 0xDEAD0000|chunk = EVE busy, retry,
 *         0xBAD00000|chunk = no snapshot) + 60 bytes (play_hal.h)
 *   0x4A  snapshot control: wValue 0 = start, 1 = status
 *   0x4B  SD failure record: hal_sd_last_fail, hal_debug_sd[11..12],
 *         hal_sd_dbg[0..15] (104 bytes)
 *   0x4E  host command inject: wValue low byte = kind, high byte = a,
 *         wIndex = b; 4-byte reply [accepted, ring free, 0, 0].  Kinds:
 *         1/2 pad down/up (a = pad id), 3/4 button down/up (a = mux
 *         channel), 5 knob (a = knob, b = int16 detents), 6 encoder
 *         (b = detents), 7 MIDI (a = status, b = data1 | data2 << 8, fed
 *         to the USB-MIDI receive path), 9 text command (a: 1 PING,
 *         2 PLAY, 3 STOP, 4 STATS, 5 CRC).  The app drains kinds 1-6/9
 *         (composer SOAK builds; tools/board_link.py).
 *   0x4D  EVE state dump: wValue 0xFFFF = header, else chunk; wIndex
 *         0 = RAM_G, 1 = RAM_DL, 2 = registers (HAL_EVE_DUMP_* in play_hal.h)
 *
 * 0x42 status block (byte offsets):
 *     0      hal_debug_stage (0x1x = hal_init(), then app-defined)
 *     1      hal_debug_sub
 *     2..13  boot record words [0..2] (stage/fault, CFSR, HFSR; play_hal.h)
 *    14..17  hal_build_id (the image CRC32, see hal_app_id)
 *    18..49  hal_debug_sd[0..7]
 *    50..89  hal_debug_video[0..9]
 *    90..121 hal_debug_input[0..7]
 *   122..125 RAM_G upload retries (low 16) | failed uploads (high 16)
 *   126, 127 USB bus resets, SETUP packets handled (saturating bytes)
 *   128..143 hal_debug_extra[0..1], SPI2 timeouts, max EVE display-list size
 *   144..223 per-IRQ cost, 16 bytes per hal_irq_id: count, rate/s,
 *            mean cycles, max cycles
 *   224..239 I2C errors, I2C recoveries, pin-claim faults, first pin fault
 *   240..255 hal_debug_misc[0..3], free for the app
 *
 * Slot use by libplay itself: hal_debug_sd[] is written by the SD driver
 * ([14], [15] also by the display driver), hal_debug_video[] by the display
 * driver.  The selftest app overwrites the sd/video/input/extra blocks with
 * its result table (tools/selftest_read.py decodes it).  An app that wants
 * its own values should use hal_debug_misc[].
 */
#pragma once
#include <stdint.h>

extern volatile uint8_t  hal_debug_stage;
extern volatile uint8_t  hal_debug_sub;
extern volatile uint32_t hal_debug_sd[16];
extern volatile uint32_t hal_debug_video[16];
extern volatile uint32_t hal_debug_input[8];
extern volatile uint32_t hal_debug_extra[4];
extern volatile uint32_t hal_debug_misc[4];
extern volatile uint32_t hal_debug_i2c[4];  /* [0] errors, [1] recoveries,
                                             * [2] last error (bus<<24|code),
                                             * [3] successful transfers */

/* SD driver internals (hal_sd.c), reported by 0x4B. */
extern volatile uint32_t hal_sd_dbg[16];          /* CMD25 diagnostics         */
extern volatile uint32_t hal_sd_multi_use_acmd23; /* 1 = ACMD23 pre-erase      */
extern volatile uint32_t hal_sd_multi_use_ac12;   /* 1 = auto CMD12            */
extern volatile uint32_t hal_sd_init_cmd0, hal_sd_init_r7, hal_sd_init_cmd55;
extern volatile uint32_t hal_sd_init_ocr, hal_sd_init_rca, hal_sd_init_irq;
extern volatile uint32_t hal_sd_init_sub, hal_sd_init_rc;

/* Address of the audio DMA source buffer (hal_audio.c). */
extern volatile uint32_t hal_audio_buffer_addr;
