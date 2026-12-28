/* SPDX-License-Identifier: MIT */
/* libplay: fat32
 *
 * Rules: block device callbacks only; 8.3 names only (long-name entries
 *        are skipped); no allocation
 * Public API: fat32_mount(), fat32_list(), fat32_read_file(),
 *             fat32_write_file(), fat32_rename(), fat32_unlink()
 */
/* fat32.c -- a small FAT32 layer for the SD card.
 *
 * Independent of FatFs: host-tested against a real mkfs.fat image and
 * exercised on the board.  8.3 names only.
 */
#include "fat32.h"

#include <string.h>

#define FAT_EOC 0x0FFFFFFFu
#define FAT_MASK 0x0FFFFFFFu
#define ATTR_DIR 0x10u
#define ATTR_VOL 0x08u
#define ATTR_LFN 0x0Fu

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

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

static uint8_t up(uint8_t c)
{
    if (c >= 'a' && c <= 'z') return (uint8_t)(c - 'a' + 'A');
    return c;
}

static int read_sector(fat32_t *fs, uint32_t lba)
{
    if (fs->sector_valid && fs->sector_lba == lba) return 0;
    if (fs->dev.read == NULL) return -1;
    if (fs->dev.read(fs->dev.ctx, lba, fs->sector) != 0) return -1;
    fs->sector_lba = lba;
    fs->sector_valid = 1;
    return 0;
}

static int write_sector(fat32_t *fs, uint32_t lba, const uint8_t *buf)
{
    if (fs->dev.write == NULL) return -1;
    if (fs->dev.write(fs->dev.ctx, lba, buf) != 0) return -1;
    if (fs->sector_lba == lba) {
        memcpy(fs->sector, buf, 512);
        fs->sector_valid = 1;
    }
    return 0;
}

/* One dirty FAT sector in RAM.  A 64-cluster allocation lives in half a
 * sector, so writing per entry would cost 128 sector writes (both FAT
 * copies, 256 KiB file) where this costs two.  fat_flush() mirrors the
 * sector to every FAT copy exactly once. */
static int fat_flush(fat32_t *fs)
{
    if (!fs->fat_buf_valid || !fs->fat_buf_dirty) return 0;
    for (int i = 0; i < fs->nfats; i++) {
        uint32_t lba = fs->fat_buf_lba + (uint32_t)i * fs->fat_sz;
        if (write_sector(fs, lba, fs->fat_buf) != 0) return -1;
    }
    fs->fat_buf_dirty = 0;
    return 0;
}

static uint8_t *fat_cache(fat32_t *fs, uint32_t lba)
{
    if (fs->fat_buf_valid && fs->fat_buf_lba == lba)
        return fs->fat_buf;
    if (fat_flush(fs) != 0) return NULL;
    if (read_sector(fs, lba) != 0) return NULL;
    memcpy(fs->fat_buf, fs->sector, 512);
    fs->fat_buf_lba = lba;
    fs->fat_buf_valid = 1;
    fs->fat_buf_dirty = 0;
    return fs->fat_buf;
}

static uint32_t fat_get(fat32_t *fs, uint32_t cluster)
{
    uint32_t off = (cluster * 4u) % fs->bps;
    uint32_t lba = fs->fat_lba + (cluster * 4u) / fs->bps;
    if (fs->fat_buf_valid && fs->fat_buf_lba == lba)
        return rd32(fs->fat_buf + off) & FAT_MASK;
    if (read_sector(fs, lba) != 0) return FAT_EOC;
    return rd32(fs->sector + off) & FAT_MASK;
}

static int fat_set(fat32_t *fs, uint32_t cluster, uint32_t value)
{
    uint32_t off = (cluster * 4u) % fs->bps;
    uint32_t lba = fs->fat_lba + (cluster * 4u) / fs->bps;
    uint8_t *buf = fat_cache(fs, lba);
    if (buf == NULL) return -1;
    uint32_t old = rd32(buf + off);
    wr32(buf + off, (old & 0xF0000000u) | (value & FAT_MASK));
    fs->fat_buf_dirty = 1;
    return 0;
}

static uint32_t cluster_lba(fat32_t *fs, uint32_t cluster)
{
    return fs->data_lba + (cluster - 2u) * fs->spc;
}

static uint32_t cluster_next(fat32_t *fs, uint32_t cluster)
{
    uint32_t n = fat_get(fs, cluster);
    if (n >= 0x0FFFFFF8u || n == 0) return 0;
    return n;
}

static void name11(const char *name, uint8_t out[11])
{
    memset(out, ' ', 11);
    const char *dot = NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '.') dot = p;
    }
    int base = 0;
    for (const char *p = name; *p && p != dot && base < 8; p++) {
        out[base++] = up((uint8_t)*p);
    }
    if (dot) {
        int ext = 0;
        for (const char *p = dot + 1; *p && ext < 3; p++) {
            out[8 + ext++] = up((uint8_t)*p);
        }
    }
}

