/* SPDX-License-Identifier: MIT */
/* hal_display_upload_check.h -- the upload CRC/retry decision, shared by the
 * board driver and the play-sim EVE backends.
 *
 * The board self-check cannot rely on CMD_MEMCRC: the PC emulator does not
 * model it (it returns 0).  Instead the MCU reads RAM_G back over SPI and
 * computes the same standard CRC-32 as the source.  That works on the host
 * and on the board, and it catches a byte flipped anywhere in RAM_G.
 *
 * Keeping this in a header means the PC test exercises the same sequence as
 * the firmware: fast write -> RAM_G readback CRC -> (on mismatch) one slow
 * write -> RAM_G readback CRC.  The platform supplies
 * hal_display_upload_ramg_raw() and hal_display_crc_ramg_ex().
 *
 * hal_display_upload_ramg_raw() is one upload attempt: slow=0 is a single CS
 * frame; slow=1 chunks the transfer with timer-based CS-high gaps.
 */
#pragma once
#include "play_hal.h"

int hal_display_upload_ramg_raw(uint32_t addr, const void *data,
                                uint32_t len, int slow);

typedef int (*hal_upload_raw_fn)(uint32_t addr, const void *data,
                                 uint32_t len, int slow);

/* Standard CRC-32: reflected poly 0xEDB88320, init 0xFFFFFFFF, final xor. */
static inline uint32_t hal_upload_crc32_update(uint32_t c, const void *data,
                                               uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    if (p == 0) return c;
    for (uint32_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
    }
    return c;
}

static inline uint32_t hal_upload_crc32(const void *data, uint32_t len)
{
    return ~hal_upload_crc32_update(0xFFFFFFFFu, data, len);
}

/* 0 = both the fast attempt and (if needed) one slow retry match.
 * -1 = bad range, -2 = both attempts mismatched. */
static inline int hal_upload_checked(uint32_t addr, const void *data,
                                     uint32_t len, hal_upload_raw_fn raw)
{
    if (data == 0 || len == 0 || addr >= 0x00100000u ||
        len > 0x00100000u - addr)
        return -1;

    uint32_t want = hal_upload_crc32(data, len);
    uint32_t got = 0;

    if (raw(addr, data, len, 0) == 0 &&
        hal_display_crc_ramg_ex(addr, len, &got) == 0 && got == want)
        return 0;

    hal_display_upload_retries++;
    got = 0;
    if (raw(addr, data, len, 1) == 0 &&
        hal_display_crc_ramg_ex(addr, len, &got) == 0 && got == want)
        return 0;

    hal_display_upload_failures++;
    return -2;
}
