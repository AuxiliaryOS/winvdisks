/* SPDX-License-Identifier: GPL-2.0-or-later */
/* FAT32 and FAT16. Follows Microsoft's "FAT: General Overview of On-Disk Format" 1.03. */
#include "wvd_int.h"
#include "wvd_fs.h"

#define CACHE 4096u
#define MAX_DIR_SIZE (2u << 20)         /* 65536 entries */
#define ROOT16 0u                       /* node id of the root of FAT16, which is not in the FAT */

typedef struct fat {
    wvd_source *dev;
    bool fat16;
    uint32_t cluster_size;
    uint32_t clusters;
    uint64_t table, data;
    uint64_t root16;                    /* offset and size of the root directory of FAT16 */
    uint32_t root16_size;
    uint64_t cached;                    /* offset of what is in cache, 0: nothing */
    uint32_t want;                      /* units in name */
    uint16_t name[256];
    uint16_t lfn[260];
    uint8_t cache[CACHE];
    uint8_t dir[CACHE];
} fat;

static bool boot_ok(const uint8_t *b)
{
    uint32_t bps = rd_le16(b + 11), spc = b[13];

    return b[510] == 0x55 && b[511] == 0xAA && is_pow2(bps) && bps >= 512 && bps <= 4096 && is_pow2(spc) &&
           rd_le16(b + 14) && b[16] >= 1 && b[16] <= 2 && b[21] >= 0xF0 && memcmp(b + 3, "EXFAT   ", 8) &&
           memcmp(b + 3, "NTFS    ", 8) && (rd_le16(b + 22) || rd_le32(b + 36));
}

static bool fat_probe(wvd_source *dev)
{
    uint8_t b[512];

    return !wvd_src_read(dev, 0, b, sizeof(b)) && boot_ok(b);
}

static int fat_next(fat *f, uint32_t cluster, uint32_t *next)
{
    uint64_t at = f->table + (uint64_t)cluster * (f->fat16 ? 2 : 4), base = at & ~(uint64_t)(CACHE - 1);

    if (base != f->cached || !f->cached) {
        size_t n = (size_t)WVD_MIN((uint64_t)CACHE, f->dev->size - WVD_MIN(base, f->dev->size));
        int r = wvd_src_read(f->dev, base, f->cache, n);

        f->cached = 0;
        if (r)
            return r;
        memset(f->cache + n, 0, CACHE - n);
        f->cached = base;
    }
    *next = f->fat16 ? rd_le16(f->cache + (at - base)) : rd_le32(f->cache + (at - base)) & 0x0FFFFFFF;
    return WVD_OK;
}

static int fat_mount(wvd_source *dev, void **fs, wvd_fs_node *root, bool *writable)
{
    uint32_t bps, reserved, fat_size, sectors, meta, flags = 0;
    uint8_t b[512];
    fat *f;
    int r = wvd_src_read(dev, 0, b, sizeof(b));

    if (r)
        return r;
    if (!boot_ok(b))
        return WVD_ECORRUPT;
    f = *fs = wvd_alloc(sizeof(*f));
    if (!f)
        return WVD_ENOMEM;
    f->dev = dev;
    bps = rd_le16(b + 11);
    f->cluster_size = bps * b[13];
    reserved = rd_le16(b + 14);
    fat_size = rd_le16(b + 22) ? rd_le16(b + 22) : rd_le32(b + 36);
    sectors = rd_le16(b + 19) ? rd_le16(b + 19) : rd_le32(b + 32);
    f->root16_size = rd_le16(b + 17) * 32u;
    if (f->cluster_size > 65536 || fat_size > UINT32_MAX / 4)
        return WVD_ECORRUPT;
    meta = reserved + fat_size * b[16] + (f->root16_size + bps - 1) / bps;
    if (sectors <= meta || (uint64_t)sectors * bps > dev->size)
        return WVD_ECORRUPT;
    f->clusters = (sectors - meta) / b[13];
    f->data = (uint64_t)meta * bps;
    f->root16 = (uint64_t)(reserved + fat_size * b[16]) * bps;
    f->table = (uint64_t)reserved * bps;
    /* The specification goes by the number of clusters alone, but both Windows and Linux look here first. */
    f->fat16 = rd_le16(b + 22);
    if (f->fat16 && f->clusters < 4085)
        return WVD_EUNSUPP;             /* FAT12 */
    if (f->fat16 != !!f->root16_size || (f->fat16 && f->clusters >= 65525))
        return WVD_ECORRUPT;
    if (!f->fat16) {
        if (rd_le16(b + 42))            /* version */
            return WVD_EUNSUPP;
        flags = rd_le16(b + 40);
        if (flags & 0x80) {             /* only one of the FATs is kept up to date */
            if ((flags & 15) >= b[16])
                return WVD_ECORRUPT;
            f->table += (uint64_t)(flags & 15) * fat_size * bps;
        }
    }
    if ((uint64_t)fat_size * bps / (f->fat16 ? 2 : 4) < (uint64_t)f->clusters + 2)
        return WVD_ECORRUPT;
    root->dir = true;
    root->id = f->fat16 ? ROOT16 : rd_le32(b + 44);
    *writable = true;       /* no journal: what is on the disk is the current state, also after an unclean unmount */
    return WVD_OK;
}

static void fat_unmount(void *fs)
{
    wvd_free(fs);
}