static void entry_name(const uint8_t *e, uint8_t out[13])
{
    int n = 0;
    for (int i = 0; i < 8 && e[i] != ' '; i++) out[n++] = e[i];
    int ext = 8;
    while (ext < 11 && e[ext] == ' ') ext++;
    if (ext < 11) {
        out[n++] = '.';
        for (int i = ext; i < 11 && e[i] != ' '; i++) out[n++] = e[i];
    }
    out[n] = 0;
}

static int dir_find(fat32_t *fs, uint32_t dir_cluster, const uint8_t want[11],
                    uint32_t *dir_lba, uint32_t *dir_off, uint8_t raw[32])
{
    uint32_t c = dir_cluster;
    while (c >= 2 && c < 0x0FFFFFF8u) {
        for (int s = 0; s < fs->spc; s++) {
            uint32_t lba = cluster_lba(fs, c) + (uint32_t)s;
            if (read_sector(fs, lba) != 0) return -1;
            for (int off = 0; off < 512; off += 32) {
                const uint8_t *e = fs->sector + off;
                if (e[0] == 0) return -1;
                if (e[0] == 0xE5) continue;
                if ((e[11] & 0x0F) == ATTR_LFN) continue;
                if (e[11] & ATTR_VOL) continue;
                if (memcmp(e, want, 11) == 0) {
                    if (dir_lba) *dir_lba = lba;
                    if (dir_off) *dir_off = (uint32_t)off;
                    if (raw) memcpy(raw, e, 32);
                    return 0;
                }
            }
        }
        c = cluster_next(fs, c);
    }
    return -1;
}

static int split_path(const char *path, char *parent, char *name)
{
    if (path == NULL || *path == 0 || strcmp(path, "/") == 0) return -1;
    const char *slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') slash = p;
    }
    if (slash == NULL) {
        if (strlen(path) >= 64) return -1;
        parent[0] = 0;
        strcpy(name, path);
    } else {
        size_t n = (size_t)(slash - path);
        if (n >= 128 || strlen(slash + 1) >= 64) return -1;
        memcpy(parent, path, n);
        parent[n] = 0;
        strcpy(name, slash + 1);
    }
    return name[0] ? 0 : -1;
}

static int find_dir(fat32_t *fs, const char *path, uint32_t *cluster);

static int find_path(fat32_t *fs, const char *path, uint32_t *dir_lba,
                     uint32_t *dir_off, uint8_t raw[32], uint8_t *attr,
                     uint32_t *first, uint32_t *size)
{
    char parent[128], name[64];
    if (split_path(path, parent, name) != 0) return -1;
    uint32_t parent_cluster = fs->root_cluster;
    if (parent[0] && find_dir(fs, parent, &parent_cluster) != 0) return -1;
    uint8_t want[11];
    name11(name, want);
    if (dir_find(fs, parent_cluster, want, dir_lba, dir_off, raw) != 0) {
        return -1;
    }
    if (attr) *attr = raw[11];
    if (first) *first = ((uint32_t)rd16(raw + 20) << 16) | rd16(raw + 26);
    if (size) *size = rd32(raw + 28);
    return 0;
}

static int find_dir(fat32_t *fs, const char *path, uint32_t *cluster)
{
    if (path == NULL || *path == 0 || strcmp(path, "/") == 0) {
        *cluster = fs->root_cluster;
        return 0;
    }
    uint8_t raw[32], attr = 0;
    uint32_t first = 0;
    if (find_path(fs, path, NULL, NULL, raw, &attr, &first, NULL) != 0) {
        return -1;
    }
    if ((attr & ATTR_DIR) == 0 || first < 2) return -1;
    *cluster = first;
    return 0;
}

static int zero_cluster(fat32_t *fs, uint32_t cluster)
{
    uint8_t z[512];
    memset(z, 0, sizeof z);
    for (int s = 0; s < fs->spc; s++) {
        if (write_sector(fs, cluster_lba(fs, cluster) + (uint32_t)s, z) != 0) {
            return -1;
        }
    }
    return 0;
}

static uint32_t alloc_cluster(fat32_t *fs, uint32_t prev)
{
    if (fs->max_cluster < 2u) return 0;
    uint32_t start = fs->next_free;
    if (start < 2u || start > fs->max_cluster) start = 2u;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t first = pass ? 2u : start;
        uint32_t last = pass ? (start - 1u) : fs->max_cluster;
        for (uint32_t c = first; c <= last; c++) {
            if (fat_get(fs, c) == 0) {
                if (fat_set(fs, c, FAT_EOC) != 0) return 0;
                if (prev && fat_set(fs, prev, c) != 0) {
                    (void)fat_set(fs, c, 0);
                    return 0;
                }
                fs->next_free = (c >= fs->max_cluster) ? 2u : c + 1u;
                return c;
            }
        }
    }
    return 0;
}

/* First cluster of a run of `need` free clusters, starting the search at
 * next_free and wrapping once.  Returns 0 when no run fits. */
