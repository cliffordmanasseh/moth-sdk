/* SPDX-License-Identifier: MIT */
/* Edge-case host tests for fat32.c (store-6, store-7):
 *   - alloc_cluster() never allocates past max_cluster
 *   - find_free_run() does not stitch free runs across max_cluster -> 2
 *   - fat32_mount() accepts superfloppy with boot code at offset 446..509
 *   - fat32_mount() accepts FAT32 in MBR partition slot 2
 *   - fat32_write_file() preserves old file data on full-volume failure
 *   - fat32_file_read() rejects corrupt first_cluster == 0 with size > 0
 *   - fat32_rename() refuses colliding target name
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "fat32.h"

#define DISK_SECTORS 64u
#define PART_LBA     8u
#define FAT_SECTORS  1u
#define NFATS        2u
#define RESERVED     2u
#define SPC          1u

static uint8_t disk[DISK_SECTORS][512];
static int checks, failures;

#define CHECK(c, msg) do { \
    checks++; \
    if (!(c)) { failures++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int mem_read(void *ctx, uint32_t lba, void *buf)
{
    (void)ctx;
    if (lba >= DISK_SECTORS) return -1;
    memcpy(buf, disk[lba], 512);
    return 0;
}

static int mem_write(void *ctx, uint32_t lba, const void *buf)
{
    (void)ctx;
    if (lba >= DISK_SECTORS) return -1;
    memcpy(disk[lba], buf, 512);
    return 0;
}

static void make_vbr(uint32_t lba, uint32_t total_sec, uint32_t root_c,
                     int boot_code_at_446)
{
    uint8_t *b = disk[lba];
    memset(b, 0, 512);
    b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90;
    wr16(b + 11, 512);
    b[13] = SPC;
    wr16(b + 14, RESERVED);
    b[16] = NFATS;
    wr32(b + 32, total_sec);
    wr32(b + 36, FAT_SECTORS);
    wr32(b + 44, root_c);
    if (boot_code_at_446) {
        /* Realistic x86 boot code bytes overlapping MBR partition slot 0. */
        b[446 + 4] = 0x89;
        wr32(b + 446 + 8, 0x12345678u);
    }
    b[510] = 0x55; b[511] = 0xAA;

    uint32_t fat0 = lba + RESERVED;
    for (uint32_t f = 0; f < NFATS; f++) {
        wr32(disk[fat0 + f] + 0, 0x0FFFFFF8u);
        wr32(disk[fat0 + f] + 4, 0x0FFFFFFFu);
        wr32(disk[fat0 + f] + root_c * 4u, 0x0FFFFFFFu);
    }
}

static void test_mount_layouts(void)
{
    fat32_dev_t dev = { .read = mem_read, .write = mem_write };
    fat32_t fs;

    memset(disk, 0, sizeof disk);
    make_vbr(0, 24u, 2u, 1);
    CHECK(fat32_mount(&fs, &dev) == 0, "superfloppy with boot code at 446 mounts");
    CHECK(fs.part_lba == 0u, "superfloppy part_lba == 0");

    memset(disk, 0, sizeof disk);
    disk[0][510] = 0x55; disk[0][511] = 0xAA;
    /* Partition slot 2 (index 2) is FAT32 LBA (0x0C). */
    disk[0][446 + 2 * 16 + 4] = 0x0C;
    wr32(disk[0] + 446 + 2 * 16 + 8, PART_LBA);
    wr32(disk[0] + 446 + 2 * 16 + 12, 24u);
    make_vbr(PART_LBA, 24u, 2u, 0);
    CHECK(fat32_mount(&fs, &dev) == 0, "MBR slot 2 FAT32 mounts");
    CHECK(fs.part_lba == PART_LBA, "MBR slot 2 part_lba");
}