static int fat_map(void *fs, const wvd_fs_node *node, wvd_fs_map *map)
{
    fat *f = fs;
    uint32_t cluster = (uint32_t)node->id, seen = 0;
    uint64_t at = 0;
    int r;

    if (node->dir && f->fat16 && node->id == ROOT16) {
        map->size = f->root16_size;
        return wvd_fs_map_add(f->dev, map, 0, f->root16, f->root16_size, false);
    }
    while (node->dir || at < node->size) {
        uint64_t n = f->cluster_size;

        if (cluster >= (f->fat16 ? 0xFFF8u : 0x0FFFFFF8u) && node->dir)
            break;
        if (cluster < 2 || cluster >= f->clusters + 2 || seen++ >= f->clusters)
            return WVD_ECORRUPT;        /* free, bad, or an end that comes too early */
        if (node->dir && at >= MAX_DIR_SIZE)
            return WVD_ECORRUPT;
        if (!node->dir)
            n = WVD_MIN(n, node->size - at);
        r = wvd_fs_map_add(f->dev, map, at, f->data + (uint64_t)(cluster - 2) * f->cluster_size, n, false);
        if (!r)
            r = fat_next(f, cluster, &cluster);
        if (r)
            return r;
        at += n;
    }
    /* A cluster that is free or bad by now is not the file's: the chain must go on or end behind the last one. */
    if (!node->dir && at && cluster < (f->fat16 ? 0xFFF8u : 0x0FFFFFF8u) && (cluster < 2 || cluster >= f->clusters + 2))
        return WVD_ECORRUPT;
    map->size = at;
    return WVD_OK;
}

static uint8_t short_sum(const uint8_t *name)
{
    uint8_t s = 0;

    for (int i = 0; i < 11; i++)
        s = (uint8_t)((s << 7 | s >> 1) + name[i]);
    return s;
}

static bool short_equal(const fat *f, const uint8_t *e)
{
    uint8_t n[24];
    uint32_t len = 0;

    for (int i = 0; i < 11; i++) {
        if (i == 8 && e[8] != ' ') {
            n[len++] = '.';
            n[len++] = 0;
        }
        if (e[i] == ' ')
            continue;
        if (e[i] >= 0x80)
            return false;               /* a code page: such a file has a long name as well */
        n[len++] = e[i];
        n[len++] = 0;
    }
    return len == f->want * 2 && wvd_fs_name_equal(f->name, n, f->want);
}

static int fat_lookup(void *fs, const wvd_fs_node *dir, const char *name, size_t len, wvd_fs_node *out)
{
    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    fat *f = fs;
    wvd_fs_map map = { 0 };
    uint32_t expect = 0, units = 0;     /* long name: the next part, and its length so far */
    uint8_t sum = 0;
    bool end = false;
    int r;

    f->want = wvd_fs_utf16(name, len, f->name, 256);
    if (!f->want)
        return WVD_ENOENT;
    r = fat_map(f, dir, &map);
    for (uint64_t pos = 0; !r && !end && pos < map.size; pos += CACHE) {
        uint32_t n = (uint32_t)WVD_MIN((uint64_t)CACHE, map.size - pos);

        r = wvd_fs_map_read(f->dev, &map, pos, f->dir, n);
        for (uint32_t i = 0; !r && i + 32 <= n; i += 32) {
            const uint8_t *e = f->dir + i;
            bool match;

            if (!e[0]) {
                end = true;
                break;
            }
            if (e[0] == 0xE5) {
                expect = units = 0;
                continue;
            }
            if ((e[11] & 0x3F) == 0x0F) {
                uint32_t part = e[0] & 0x3F;

                if (e[0] & 0x40) {      /* the last part comes first */
                    units = 0;
                    expect = part;
                    sum = e[13];
                }
                if (!part || part > 20 || part != expect || sum != e[13]) {
                    expect = units = 0;
                    continue;
                }
                for (int k = 0; k < 13; k++) {
                    uint16_t c = rd_le16(e + at[k]);

                    f->lfn[(part - 1) * 13 + k] = c;
                    if ((e[0] & 0x40) && c && c != 0xFFFF)
                        units = (part - 1) * 13 + k + 1;
                }
                expect = part - 1;
                if (!expect)
                    expect = UINT32_MAX;    /* complete */
                continue;
            }
            match = expect == UINT32_MAX && units == f->want && sum == short_sum(e) &&
                    wvd_fs_name_equal(f->name, (const uint8_t *)f->lfn, units);
            expect = units = 0;
            if ((e[11] & 0x08) || (!match && !short_equal(f, e)))
                continue;
            out->dir = e[11] & 0x10;
            out->id = rd_le16(e + 26) | (f->fat16 ? 0 : (uint32_t)(rd_le16(e + 20) & 0x0FFF) << 16);
            out->size = out->dir ? 0 : rd_le32(e + 28);
            wvd_fs_map_free(&map);
            return out->dir && !out->id ? WVD_ECORRUPT : WVD_OK;
        }
    }
    wvd_fs_map_free(&map);
    return r ? r : WVD_ENOENT;
}

const wvd_fs_driver wvd_fs_fat32 = {
    .name = "fat32",
    .probe = fat_probe,
    .mount = fat_mount,
    .unmount = fat_unmount,
    .lookup = fat_lookup,
    .map = fat_map,
};