static uint32_t find_free_run(fat32_t *fs, uint32_t need)
{
    if (need == 0u || fs->max_cluster < 2u) return 0;
    uint32_t start = fs->next_free;
    if (start < 2u || start > fs->max_cluster) start = 2u;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t lo = pass ? 2u : start;
        uint32_t hi = pass ? (start - 1u) : fs->max_cluster;
        uint32_t run = 0, first = 0;
        for (uint32_t c = lo; c <= hi; c++) {
            if (fat_get(fs, c) == 0) {
                if (run == 0) first = c;
                if (++run >= need) return first;
            } else {
                run = 0;
            }
        }
    }
    return 0;
}

static int free_chain(fat32_t *fs, uint32_t first)
{
    uint32_t c = first;
    while (c >= 2 && c < 0x0FFFFFF8u) {
        uint32_t next = cluster_next(fs, c);
        if (fat_set(fs, c, 0) != 0) return -1;
        c = next;
    }
    return 0;
}

static int dir_free_entry(fat32_t *fs, uint32_t dir_cluster, uint32_t *lba,
                          uint32_t *off)
{
    uint32_t c = dir_cluster, last = dir_cluster;
    while (c >= 2 && c < 0x0FFFFFF8u) {
        last = c;
        for (int s = 0; s < fs->spc; s++) {
            uint32_t l = cluster_lba(fs, c) + (uint32_t)s;
            if (read_sector(fs, l) != 0) return -1;
            for (int o = 0; o < 512; o += 32) {
                uint8_t b = fs->sector[o];
                if (b == 0 || b == 0xE5) {
                    *lba = l;
                    *off = (uint32_t)o;
                    return 0;
                }
            }
        }
        c = cluster_next(fs, c);
    }
    uint32_t n = alloc_cluster(fs, last);
    if (n == 0) return -1;
    if (zero_cluster(fs, n) != 0) return -1;
    *lba = cluster_lba(fs, n);
    *off = 0;
    return 0;
}

static int bpb_is_fat32(const uint8_t *b)
{
    if (b[510] != 0x55 || b[511] != 0xAA) return 0;
    uint16_t bps = rd16(b + 11);
    uint8_t spc = b[13];
    uint16_t reserved = rd16(b + 14);
    uint8_t nfats = b[16];
    uint16_t root_ent = rd16(b + 17);
    uint16_t tot16 = rd16(b + 19);
    uint16_t fatsz16 = rd16(b + 22);
    uint32_t total = rd32(b + 32);
    uint32_t fatsz32 = rd32(b + 36);
    uint32_t root_c = rd32(b + 44);
    if (bps != 512u || spc == 0u || (spc & (spc - 1u)) != 0u) return 0;
    if (reserved == 0u || nfats == 0u) return 0;
    if (root_ent != 0u || tot16 != 0u || fatsz16 != 0u) return 0;
    if (fatsz32 == 0u || root_c < 2u) return 0;
    if ((uint64_t)total <= (uint64_t)reserved + (uint64_t)nfats * fatsz32)
        return 0;
    return 1;
}

int fat32_mount(fat32_t *fs, const fat32_dev_t *dev)
{
    if (fs == NULL || dev == NULL || dev->read == NULL) return -1;
    memset(fs, 0, sizeof *fs);
    fs->dev = *dev;

    if (read_sector(fs, 0) != 0) return -1;
    uint32_t bpb_lba = 0;
    /* Check superfloppy VBR at LBA 0 first: x86 boot code can occupy
     * bytes 446..509 and look like a fake MBR partition entry. */
    if (!bpb_is_fat32(fs->sector)) {
        if (fs->sector[510] != 0x55 || fs->sector[511] != 0xAA) return -1;
        uint32_t found = 0;
        for (int i = 0; i < 4; i++) {
            const uint8_t *p = fs->sector + 446 + i * 16;
            uint8_t type = p[4];
            uint32_t part = rd32(p + 8);
            if ((type == 0x0Bu || type == 0x0Cu) && part != 0u) {
                found = part;
                break;
            }
        }
        if (found == 0u) return -1;
        fs->part_lba = found;
        bpb_lba = found;
        if (read_sector(fs, bpb_lba) != 0) return -1;
        if (!bpb_is_fat32(fs->sector)) return -1;
    }
    const uint8_t *b = fs->sector;
    fs->bps = rd16(b + 11);
    fs->spc = b[13];
    fs->reserved = rd16(b + 14);
    fs->nfats = b[16];
    fs->fat_sz = rd32(b + 36);
    fs->root_cluster = rd32(b + 44);
    fs->total_sectors = rd32(b + 32);
    fs->fat_lba = fs->part_lba + fs->reserved;
    fs->data_lba = fs->fat_lba + (uint32_t)fs->nfats * fs->fat_sz;
    fs->cluster_size = (uint32_t)fs->spc * fs->bps;
    fs->max_cluster = (fs->total_sectors - fs->reserved -
                       (uint32_t)fs->nfats * fs->fat_sz) / fs->spc + 1u;
    if (fs->max_cluster < 2u) return -1;
    fs->next_free = 2;
    fs->sector_valid = 0;
    return 0;
}