static void test_alloc_oob_and_wrap(void)
{
    fat32_dev_t dev = { .read = mem_read, .write = mem_write };
    fat32_t fs;

    /* total_sec = 24, reserved = 2, nfats*fat_sz = 2 -> data = 20 sectors
     * -> clusters 2..21 (max_cluster = 21).  root_cluster = 6. */
    memset(disk, 0, sizeof disk);
    make_vbr(0, 24u, 6u, 0);
    CHECK(fat32_mount(&fs, &dev) == 0, "mount tiny root=6");
    CHECK(fs.max_cluster == 21u, "max_cluster == 21");

    /* Mark clusters 5..18 used, leaving 2..4 (3) and 19..21 (3) free. */
    for (uint32_t c = 5u; c <= 18u; c++) {
        wr32(disk[RESERVED] + c * 4u, 0x0FFFFFFFu);
        wr32(disk[RESERVED + 1] + c * 4u, 0x0FFFFFFFu);
    }
    fs.next_free = 19u;
    fat32_file_t f;
    CHECK(fat32_open_write_size(&fs, "WRAP.BIN", 6u * 512u, &f) != 0,
          "find_free_run must not stitch 19..21 with 2..4");
    CHECK(rd32(disk[RESERVED] + 22u * 4u) == 0u,
          "cluster 22 untouched after failed wrap run");

    /* Fill 2..20, leaving only cluster 21 free; allocate it then verify next
     * alloc fails cleanly without touching cluster 22. */
    memset(disk, 0, sizeof disk);
    make_vbr(0, 24u, 2u, 0);
    CHECK(fat32_mount(&fs, &dev) == 0, "mount tiny root=2");
    for (uint32_t c = 3u; c <= 20u; c++) {
        wr32(disk[RESERVED] + c * 4u, 0x0FFFFFFFu);
        wr32(disk[RESERVED + 1] + c * 4u, 0x0FFFFFFFu);
    }
    uint8_t sec[512];
    memset(sec, 0x5A, sizeof sec);
    CHECK(fat32_write_file(&fs, "LAST.BIN", sec, 512u) == 0,
          "write into last cluster 21");
    CHECK(fat32_write_file(&fs, "OVER.BIN", sec, 512u) != 0,
          "write past max_cluster fails");
    CHECK(rd32(disk[RESERVED] + 22u * 4u) == 0u,
          "cluster 22 never allocated");

    /* Overwrite LAST.BIN with 2 clusters when disk is full: old data intact. */
    uint8_t big[1024];
    memset(big, 0xA5, sizeof big);
    CHECK(fat32_write_file(&fs, "LAST.BIN", big, sizeof big) != 0,
          "overwrite larger than free space fails");
    uint8_t rd[512];
    uint32_t got = 0;
    CHECK(fat32_read_file(&fs, "LAST.BIN", rd, sizeof rd, &got) == 0 &&
          got == 512u && rd[0] == 0x5A && rd[511] == 0x5A,
          "old LAST.BIN preserved on failed overwrite");
}

static void test_zero_cluster_and_dup_rename(void)
{
    fat32_dev_t dev = { .read = mem_read, .write = mem_write };
    fat32_t fs;

    memset(disk, 0, sizeof disk);
    make_vbr(0, 24u, 2u, 0);
    CHECK(fat32_mount(&fs, &dev) == 0, "mount for rename/zero-cluster");

    uint8_t d1[16] = "FILE_ONE_DATA!!";
    uint8_t d2[16] = "FILE_TWO_DATA!!";
    CHECK(fat32_write_file(&fs, "A.BIN", d1, sizeof d1) == 0, "write A.BIN");
    CHECK(fat32_write_file(&fs, "B.BIN", d2, sizeof d2) == 0, "write B.BIN");
    CHECK(fat32_rename(&fs, "A.BIN", "B.BIN") != 0,
          "rename onto existing B.BIN refused");

    /* Corrupt a directory entry to have first_cluster=0, size=64. */
    uint32_t root_lba = fs.data_lba;
    uint8_t *e = disk[root_lba] + 64;
    memset(e, 0, 32);
    memcpy(e, "BAD     BIN", 11);
    e[11] = 0x20;
    wr32(e + 28, 64u);
    fs.sector_valid = 0;
    fat32_file_t f;
    uint8_t buf[64];
    uint32_t got = 0;
    CHECK(fat32_open_read(&fs, "BAD.BIN", &f) == 0, "open corrupt BAD.BIN");
    CHECK(fat32_file_read(&f, buf, sizeof buf, &got) != 0 && got == 0u,
          "read cluster 0 fails cleanly");
}

