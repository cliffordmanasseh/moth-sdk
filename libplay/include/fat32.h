/* SPDX-License-Identifier: MIT */
/* libplay: fat32
 *
 * Rules: block device callbacks only; 8.3 names only (long-name entries
 *        are skipped); no allocation
 * Public API: fat32_mount(), fat32_list(), fat32_read_file(),
 *             fat32_write_file(), fat32_rename(), fat32_unlink()
 */
#pragma once

#include <stdint.h>

typedef struct {
    int (*read)(void *ctx, uint32_t lba, void *buf);
    int (*write)(void *ctx, uint32_t lba, const void *buf);
    void *ctx;
    int (*sync)(void *ctx);   /* optional; flush before the atomic rename */
    /* Optional resumable multi-block write (CMD25).  `buf` is the current
     * block; `done` is the total blocks completed for this lba/count.
     * Returns 0 done, 1 busy, -1 error. */
    int (*write_multi)(void *ctx, uint32_t lba, uint32_t count,
                       const void *buf, uint32_t budget_us,
                       uint32_t *done);
    /* Optional bulk read: `count` consecutive 512-byte blocks in one
     * command.  Used by fat32_read_file() for whole clusters; when absent
     * (or when it fails) the read falls back to read() one sector at a
     * time.  Returns 0 on success. */
    int (*read_multi)(void *ctx, uint32_t lba, void *buf, uint32_t count);
} fat32_dev_t;

typedef struct {
    uint8_t  name[13];       /* 8.3, NUL terminated */
    uint8_t  attr;
    uint32_t size;
    uint32_t first_cluster;
} fat32_entry_t;

typedef void (*fat32_list_cb)(void *ctx, const fat32_entry_t *e);

typedef struct {
    fat32_dev_t dev;
    uint16_t bps;
    uint8_t  spc;
    uint8_t  nfats;
    uint16_t reserved;
    uint32_t fat_sz;
    uint32_t root_cluster;
    uint32_t total_sectors;
    uint32_t part_lba;
    uint32_t fat_lba;
    uint32_t data_lba;
    uint32_t cluster_size;
    uint32_t max_cluster;
    uint32_t next_free;
    uint8_t  sector[512];
    uint32_t sector_lba;
    int      sector_valid;

    /* One dirty FAT sector cache so a cluster run is written once, not per
     * cluster.  fat_flush() writes both FAT copies. */
    uint8_t  fat_buf[512];
    uint32_t fat_buf_lba;
    uint8_t  fat_buf_valid;
    uint8_t  fat_buf_dirty;
} fat32_t;

int fat32_mount(fat32_t *fs, const fat32_dev_t *dev);
int fat32_list(fat32_t *fs, const char *path, fat32_list_cb cb, void *ctx);
int fat32_read_file(fat32_t *fs, const char *path, void *buf, uint32_t cap,
                    uint32_t *len);
int fat32_write_file(fat32_t *fs, const char *path, const void *data,
                     uint32_t len);
int fat32_rename(fat32_t *fs, const char *oldpath, const char *newname);
int fat32_unlink(fat32_t *fs, const char *path);
int fat32_exists(fat32_t *fs, const char *path);

/* Streaming file API: transfers up to `n` bytes per call.  The caller drives
 * it from the main loop; `put`/`got` report the bytes handled by this call.
 * The write grows the file and updates the directory size at close. */
typedef struct {
    fat32_t *fs;
    uint32_t dir_lba, dir_off;
    uint32_t first_cluster;
    uint32_t cluster;
    uint32_t size;
    uint32_t pos;
    uint32_t sector_lba;
    uint8_t  sector[512];
    uint8_t  mode;          /* 0 read, 1 write */
    uint8_t  sector_valid;
    uint8_t  error;
    /* fat32_open_write_size() reserves one contiguous cluster run and writes
     * straight through it: data_lba + pos/512 is the next data block, with
     * no FAT lookup and no per-cluster allocation in the write loop. */
    uint32_t data_lba;
    uint32_t alloc_blocks;
    uint8_t  contig;
} fat32_file_t;

int fat32_open_read(fat32_t *fs, const char *path, fat32_file_t *f);
int fat32_open_write(fat32_t *fs, const char *path, fat32_file_t *f);
int fat32_file_read(fat32_file_t *f, void *buf, uint32_t n, uint32_t *got);
int fat32_file_write(fat32_file_t *f, const void *buf, uint32_t n, uint32_t *put);
int fat32_file_sync(fat32_file_t *f);
int fat32_file_close(fat32_file_t *f);
int fat32_file_set_pos(fat32_file_t *f, uint32_t pos);
int fat32_open_write_size(fat32_t *fs, const char *path, uint32_t size,
                          fat32_file_t *f);
int fat32_sibling_name(const char *path, const char *ext, char *out, int cap);
int fat32_sync(fat32_t *fs);      /* flush the FAT sector cache + dev.sync */

int fat32_write_file_atomic(fat32_t *fs, const char *path, const void *data,
                            uint32_t len);
int fat32_recover_atomic(fat32_t *fs, const char *path);