int fat32_list(fat32_t *fs, const char *path, fat32_list_cb cb, void *ctx)
{
    uint32_t cluster;
    if (find_dir(fs, path, &cluster) != 0) return -1;
    uint32_t c = cluster;
    while (c >= 2 && c < 0x0FFFFFF8u) {
        for (int s = 0; s < fs->spc; s++) {
            if (read_sector(fs, cluster_lba(fs, c) + (uint32_t)s) != 0) {
                return -1;
            }
            for (int off = 0; off < 512; off += 32) {
                const uint8_t *e = fs->sector + off;
                if (e[0] == 0) return 0;
                if (e[0] == 0xE5) continue;
                if ((e[11] & 0x0F) == ATTR_LFN) continue;
                if (e[11] & ATTR_VOL) continue;
                fat32_entry_t ent;
                memset(&ent, 0, sizeof ent);
                entry_name(e, ent.name);
                ent.attr = e[11];
                ent.first_cluster = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                ent.size = rd32(e + 28);
                if (cb) cb(ctx, &ent);
            }
        }
        c = cluster_next(fs, c);
    }
    return 0;
}

/* Read `count` consecutive sectors, using the bulk callback when the device
 * provides one.  A failed bulk read falls back to the one-sector path so a
 * card with a marginal CMD18 still loads; the project buffer is large enough
 * for every caller that reads a whole file. */
static int read_sectors(fat32_t *fs, uint32_t lba, uint8_t *dst,
                        uint32_t count)
{
    if (count == 0u) return 0;
    if (count > 1u && fs->dev.read_multi != NULL &&
        fs->dev.read_multi(fs->dev.ctx, lba, dst, count) == 0)
        return 0;
    for (uint32_t i = 0; i < count; i++) {
        if (read_sector(fs, lba + i) != 0) return -1;
        memcpy(dst + i * 512u, fs->sector, 512u);
    }
    return 0;
}

/* Cap one CMD18 at 128 KiB: enough to make a project file one or two
 * commands when it is contiguous, short enough that a failed transfer does
 * not have to restart a large part of the file. */
#define FAT32_READ_RUN_BYTES (128u * 1024u)

int fat32_read_file(fat32_t *fs, const char *path, void *buf, uint32_t cap,
                    uint32_t *len)
{
    uint8_t raw[32], attr = 0;
    uint32_t first = 0, size = 0;
    if (find_path(fs, path, NULL, NULL, raw, &attr, &first, &size) != 0) {
        return -1;
    }
    if (attr & ATTR_DIR) return -1;
    uint32_t want = size < cap ? size : cap;
    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0, c = first;
    while (done < want && c >= 2 && c < 0x0FFFFFF8u) {
        uint32_t lba = cluster_lba(fs, c);
        uint32_t remain = want - done;

        if (remain >= fs->cluster_size) {
            /* Merge a physically contiguous cluster run into one CMD18.
             * Project files are normally contiguous; the FAT chain is still
             * checked, so a fragmented file simply reads one cluster at a
             * time. */
            uint32_t max_clusters = remain / fs->cluster_size;
            uint32_t run = 1;
            uint32_t last = c;

            while (run < max_clusters &&
                   (run + 1u) * fs->cluster_size <= FAT32_READ_RUN_BYTES) {
                uint32_t n = cluster_next(fs, last);

                if (n != last + 1u || n >= 0x0FFFFFF8u) break;
                last = n;
                run++;
            }
            uint32_t blocks = run * fs->spc;
            if (read_sectors(fs, lba, dst + done, blocks) != 0) return -1;
            done += blocks * 512u;
            c = cluster_next(fs, last);
            continue;
        }

        /* Final partial cluster: whole sectors direct, the short tail
         * through fs->sector so the write never runs past `cap`. */
        uint32_t blocks = remain / 512u;
        if (blocks > fs->spc) blocks = fs->spc;
        if (blocks > 0u) {
            if (read_sectors(fs, lba, dst + done, blocks) != 0) return -1;
            done += blocks * 512u;
            remain -= blocks * 512u;
        }
        if (remain > 0u) {
            if (read_sector(fs, lba + blocks) != 0) return -1;
            memcpy(dst + done, fs->sector, remain);
            done += remain;
        }
        c = cluster_next(fs, c);
    }
    if (len) *len = done;
    return done == want ? 0 : -1;
}

