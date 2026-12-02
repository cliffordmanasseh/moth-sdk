/* SPDX-License-Identifier: MIT */
/* Host test for libplay/src/fat32.c on a real mkfs.fat image. */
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

static uint32_t multi_calls, multi_blocks;
static int multi_fail;

static int dev_read_multi(void *ctx, uint32_t lba, void *buf, uint32_t count)
{
    uint8_t *p = (uint8_t *)buf;

    if (multi_fail) return -1;
    multi_calls++;
    multi_blocks += count;
    for (uint32_t i = 0; i < count; i++)
        if (dev_read(ctx, lba + i, p + i * 512u) != 0) return -1;
    return 0;
}

static int list_count;
static void list_cb(void *ctx, const fat32_entry_t *e)
{
    (void)ctx;
    printf("  %-12s attr=0x%02X size=%u first=%u\n",
           e->name, e->attr, e->size, e->first_cluster);
    list_count++;
}

static void pattern(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(i * 31u + (i >> 8) * 7u + (i >> 16));
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: %s <fat32.img>\n", argv[0]);
        return 2;
    }
    img = fopen(argv[1], "r+b");
    if (img == NULL) {
        perror(argv[1]);
        return 2;
    }
    fat32_dev_t dev = { dev_read, dev_write, NULL, NULL, NULL,
                        dev_read_multi };
    fat32_t fs;
    if (fat32_mount(&fs, &dev) != 0) {
        printf("FAIL mount\n");
        return 1;
    }
    printf("mounted: bps=%u spc=%u fat_sz=%u root=%u cluster=%u\n",
           fs.bps, fs.spc, fs.fat_sz, fs.root_cluster, fs.cluster_size);
    list_count = 0;
    if (fat32_list(&fs, "/", list_cb, NULL) != 0) {
        printf("FAIL list root\n");
        return 1;
    }
    printf("root entries before: %d\n", list_count);

    const uint32_t n = 256u * 1024u;
    uint8_t *a = malloc(n), *b = malloc(n);
    if (!a || !b) return 1;
    pattern(a, n);
    if (fat32_write_file(&fs, "TEST.BIN", a, n) != 0) {
        printf("FAIL write TEST.BIN\n");
        return 1;
    }
    memset(b, 0, n);
    uint32_t got = 0;
    if (fat32_read_file(&fs, "TEST.BIN", b, n, &got) != 0 || got != n) {
        printf("FAIL read TEST.BIN got=%u\n", got);
        return 1;
    }
    if (memcmp(a, b, n) != 0) {
        printf("FAIL TEST.BIN content differs\n");
        return 1;
    }
    /* The bulk path must actually be used for a contiguous file: one CMD18
     * per cluster instead of one read per sector. */
    if (multi_calls == 0 || multi_blocks != n / 512u) {
        printf("FAIL bulk read not used: calls=%u blocks=%u want=%u\n",
               multi_calls, multi_blocks, n / 512u);
        return 1;
    }
    /* A device without read_multi must still produce identical data. */
    fs.dev.read_multi = NULL;
    memset(b, 0, n);
    got = 0;
    if (fat32_read_file(&fs, "TEST.BIN", b, n, &got) != 0 || got != n ||
        memcmp(a, b, n) != 0) {
        printf("FAIL single-block fallback got=%u\n", got);
        return 1;
    }
    fs.dev.read_multi = dev_read_multi;
    /* A bulk failure must fall back to sectors, not fail the load. */
    multi_fail = 1;
    memset(b, 0, n);
    got = 0;
    if (fat32_read_file(&fs, "TEST.BIN", b, n, &got) != 0 || got != n ||
        memcmp(a, b, n) != 0) {
        printf("FAIL bulk-error fallback got=%u\n", got);
        return 1;
    }
    multi_fail = 0;
    /* A file whose size is not a sector multiple exercises the tail path. */
    const uint32_t odd_n = 10000;
    uint8_t *oa = malloc(odd_n), *ob = malloc(odd_n);
    if (!oa || !ob) return 1;
    pattern(oa, odd_n);
    if (fat32_write_file(&fs, "ODD.BIN", oa, odd_n) != 0) {
        printf("FAIL write ODD.BIN\n");
        return 1;
    }
    memset(ob, 0, odd_n);
    got = 0;
    if (fat32_read_file(&fs, "ODD.BIN", ob, odd_n, &got) != 0 ||
        got != odd_n || memcmp(oa, ob, odd_n) != 0) {
        printf("FAIL ODD.BIN read got=%u\n", got);
        return 1;
    }
    free(oa);
    free(ob);
    if (fat32_rename(&fs, "TEST.BIN", "TEST2.BIN") != 0) {
        printf("FAIL rename\n");
        return 1;
    }
    memset(b, 0, n);
    got = 0;
    if (fat32_read_file(&fs, "TEST2.BIN", b, n, &got) != 0 || got != n ||
        memcmp(a, b, n) != 0) {
        printf("FAIL TEST2.BIN readback got=%u\n", got);
        return 1;
    }
    list_count = 0;
    if (fat32_list(&fs, "/", list_cb, NULL) != 0) {
        printf("FAIL list after\n");
        return 1;
    }
    printf("root entries after: %d\n", list_count);
    printf("fat32-test: PASS (256 KiB write/read/rename)\n");
    free(a);
    free(b);
    fclose(img);
    return 0;
}
