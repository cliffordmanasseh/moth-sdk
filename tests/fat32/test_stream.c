/* SPDX-License-Identifier: MIT */
/* Host test for the streaming fat32_file_t API on a real mkfs.fat image. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fat32.h"

static FILE *img;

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

static void pattern(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(i * 13u + (i >> 8) * 29u + (i >> 16));
}

static int write_file(fat32_t *fs, const char *name, const uint8_t *src,
                      uint32_t len)
{
    fat32_file_t f;
    if (fat32_open_write(fs, name, &f) != 0) {
        printf("FAIL open_write %s\n", name);
        return -1;
    }
    uint32_t done = 0;
    while (done < len) {
        uint32_t put = 0;
        if (fat32_file_write(&f, src + done, len - done, &put) != 0 ||
            put == 0) {
            printf("FAIL write %s at %u\n", name, done);
            return -1;
        }
        done += put;
    }
    if (fat32_file_close(&f) != 0) {
        printf("FAIL close %s\n", name);
        return -1;
    }
    return 0;
}

static int read_file(fat32_t *fs, const char *name, uint8_t *dst, uint32_t len)
{
    fat32_file_t f;
    if (fat32_open_read(fs, name, &f) != 0) {
        printf("FAIL open_read %s\n", name);
        return -1;
    }
    uint32_t done = 0;
    while (done < len) {
        uint32_t got = 0;
        if (fat32_file_read(&f, dst + done, len - done, &got) != 0 ||
            got == 0) {
            printf("FAIL read %s at %u\n", name, done);
            return -1;
        }
        done += got;
    }
    uint32_t extra = 0;
    if (fat32_file_read(&f, dst, 1, &extra) != 0 || extra != 0) {
        printf("FAIL read past EOF %s\n", name);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    img = fopen(argv[1], "r+b");
    if (img == NULL) return 2;

    fat32_dev_t dev = { .read = dev_read, .write = dev_write };
    fat32_t fs;
    if (fat32_mount(&fs, &dev) != 0) {
        printf("FAIL mount\n");
        return 1;
    }

    const uint32_t n = 8192u;
    uint8_t *a = malloc(n), *b = malloc(n);
    if (!a || !b) return 1;
    pattern(a, n);
    if (write_file(&fs, "STREAM.BIN", a, n) != 0) return 1;
    memset(b, 0, n);
    if (read_file(&fs, "STREAM.BIN", b, n) != 0) return 1;
    if (memcmp(a, b, n) != 0) {
        printf("FAIL STREAM.BIN content\n");
        return 1;
    }

    const uint32_t pn = 1000u;
    if (write_file(&fs, "PART.BIN", a, pn) != 0) return 1;
    memset(b, 0, n);
    if (read_file(&fs, "PART.BIN", b, pn) != 0) return 1;
    if (memcmp(a, b, pn) != 0) {
        printf("FAIL PART.BIN content\n");
        return 1;
    }

    printf("fat32-stream-test: PASS (8192 + 1000 bytes)\n");
    fclose(img);
    return 0;
}
