/* SPDX-License-Identifier: MIT */
/* Host test for fat32_write_file_atomic / fat32_recover_atomic.
 *
 * The device wrapper can fail a write (power cut during the temp write) or a
 * sync (power cut before/after each rename).  Every scenario reopens the
 * image to simulate a reboot. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fat32.h"

static FILE *img;
static int writes, fail_after = -1;
static int sync_calls, fail_sync_at = -1;

static int dev_read(void *ctx, uint32_t lba, void *buf)
{
    (void)ctx;
    if (fseek(img, (long)lba * 512, SEEK_SET) != 0) return -1;
    return fread(buf, 1, 512, img) == 512 ? 0 : -1;
}

static int dev_write(void *ctx, uint32_t lba, const void *buf)
{
    (void)ctx;
    if (fail_after >= 0 && writes >= fail_after) return -1;
    writes++;
    if (fseek(img, (long)lba * 512, SEEK_SET) != 0) return -1;
    return fwrite(buf, 1, 512, img) == 512 ? 0 : -1;
}

static int dev_sync(void *ctx)
{
    (void)ctx;
    if (fail_sync_at >= 0 && sync_calls >= fail_sync_at) {
        sync_calls++;
        return -1;
    }
    sync_calls++;
    return 0;
}

static int failures;
#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static fat32_t fs;

static int open_fs(const char *path)
{
    img = fopen(path, "r+b");
    if (img == NULL) { perror(path); return -1; }
    fat32_dev_t dev = { .read = dev_read, .write = dev_write, .sync = dev_sync };
    if (fat32_mount(&fs, &dev) != 0) return -1;
    return 0;
}

static void close_fs(void)
{
    if (img) fclose(img);
    img = NULL;
}

static void reset_io(void)
{
    writes = 0;
    sync_calls = 0;
    fail_after = -1;
    fail_sync_at = -1;
}

static int check_file(const char *path, uint8_t value, uint32_t len)
{
    uint8_t *buf = malloc(len);
    if (buf == NULL) return -1;
    uint32_t got = 0;
    int rc = fat32_read_file(&fs, path, buf, len, &got);
    int ok = rc == 0 && got == len;
    for (uint32_t i = 0; ok && i < len; i++) if (buf[i] != value) ok = 0;
    free(buf);
    return ok ? 0 : -1;
}

static int save(uint8_t value, uint32_t len)
{
    uint8_t *buf = malloc(len);
    if (buf == NULL) return -1;
    memset(buf, value, len);
    int rc = fat32_write_file_atomic(&fs, "PROJECT.DAT", buf, len);
    free(buf);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: %s <fat32.img>\n", argv[0]);
        return 2;
    }
    if (open_fs(argv[1]) != 0) { printf("FAIL mount\n"); return 1; }
    reset_io();

    /* Initial committed file. */
    CHECK(save(0xAA, 1024) == 0, "initial save");
    CHECK(check_file("PROJECT.DAT", 0xAA, 1024) == 0, "initial content");
    CHECK(!fat32_exists(&fs, "PROJECT.TMP"), "initial temp");
    CHECK(!fat32_exists(&fs, "PROJECT.BAK"), "initial backup");

    /* 1. Power cut during the temp write: target stays old. */
    reset_io();
    fail_after = 2;
    CHECK(save(0xBB, 2048) != 0, "cut during temp should fail");
    fail_after = -1;
    CHECK(check_file("PROJECT.DAT", 0xAA, 1024) == 0, "target after temp cut");
    close_fs();
    CHECK(open_fs(argv[1]) == 0, "reopen after temp cut");
    CHECK(fat32_recover_atomic(&fs, "PROJECT.DAT") == 0, "recover temp cut");
    CHECK(check_file("PROJECT.DAT", 0xAA, 1024) == 0, "target after recover 1");

    /* 2. Power cut after the temp write, before the target->backup rename. */
    reset_io();
    fail_sync_at = 0;
    CHECK(save(0xCC, 2048) != 0, "cut after temp should fail");
    fail_sync_at = -1;
    CHECK(check_file("PROJECT.DAT", 0xAA, 1024) == 0, "target after sync0");
    close_fs();
    CHECK(open_fs(argv[1]) == 0, "reopen after sync0");
    CHECK(fat32_recover_atomic(&fs, "PROJECT.DAT") == 0, "recover sync0");
    CHECK(check_file("PROJECT.DAT", 0xAA, 1024) == 0, "target after recover 2");

    /* 3. Power cut after target->backup, before temp->target. */
    reset_io();
    fail_sync_at = 1;
    CHECK(save(0xDD, 2048) != 0, "cut after backup should fail");
    fail_sync_at = -1;
    CHECK(!fat32_exists(&fs, "PROJECT.DAT"), "target missing after backup cut");
    CHECK(fat32_exists(&fs, "PROJECT.BAK"), "backup exists after backup cut");
    close_fs();
    CHECK(open_fs(argv[1]) == 0, "reopen after backup cut");
    CHECK(fat32_recover_atomic(&fs, "PROJECT.DAT") == 0, "recover backup cut");
    CHECK(check_file("PROJECT.DAT", 0xAA, 1024) == 0, "target after recover 3");
    CHECK(!fat32_exists(&fs, "PROJECT.BAK"), "backup removed after recover 3");

    /* 4. Power cut after temp->target, before the backup is deleted. */
    reset_io();
    fail_sync_at = 2;
    CHECK(save(0xEE, 2048) != 0, "cut after target should fail");
    fail_sync_at = -1;
    CHECK(check_file("PROJECT.DAT", 0xEE, 2048) == 0, "new target after sync2");
    CHECK(fat32_exists(&fs, "PROJECT.BAK"), "old backup after sync2");
    close_fs();
    CHECK(open_fs(argv[1]) == 0, "reopen after sync2");
    CHECK(fat32_recover_atomic(&fs, "PROJECT.DAT") == 0, "recover sync2");
    CHECK(check_file("PROJECT.DAT", 0xEE, 2048) == 0, "new target after recover 4");
    CHECK(!fat32_exists(&fs, "PROJECT.BAK"), "backup removed after recover 4");

    /* 5. Normal atomic save, including a stale temp/backup. */
    reset_io();
    CHECK(save(0x5A, 4096) == 0, "normal save");
    CHECK(check_file("PROJECT.DAT", 0x5A, 4096) == 0, "normal content");
    CHECK(!fat32_exists(&fs, "PROJECT.TMP"), "temp gone after normal save");
    CHECK(!fat32_exists(&fs, "PROJECT.BAK"), "backup gone after normal save");

    close_fs();
    if (failures) {
        printf("fat32-atomic-test: %d failures\n", failures);
        return 1;
    }
    printf("fat32-atomic-test: all checks passed\n");
    return 0;
}