int fat32_write_file(fat32_t *fs, const char *path, const void *data,
                     uint32_t len)
{
    char parent[128], name[64];
    if (split_path(path, parent, name) != 0) return -1;
    uint32_t parent_cluster = fs->root_cluster;
    if (parent[0] && find_dir(fs, parent, &parent_cluster) != 0) return -1;

    uint8_t want[11];
    name11(name, want);
    uint32_t dir_lba = 0, dir_off = 0, old_first = 0;
    uint8_t old[32];
    int had_old = (dir_find(fs, parent_cluster, want, &dir_lba, &dir_off,
                            old) == 0);
    if (had_old) {
        if (old[11] & ATTR_DIR) return -1;
        old_first = ((uint32_t)rd16(old + 20) << 16) | rd16(old + 26);
    }

    /* Allocate and write the new chain before touching the directory entry
     * or freeing the old chain, so a full-card failure preserves old data. */
    uint32_t first = 0, prev = 0, done = 0;
    const uint8_t *src = (const uint8_t *)data;
    while (done < len) {
        uint32_t c = alloc_cluster(fs, prev);
        if (c == 0) goto fail_new;
        if (first == 0) first = c;
        prev = c;
        uint32_t chunk = len - done;
        if (chunk > fs->cluster_size) chunk = fs->cluster_size;
        uint32_t pos = 0;
        while (pos < fs->cluster_size) {
            uint8_t sec[512];
            uint32_t n = fs->cluster_size - pos;
            if (n > 512) n = 512;
            if (pos < chunk) {
                uint32_t m = chunk - pos;
                if (m > n) m = n;
                memcpy(sec, src + done + pos, m);
                if (m < n) memset(sec + m, 0, n - m);
            } else {
                memset(sec, 0, n);
            }
            if (write_sector(fs, cluster_lba(fs, c) + pos / 512, sec) != 0)
                goto fail_new;
            pos += n;
        }
        done += chunk;
    }

    if (fat_flush(fs) != 0) goto fail_new;
    if (!had_old && dir_free_entry(fs, parent_cluster, &dir_lba, &dir_off) != 0)
        goto fail_new;

    uint8_t e[32];
    memset(e, 0, sizeof e);
    memcpy(e, want, 11);
    e[11] = 0x20;
    wr16(e + 20, (uint16_t)(first >> 16));
    wr16(e + 26, (uint16_t)first);
    wr32(e + 28, len);
    if (read_sector(fs, dir_lba) != 0) goto fail_new;
    memcpy(fs->sector + dir_off, e, 32);
    if (write_sector(fs, dir_lba, fs->sector) != 0) goto fail_new;

    if (had_old && old_first >= 2u) {
        if (free_chain(fs, old_first) != 0) return -1;
        return fat_flush(fs);
    }
    return 0;

fail_new:
    if (first >= 2u) {
        (void)free_chain(fs, first);
        (void)fat_flush(fs);
    }
    return -1;
}

int fat32_rename(fat32_t *fs, const char *oldpath, const char *newname)
{
    char parent[128], name[64];
    if (split_path(oldpath, parent, name) != 0) return -1;
    if (newname == NULL || newname[0] == 0) return -1;
    uint32_t parent_cluster = fs->root_cluster;
    if (parent[0] && find_dir(fs, parent, &parent_cluster) != 0) return -1;

    uint32_t lba = 0, off = 0;
    uint8_t raw[32], old_want[11], want[11];
    name11(name, old_want);
    if (dir_find(fs, parent_cluster, old_want, &lba, &off, raw) != 0) {
        return -1;
    }
    name11(newname, want);
    if (memcmp(raw, want, 11) == 0) return 0;
    if (dir_find(fs, parent_cluster, want, NULL, NULL, NULL) == 0)
        return -1;
    if (read_sector(fs, lba) != 0) return -1;
    memcpy(fs->sector + off, want, 11);
    return write_sector(fs, lba, fs->sector);
}

int fat32_unlink(fat32_t *fs, const char *path)
{
    uint32_t lba = 0, off = 0;
    uint8_t raw[32];
    if (find_path(fs, path, &lba, &off, raw, NULL, NULL, NULL) != 0) {
        return -1;
    }
    if (raw[11] & ATTR_DIR) return -1;
    uint32_t first = ((uint32_t)rd16(raw + 20) << 16) | rd16(raw + 26);
    if (free_chain(fs, first) != 0) return -1;
    if (read_sector(fs, lba) != 0) return -1;
    fs->sector[off] = 0xE5;
    if (write_sector(fs, lba, fs->sector) != 0) return -1;
    return fat_flush(fs);
}

/* ---------------------------------------------------------------- stream -- */
int fat32_open_read(fat32_t *fs, const char *path, fat32_file_t *f)
{
    if (fs == NULL || path == NULL || f == NULL) return -1;
    memset(f, 0, sizeof *f);
    uint32_t dir_lba = 0, dir_off = 0, first = 0, size = 0;
    uint8_t raw[32];
    if (find_path(fs, path, &dir_lba, &dir_off, raw, NULL, &first, &size) != 0)
        return -1;
    if (raw[11] & ATTR_DIR) return -1;
    f->fs = fs;
    f->dir_lba = dir_lba;
    f->dir_off = dir_off;
    f->first_cluster = first;
    f->cluster = first;
    f->size = size;
    f->mode = 0;
    return 0;
}