static void test_open_write_size_full_dir(void)
{
    fat32_dev_t dev = { .read = mem_read, .write = mem_write };
    fat32_t fs;

    memset(disk, 0, sizeof disk);
    make_vbr(0, 24u, 2u, 0);
    CHECK(fat32_mount(&fs, &dev) == 0, "mount for full-dir test");

    /* Fill all 16 entries (16 * 32 = 512 B) of the single root cluster (2). */
    uint32_t root_lba = fs.data_lba;
    for (uint32_t i = 0; i < 16u; i++) {
        uint8_t *e = disk[root_lba] + i * 32u;
        memset(e, ' ', 11);
        e[0] = 'F';
        e[1] = (uint8_t)('A' + i);
        e[8] = 'T'; e[9] = 'X'; e[10] = 'T';
        e[11] = 0x20;
    }
    fs.sector_valid = 0;
    fs.next_free = 3u;

    /* Opening a 2-cluster file must grow the root dir to a disjoint cluster,
     * NOT cross-link the dir cluster with the file's [3, 4] run. */
    fat32_file_t f;
    CHECK(fat32_open_write_size(&fs, "NEWBIG.BIN", 1024u, &f) == 0,
          "open_write_size with full root dir succeeds");
    uint32_t dir2 = rd32(disk[RESERVED] + 2u * 4u);
    CHECK(dir2 >= 3u && dir2 <= fs.max_cluster, "root dir grew validly");
    CHECK(dir2 != f.first_cluster && dir2 != f.first_cluster + 1u,
          "root dir extension does not overlap file cluster run");
    uint8_t data[1024];
    for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i ^ 0x5Au);
    uint32_t put = 0;
    CHECK(fat32_file_write(&f, data, sizeof data, &put) == 0 && put == 1024u,
          "write full-dir NEWBIG.BIN");
    CHECK(fat32_file_close(&f) == 0, "close full-dir NEWBIG.BIN");
    uint8_t rd[1024];
    uint32_t got = 0;
    CHECK(fat32_read_file(&fs, "NEWBIG.BIN", rd, sizeof rd, &got) == 0 &&
          got == 1024u && memcmp(data, rd, sizeof data) == 0,
          "NEWBIG.BIN intact after root dir expansion");

    /* Rollback check: only 2 clusters (3, 4) free, root dir full (16 entries).
     * open_write_size(1024) must fail and leave clusters 3 and 4 free. */
    memset(disk, 0, sizeof disk);
    make_vbr(0, 24u, 2u, 0);
    CHECK(fat32_mount(&fs, &dev) == 0, "mount for full-dir rollback");
    for (uint32_t i = 0; i < 16u; i++) {
        uint8_t *e = disk[fs.data_lba] + i * 32u;
        memset(e, ' ', 11);
        e[0] = 'G';
        e[1] = (uint8_t)('A' + i);
        e[11] = 0x20;
    }
    for (uint32_t c = 5u; c <= 21u; c++) {
        wr32(disk[RESERVED] + c * 4u, 0x0FFFFFFFu);
        wr32(disk[RESERVED + 1] + c * 4u, 0x0FFFFFFFu);
    }
    fs.sector_valid = 0;
    fs.next_free = 3u;
    CHECK(fat32_open_write_size(&fs, "NOFIT.BIN", 1024u, &f) != 0,
          "open_write_size fails when no cluster left to grow full dir");
    CHECK(rd32(disk[RESERVED] + 3u * 4u) == 0u &&
          rd32(disk[RESERVED] + 4u * 4u) == 0u,
          "rollback freed claimed clusters 3 and 4");
}

int main(void)
{
    test_mount_layouts();
    test_alloc_oob_and_wrap();
    test_zero_cluster_and_dup_rename();
    test_open_write_size_full_dir();
    printf("fat32-edge-test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
