/* SPDX-License-Identifier: MIT */
/* libplay: sd_io
 *
 * Rules: one 512-byte sector per step; caller passes the microsecond clock
 * Public API: sd_io_save_begin(), sd_io_save_step(), sd_io_status()
 */
#pragma once

#include <stdint.h>
#include "fat32.h"

typedef enum {
    SD_IO_IDLE = 0,
    SD_IO_WRITE,
    SD_IO_VERIFY,
    SD_IO_RENAME,
    SD_IO_DONE,
    SD_IO_ERROR
} sd_io_state_t;

typedef struct {
    sd_io_state_t state;
    uint32_t bytes;
    uint32_t total;
    uint32_t errors;
    uint32_t last_us;       /* longest single step (all states) */
    uint32_t max_us;
    uint32_t data_max_us;   /* longest step in the data phase only */
    uint32_t total_us;      /* begin -> committed */
    uint8_t  multi;         /* 1 = the data phase used write_multi */
    uint16_t progress;      /* 0..1000 */
} sd_io_status_t;

typedef struct {
    fat32_t *fs;
    fat32_file_t file;
    sd_io_state_t state;
    const uint8_t *src;
    uint32_t len, pos;
    uint32_t verify_pos;
    uint32_t bytes, errors, last_us, max_us, data_max_us;
    uint32_t start_us, total_us;
    uint32_t data_lba, blocks;   /* contiguous run handed to write_multi */
    uint8_t  multi;              /* 0 = per-sector fallback, 1 = CMD25 run */
    uint32_t (*now_us)(void);
    uint8_t  verify_buf[512];
    char     final_path[64];
    char     temp_path[64];
    char     bak_path[64];
} sd_io_t;

/* Start an atomic save: recover a previous crash, open the .TMP file.
 * Returns 0 on success, -1 on a setup error. */
int  sd_io_save_begin(sd_io_t *io, fat32_t *fs, const char *path,
                      const void *src, uint32_t len,
                      uint32_t (*now_us)(void));

/* Advance one 512-byte sector.  Returns 1 while busy, 0 when the final file
 * is committed, -1 on error. */
int  sd_io_save_step(sd_io_t *io);

void sd_io_status(const sd_io_t *io, sd_io_status_t *out);