int fat32_open_write(fat32_t *fs, const char *path, fat32_file_t *f)
{
    char parent[128], name[64];
    if (fs == NULL || path == NULL || f == NULL) return -1;
    if (split_path(path, parent, name) != 0) return -1;
    uint32_t parent_cluster = fs->root_cluster;
    if (parent[0] && find_dir(fs, parent, &parent_cluster) != 0) return -1;

    uint8_t want[11];
    name11(name, want);
    uint32_t dir_lba = 0, dir_off = 0;
    uint8_t old[32];
    if (dir_find(fs, parent_cluster, want, &dir_lba, &dir_off, old) == 0) {
        if (old[11] & ATTR_DIR) return -1;
        uint32_t first = ((uint32_t)rd16(old + 20) << 16) | rd16(old + 26);
        if (free_chain(fs, first) != 0) return -1;
    } else if (dir_free_entry(fs, parent_cluster, &dir_lba, &dir_off) != 0) {
        return -1;
    }

    uint8_t e[32];
    memset(e, 0, sizeof e);
    memcpy(e, want, 11);
    e[11] = 0x20;
    if (read_sector(fs, dir_lba) != 0) return -1;
    memcpy(fs->sector + dir_off, e, 32);
    if (write_sector(fs, dir_lba, fs->sector) != 0) return -1;

    memset(f, 0, sizeof *f);
    f->fs = fs;
    f->dir_lba = dir_lba;
    f->dir_off = dir_off;
    f->mode = 1;
    return 0;
}

/* Open a write of a known size and reserve one contiguous cluster run for
 * it.  The caller writes 512-byte blocks straight into that run (data_lba +
 * pos/512), so the data phase does no FAT allocation.  The directory entry
 * is created at open with the final size, so a power cut before close leaves
 * only the .TMP name for fat32_recover_atomic() to unlink. */
int fat32_open_write_size(fat32_t *fs, const char *path, uint32_t size,
                          fat32_file_t *f)
{
    char parent[128], name[64];
    if (fs == NULL || path == NULL || f == NULL) return -1;
    if (split_path(path, parent, name) != 0) return -1;
    uint32_t parent_cluster = fs->root_cluster;
    if (parent[0] && find_dir(fs, parent, &parent_cluster) != 0) return -1;

    uint8_t want[11];
    name11(name, want);
    uint32_t dir_lba = 0, dir_off = 0, old_first = 0;
    uint8_t old[32];
    int had_old = (dir_find(fs, parent_cluster, want, &dir_lba, &dir_off,
                            old) == 0);
    if (had_old) {
        if (old[11] & ATTR_DIR) return -1;
        old_first = ((uint32_t)rd16(old + 20) << 16) | rd16(old + 26);
    }

    uint32_t need = size ? ((size - 1u) / fs->cluster_size) + 1u : 0u;
    uint32_t first = 0;
    if (need) {
        first = find_free_run(fs, need);
        if (first == 0) return -1;
        /* Claim the run in the FAT BEFORE dir_free_entry() can grow the parent
         * directory via alloc_cluster(), preventing directory/file cross-links. */
        for (uint32_t i = 0; i < need; i++) {
            uint32_t v = (i + 1u == need) ? FAT_EOC : first + i + 1u;
            if (fat_set(fs, first + i, v) != 0) {
                for (uint32_t j = 0; j < i; j++)
                    (void)fat_set(fs, first + j, 0);
                (void)fat_flush(fs);
                return -1;
            }
        }
        fs->next_free = (need > fs->max_cluster - first) ? 2u : first + need;
    }
    if (fat_flush(fs) != 0) goto fail_new;
    if (!had_old && dir_free_entry(fs, parent_cluster, &dir_lba, &dir_off) != 0)
        goto fail_new;

    uint8_t e[32];
    memset(e, 0, sizeof e);
    memcpy(e, want, 11);
    e[11] = 0x20;
    wr16(e + 20, (uint16_t)(first >> 16));
    wr16(e + 26, (uint16_t)first);
    wr32(e + 28, size);
    if (read_sector(fs, dir_lba) != 0) goto fail_new;
    memcpy(fs->sector + dir_off, e, 32);
    if (write_sector(fs, dir_lba, fs->sector) != 0) goto fail_new;

    if (had_old && old_first >= 2u) {
        if (free_chain(fs, old_first) != 0) return -1;
    }
    if (fat_flush(fs) != 0) return -1;

    memset(f, 0, sizeof *f);
    f->fs = fs;
    f->dir_lba = dir_lba;
    f->dir_off = dir_off;
    f->first_cluster = first;
    f->cluster = first;
    f->size = size;
    f->data_lba = first ? cluster_lba(fs, first) : 0;
    f->alloc_blocks = need * fs->spc;
    f->mode = 1;
    f->contig = 1;
    return 0;

fail_new:
    if (first >= 2u) {
        (void)free_chain(fs, first);
        (void)fat_flush(fs);
    }
    return -1;
}

