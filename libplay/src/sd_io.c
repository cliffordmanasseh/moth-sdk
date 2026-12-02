/* SPDX-License-Identifier: MIT */
/* libplay: sd_io -- atomic, chunked file save with progress.
 * Rules: <=2 ms per step; atomic TMP/BAK commit
 * Public API: sd_io_save_begin/step/status
 *
 * The data phase writes the whole file as one resumable CMD25 multi-block
 * run (ACMD23 pre-erase) when the device offers write_multi() and the file
 * got a contiguous cluster run from fat32_open_write_size().  Each step gets
 * a 1.8 ms hardware budget, so the busy time of one card block is split
 * across calls instead of being waited out inside one.  If the file is not
 * contiguous, or the device has no multi-block writer, the same state
 * machine falls back to one 512-byte sector per step.
 *
 * The commit sequence is TMP write -> verify TMP -> rename target->BAK ->
 * TMP->target -> unlink BAK, with a device sync after each metadata change.
 */
#include "sd_io.h"

#include <string.h>

/* Leave 200 us of the 2 ms main-loop budget for command setup and the DDR
 * copies around the hardware transfer. */
#define SD_IO_STEP_US 1800u

static void io_error(sd_io_t *io)
{
    io->errors++;
    io->state = SD_IO_ERROR;
}

int sd_io_save_begin(sd_io_t *io, fat32_t *fs, const char *path,
                     const void *src, uint32_t len,
                     uint32_t (*now_us)(void))
{
    if (io == NULL || fs == NULL || path == NULL || (len != 0 && src == NULL))
        return -1;
    memset(io, 0, sizeof *io);
    io->fs = fs;
    io->src = (const uint8_t *)src;
    io->len = len;
    io->now_us = now_us;
    io->start_us = now_us ? now_us() : 0;
    if (strlen(path) >= sizeof io->final_path)
        return -1;
    strcpy(io->final_path, path);
    if (fat32_sibling_name(path, "TMP", io->temp_path,
                           (int)sizeof io->temp_path) != 0)
        return -1;
    if (fat32_sibling_name(path, "BAK", io->bak_path,
                           (int)sizeof io->bak_path) != 0)
        return -1;

    if (fat32_recover_atomic(fs, path) != 0)
        return -1;

    /* Preallocate a contiguous run when possible: the data phase then needs
     * no FAT lookup and no per-cluster allocation. */
    if (fat32_open_write_size(fs, io->temp_path, len, &io->file) != 0) {
        if (fat32_open_write(fs, io->temp_path, &io->file) != 0)
            return -1;
    } else if (len != 0 && fs->dev.write_multi != NULL) {
        io->data_lba = io->file.data_lba;
        io->blocks = len / 512u;
        io->multi = io->blocks != 0;
    }
    io->state = SD_IO_WRITE;
    return 0;
}

int sd_io_save_step(sd_io_t *io)
{
    if (io == NULL)
        return -1;
    uint32_t t0 = io->now_us ? io->now_us() : 0;
    sd_io_state_t entry = io->state;

    switch (io->state) {
    case SD_IO_WRITE: {
        if (io->multi == 1) {
            uint32_t done = 0;
            int rc = io->fs->dev.write_multi(io->fs->dev.ctx, io->data_lba,
                                             io->blocks, io->src + io->pos,
                                             SD_IO_STEP_US, &done);
            if (rc < 0) {
                io_error(io);
                break;
            }
            if (done > io->blocks)
                done = io->blocks;
            io->pos = done * 512u;
            io->bytes = io->pos;
            io->file.pos = io->pos;
            if (rc == 1)
                break;                    /* card busy; keep the session */
            io->multi = 2;                /* run complete; tail below */
        }
        if (io->pos < io->len) {
            uint32_t chunk = io->len - io->pos;
            if (chunk > 512u) chunk = 512u;
            uint32_t put = 0;
            if (fat32_file_write(&io->file, io->src + io->pos, chunk,
                                 &put) != 0) {
                io_error(io);
                break;
            }
            io->pos += put;
            io->bytes = io->pos;
        }
        if (io->pos == io->len) {
            if (fat32_file_close(&io->file) != 0) {
                io_error(io);
                break;
            }
            if (fat32_open_read(io->fs, io->temp_path, &io->file) != 0) {
                io_error(io);
                break;
            }
            io->verify_pos = 0;
            io->state = SD_IO_VERIFY;
        }
        break;
    }
    case SD_IO_VERIFY: {
        uint32_t want = io->len - io->verify_pos;
        if (want > 512u) want = 512u;
        uint32_t got = 0;
        if (fat32_file_read(&io->file, io->verify_buf, want, &got) != 0 ||
            (want != 0 && got == 0)) {
            io_error(io);
            break;
        }
        if (got != 0 &&
            memcmp(io->verify_buf, io->src + io->verify_pos, got) != 0) {
            io_error(io);
            break;
        }
        io->verify_pos += got;
        if (io->verify_pos == io->len) {
            (void)fat32_file_close(&io->file);
            io->state = SD_IO_RENAME;
        }
        break;
    }
    case SD_IO_RENAME: {
        int had = fat32_exists(io->fs, io->final_path);
        if (had) {
            if (fat32_rename(io->fs, io->final_path, io->bak_path) != 0) {
                io_error(io);
                break;
            }
            if (fat32_sync(io->fs) != 0) {
                io_error(io);
                break;
            }
        }
        if (fat32_rename(io->fs, io->temp_path, io->final_path) != 0) {
            if (had)
                (void)fat32_rename(io->fs, io->bak_path, io->final_path);
            io_error(io);
            break;
        }
        if (fat32_sync(io->fs) != 0) {
            io_error(io);
            break;
        }
        if (had) {
            if (fat32_unlink(io->fs, io->bak_path) != 0) {
                io_error(io);
                break;
            }
            if (fat32_sync(io->fs) != 0) {
                io_error(io);
                break;
            }
        }
        io->state = SD_IO_DONE;
        break;
    }
    case SD_IO_DONE:
        break;
    case SD_IO_ERROR:
        return -1;
    default:
        return -1;
    }

    uint32_t t1 = io->now_us ? io->now_us() : 0;
    io->last_us = t1 - t0;
    if (io->last_us > io->max_us)
        io->max_us = io->last_us;
    if (entry == SD_IO_WRITE && io->last_us > io->data_max_us)
        io->data_max_us = io->last_us;

    if (io->state == SD_IO_DONE) {
        if (io->total_us == 0)
            io->total_us = t1 - io->start_us;
        return 0;
    }
    if (io->state == SD_IO_ERROR)
        return -1;
    return 1;
}

void sd_io_status(const sd_io_t *io, sd_io_status_t *out)
{
    if (out == 0)
        return;
    memset(out, 0, sizeof *out);
    if (io == 0)
        return;
    out->state = io->state;
    out->bytes = io->bytes;
    out->total = io->len;
    out->errors = io->errors;
    out->last_us = io->last_us;
    out->max_us = io->max_us;
    out->data_max_us = io->data_max_us;
    out->total_us = io->total_us;
    out->multi = io->multi ? 1u : 0u;
    out->progress = io->len ? (uint16_t)((io->bytes * 1000u) / io->len)
                            : 1000u;
}
