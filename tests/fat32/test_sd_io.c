/* SPDX-License-Identifier: MIT */
/* Host test for sd_io.c: atomic save, verify, rename and status. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fat32.h"
#include "sd_io.h"

static FILE *img;
static uint32_t fake_us;

static uint32_t now_us(void)
{
    fake_us += 100;
    return fake_us;
}

static int dev_read(void *ctx, uint32_t lba, void *buf)
{
    (void)ctx;
    if (fseek(img, (long)lba * 512, SEEK_SET) != 0) return -1;
    return fread(buf, 1, 512, img) == 512 ? 0 : -1;
}

static int dev_write(void *ctx, uint32_t lba, const void *buf)
{
    (void)ctx;
    if (fseek(img, (long)lba * 512, SEEK_SET) != 0) return -1;
    return fwrite(buf, 1, 512, img) == 512 ? 0 : -1;
}

/* Fake CMD25 device: one block per call, busy on every other call, and the
 * block is taken from the position sd_io reports through *done. */
static uint32_t multi_lba, multi_count, multi_done;
static int multi_active, multi_toggle, multi_runs;

static int dev_write_multi(void *ctx, uint32_t lba, uint32_t count,
                           const void *buf, uint32_t budget_us,
                           uint32_t *done)
{
    (void)ctx; (void)budget_us;
    if (!multi_active || lba != multi_lba || count != multi_count) {
        multi_lba = lba;
        multi_count = count;
        multi_done = 0;
        multi_active = 1;
        multi_runs++;
    }
    if (multi_done < count) {
        if (multi_toggle++ & 1) {
            if (done) *done = multi_done;
            return 1;                     /* card busy */
        }
        if (dev_write(NULL, lba + multi_done,
                      (const uint8_t *)buf + 0) != 0)
            return -1;
        multi_done++;
    }
    if (done) *done = multi_done;
    if (multi_done == count) {
        multi_active = 0;
        return 0;
    }
    return 1;
}

static void pattern(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(i * 7u + (i >> 8) * 19u + 3u);
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    img = fopen(argv[1], "r+b");
    if (img == NULL) return 2;
    fat32_dev_t dev = { .read = dev_read, .write = dev_write,
                        .write_multi = dev_write_multi };
    fat32_t fs;
    if (fat32_mount(&fs, &dev) != 0) {
        printf("FAIL mount\n");
        return 1;
    }

    const uint32_t n = 256u * 1024u;
    uint8_t *a = malloc(n), *b = malloc(n);
    if (!a || !b) return 1;
    pattern(a, n);

    sd_io_t io;
    if (sd_io_save_begin(&io, &fs, "ATOMIC.BIN", a, n, now_us) != 0) {
        printf("FAIL begin\n");
        return 1;
    }
    int rc;
    int guard = 0;
    do {
        rc = sd_io_save_step(&io);
    } while (rc == 1 && ++guard < 100000);
    if (rc != 0) {
        printf("FAIL step rc=%d\n", rc);
        return 1;
    }

    sd_io_status_t st;
    sd_io_status(&io, &st);
    if (st.state != SD_IO_DONE || st.bytes != n || st.total != n ||
        st.errors != 0 || st.progress != 1000) {
        printf("FAIL status state=%d bytes=%u errors=%u progress=%u\n",
               st.state, st.bytes, st.errors, st.progress);
        return 1;
    }
    if (multi_runs != 1 || st.data_max_us == 0 || st.total_us == 0) {
        printf("FAIL multi runs=%d data_max=%u total=%u\n",
               multi_runs, st.data_max_us, st.total_us);
        return 1;
    }
    if (fat32_exists(&fs, "ATOMIC.TMP") || fat32_exists(&fs, "ATOMIC.BAK")) {
        printf("FAIL temp/bak left behind\n");
        return 1;
    }

    fat32_file_t f;
    if (fat32_open_read(&fs, "ATOMIC.BIN", &f) != 0) {
        printf("FAIL open final\n");
        return 1;
    }
    uint32_t got = 0, done = 0;
    while (done < n &&
           fat32_file_read(&f, b + done, n - done, &got) == 0 && got != 0)
        done += got;
    (void)fat32_file_close(&f);
    if (done != n || memcmp(a, b, n) != 0) {
        printf("FAIL final content got=%u\n", done);
        return 1;
    }

    printf("sd-io-test: PASS (atomic %u bytes, max step %u us, data %u us, "
           "total %u us)\n", n, st.max_us, st.data_max_us, st.total_us);
    fclose(img);
    return 0;
}