int fat32_file_read(fat32_file_t *f, void *buf, uint32_t n, uint32_t *got)
{
    if (got) *got = 0;
    if (f == NULL || f->fs == NULL || f->mode != 0 || f->error || buf == NULL)
        return -1;
    if (f->pos >= f->size || n == 0) return 0;

    uint8_t *dst = (uint8_t *)buf;
    uint32_t total = 0;
    uint32_t spc = f->fs->spc;
    uint32_t csz = f->fs->cluster_size;

    while (total < n && f->pos < f->size) {
        if (f->cluster < 2u || f->cluster >= 0x0FFFFFF8u) {
            f->error = 1;
            break;
        }
        uint32_t within = f->pos % 512u;
        uint32_t rem = n - total;
        uint32_t fleft = f->size - f->pos;
        if (rem > fleft) rem = fleft;

        uint32_t off = f->pos % csz;
        uint32_t sec_in_cluster = off / 512u;
        uint32_t lba = cluster_lba(f->fs, f->cluster) + sec_in_cluster;

        /* Multi-sector fast path within the current cluster when aligned. */
        if (within == 0u && rem >= 1024u && f->fs->dev.read_multi != NULL &&
            (((uintptr_t)(dst + total)) & 3u) == 0u) {
            uint32_t count = rem / 512u;
            uint32_t cluster_left = spc - sec_in_cluster;
            if (count > cluster_left) count = cluster_left;
            if (count > 1u) {
                if (read_sectors(f->fs, lba, dst + total, count) != 0) {
                    f->error = 1;
                    break;
                }
                uint32_t bytes = count * 512u;
                f->pos += bytes;
                total += bytes;
                f->sector_valid = 0;
                if (f->pos % csz == 0u && f->pos < f->size) {
                    uint32_t next = cluster_next(f->fs, f->cluster);
                    if (next == 0u) {
                        f->error = 1;
                        break;
                    }
                    f->cluster = next;
                }
                continue;
            }
        }

        uint32_t take = 512u - within;
        if (take > rem) take = rem;

        if (!f->sector_valid || f->sector_lba != lba) {
            if (f->fs->dev.read == NULL ||
                f->fs->dev.read(f->fs->dev.ctx, lba, f->sector) != 0) {
                f->error = 1;
                break;
            }
            f->sector_lba = lba;
            f->sector_valid = 1;
        }
        memcpy(dst + total, f->sector + within, take);
        f->pos += take;
        total += take;
        if (f->pos % 512u == 0u) f->sector_valid = 0;

        if (f->pos % csz == 0u && f->pos < f->size) {
            uint32_t next = cluster_next(f->fs, f->cluster);
            if (next == 0u) {
                f->error = 1;
                break;
            }
            f->cluster = next;
        }
    }
    if (got) *got = total;
    return f->error ? -1 : 0;
}

static int file_write_sector(fat32_file_t *f, uint32_t lba, const uint8_t *buf)
{
    if (f->fs->dev.write == NULL ||
        f->fs->dev.write(f->fs->dev.ctx, lba, buf) != 0) {
        f->error = 1;
        return -1;
    }
    return 0;
}

int fat32_file_write(fat32_file_t *f, const void *buf, uint32_t n, uint32_t *put)
{
    if (put) *put = 0;
    if (f == NULL || f->fs == NULL || f->mode != 1 || f->error || buf == NULL)
        return -1;
    if (n == 0) return 0;

    const uint8_t *src = (const uint8_t *)buf;
    uint32_t total = 0;
    while (total < n) {
        uint32_t start = f->pos;
        if (f->contig) {
            if (start / 512u >= f->alloc_blocks) {
                f->error = 1;
                break;
            }
        } else {
            if (f->first_cluster == 0u) {
                uint32_t c = alloc_cluster(f->fs, 0);
                if (c == 0u) { f->error = 1; break; }
                f->first_cluster = c;
                f->cluster = c;
            } else if (start != 0u && start % f->fs->cluster_size == 0u) {
                uint32_t c = alloc_cluster(f->fs, f->cluster);
                if (c == 0u) { f->error = 1; break; }
                f->cluster = c;
            }
        }

        uint32_t within = start % 512u;
        uint32_t take = 512u - within;
        if (take > n - total) take = n - total;
        if (within == 0u) memset(f->sector, 0, sizeof f->sector);
        memcpy(f->sector + within, src + total, take);
        f->pos += take;
        if (f->pos > f->size) f->size = f->pos;
        total += take;

        if (within + take == 512u) {
            uint32_t lba;
            if (f->contig) {
                lba = f->data_lba + start / 512u;
            } else {
                uint32_t off = start % f->fs->cluster_size;
                lba = cluster_lba(f->fs, f->cluster) + off / 512u;
            }
            if (file_write_sector(f, lba, f->sector) != 0) break;
            f->sector_valid = 0;
        } else {
            f->sector_valid = 1;
        }
    }
    if (put) *put = total;
    return f->error ? -1 : 0;
}

int fat32_file_sync(fat32_file_t *f)
{
    if (f == NULL || f->fs == NULL || f->error) return -1;
    if (f->mode == 1 && f->sector_valid && f->pos != 0) {
        uint32_t within = f->pos % 512u;
        if (within != 0) {
            uint32_t base = f->pos - within;
            uint32_t lba = f->contig
                         ? f->data_lba + base / 512u
                         : cluster_lba(f->fs, f->cluster) +
                           (base % f->fs->cluster_size) / 512u;
            if (file_write_sector(f, lba, f->sector) != 0) return -1;
            f->sector_valid = 0;
        }
    }
    return fat32_sync(f->fs);
}

int fat32_file_close(fat32_file_t *f)
{
    if (f == NULL || f->fs == NULL || f->error) return -1;
    if (f->mode == 1) {
        if (fat32_file_sync(f) != 0) return -1;
        if (fat_flush(f->fs) != 0) return -1;
        if (read_sector(f->fs, f->dir_lba) != 0) return -1;
        uint8_t *e = f->fs->sector + f->dir_off;
        wr16(e + 20, (uint16_t)(f->first_cluster >> 16));
        wr16(e + 26, (uint16_t)f->first_cluster);
        wr32(e + 28, f->size);
        if (write_sector(f->fs, f->dir_lba, f->fs->sector) != 0) return -1;
        if (fat32_sync(f->fs) != 0) return -1;
        f->mode = 0;
    }
    return 0;
}

int fat32_file_set_pos(fat32_file_t *f, uint32_t pos)
{
    if (f == NULL || f->fs == NULL || f->mode != 0) return -1;
    if (pos > f->size) return -1;
    uint32_t c = f->first_cluster;
    uint32_t skip = pos / f->fs->cluster_size;
    while (skip-- && c >= 2 && c < 0x0FFFFFF8u)
        c = cluster_next(f->fs, c);
    if (pos != 0 && c < 2) return -1;
    f->cluster = c;
    f->pos = pos;
    f->sector_valid = 0;
    return 0;
}

/* ---------------------------------------------------------------- atomic -- */
int fat32_exists(fat32_t *fs, const char *path)
{
    if (fs == NULL || path == NULL) return 0;
    return find_path(fs, path, NULL, NULL, NULL, NULL, NULL, NULL) == 0;
}

static const char *path_basename(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/') base = p + 1;
    }
    return base;
}

/* Build a sibling 8.3 name with a different extension, keeping the parent. */
static int make_sibling(const char *path, const char *ext, char *out, int cap)
{
    const char *slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') slash = p;
    }
    const char *base = slash ? slash + 1 : path;
    const char *dot = NULL;
    for (const char *p = base; *p; p++) {
        if (*p == '.') dot = p;
    }
    int n = 0;
    if (slash != NULL) {
        int plen = (int)(slash - path) + 1;
        if (plen >= cap) return -1;
        memcpy(out, path, (size_t)plen);
        n = plen;
    }
    int blen = dot ? (int)(dot - base) : (int)strlen(base);
    if (blen > 8) blen = 8;
    if (n + blen + 1 + 3 >= cap) return -1;
    memcpy(out + n, base, (size_t)blen);
    n += blen;
    out[n++] = '.';
    for (int i = 0; i < 3; i++) out[n++] = ext[i];
    out[n] = 0;
    return 0;
}

int fat32_sibling_name(const char *path, const char *ext, char *out, int cap)
{
    if (path == NULL || ext == NULL || out == NULL || cap <= 0)
        return -1;
    return make_sibling(path, ext, out, cap);
}

static int dev_sync(fat32_t *fs)
{
    if (fat_flush(fs) != 0) return -1;
    return fs->dev.sync ? fs->dev.sync(fs->dev.ctx) : 0;
}

int fat32_sync(fat32_t *fs)
{
    if (fs == NULL) return -1;
    return dev_sync(fs);
}

int fat32_recover_atomic(fat32_t *fs, const char *path)
{
    char tmp[128], bak[128];
    if (fs == NULL || path == NULL) return -1;
    if (make_sibling(path, "TMP", tmp, sizeof tmp) != 0) return -1;
    if (make_sibling(path, "BAK", bak, sizeof bak) != 0) return -1;

    /* A crash after target->BAK leaves no target: restore the backup.  A
     * crash after temp->target leaves a new target and an old backup: drop
     * the backup. */
    if (fat32_exists(fs, bak)) {
        if (fat32_exists(fs, path)) {
            if (fat32_unlink(fs, bak) != 0) return -1;
        } else {
            if (fat32_rename(fs, bak, path_basename(path)) != 0) return -1;
        }
    }
    /* A temp file is never the committed copy. */
    if (fat32_exists(fs, tmp)) {
        if (fat32_unlink(fs, tmp) != 0) return -1;
    }
    return 0;
}

int fat32_write_file_atomic(fat32_t *fs, const char *path, const void *data,
                            uint32_t len)
{
    char tmp[128], bak[128];
    if (fs == NULL || path == NULL || data == NULL) return -1;
    if (make_sibling(path, "TMP", tmp, sizeof tmp) != 0) return -1;
    if (make_sibling(path, "BAK", bak, sizeof bak) != 0) return -1;

    /* Recover a previous crash before touching anything. */
    if (fat32_recover_atomic(fs, path) != 0) return -1;

    if (fat32_write_file(fs, tmp, data, len) != 0) return -1;
    if (dev_sync(fs) != 0) return -1;

    int had_target = fat32_exists(fs, path);
    if (had_target) {
        if (fat32_rename(fs, path, path_basename(bak)) != 0) return -1;
        if (dev_sync(fs) != 0) return -1;
    }

    if (fat32_rename(fs, tmp, path_basename(path)) != 0) {
        if (had_target) {
            (void)fat32_rename(fs, bak, path_basename(path));
        }
        return -1;
    }
    if (dev_sync(fs) != 0) return -1;

    if (had_target) {
        if (fat32_unlink(fs, bak) != 0) return -1;
        if (dev_sync(fs) != 0) return -1;
    }
    return 0;
}
