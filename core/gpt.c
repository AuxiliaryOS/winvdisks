/* SPDX-License-Identifier: GPL-2.0-or-later */
/* See include/wvd_gpt.h. The table is never written. */
#include "../include/wvd_gpt.h"
#include <string.h>

#define HEADER 92u

typedef struct table {
    uint64_t first, last, entries_lba;
    uint32_t count, entry_size, entries_crc;
    uint8_t disk[16];
    const uint8_t *entries;
} table;

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* crc: 0 to begin with */
static uint32_t crc32_of(uint32_t crc, const uint8_t *p, uint32_t n)
{
    uint32_t c = ~crc;

    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int bit = 0; bit < 8; bit++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* The header at lba and its entries, both checked. header: one sector; entries: room for WVD_GPT_ENTRIES. */
static int read_table(wvd_gpt_read read, void *ctx, uint32_t sector, uint64_t sectors, uint64_t lba, uint8_t *header,
                      uint8_t *entries, table *t)
{
    static const uint8_t zero[4] = { 0 };
    uint32_t size, bytes, rounded, crc;
    uint64_t count;
    int r = read(ctx, lba * sector, header, sector);

    if (r)
        return r;
    size = le32(header + 12);
    if (memcmp(header, "EFI PART", 8) || le32(header + 8) != 0x00010000u || size < HEADER || size > sector)
        return WVD_GPT_CORRUPT;
    crc = crc32_of(0, header, 16);
    crc = crc32_of(crc, zero, 4);       /* the CRC counts as zero in itself */
    crc = crc32_of(crc, header + 20, size - 20);
    t->first = le64(header + 40);
    t->last = le64(header + 48);
    memcpy(t->disk, header + 56, 16);
    t->entries_lba = le64(header + 72);
    t->count = le32(header + 80);
    t->entry_size = le32(header + 84);
    t->entries_crc = le32(header + 88);
    if (crc != le32(header + 16) || le64(header + 24) != lba || t->first > t->last || t->last >= sectors || t->entry_size < 128 ||
        t->entry_size > 4096 || t->entry_size % 8 || !t->count || t->count > WVD_GPT_ENTRIES / t->entry_size ||
        t->entries_lba < 2 || t->entries_lba >= sectors)
        return WVD_GPT_CORRUPT;
    bytes = t->count * t->entry_size;
    rounded = (bytes + sector - 1) / sector * sector;
    count = rounded / sector;
    /* On the disk, and in front of the partitions or behind them */
    if (count > sectors - t->entries_lba || (t->entries_lba + count > t->first && t->entries_lba <= t->last))
        return WVD_GPT_CORRUPT;
    r = read(ctx, t->entries_lba * sector, entries, rounded);
    if (r)
        return r;
    if (crc32_of(0, entries, bytes) != t->entries_crc)
        return WVD_GPT_CORRUPT;
    t->entries = entries;
    return 0;
}

int wvd_gpt_find(wvd_gpt_read read, void *ctx, uint32_t sector, uint64_t length, const uint8_t guid[16], void *work,
                 wvd_gpt_found *out)
{
    static const uint8_t unused[16] = { 0 };    /* the type of an entry that is free */
    uint8_t *header = work, *room = header + WVD_GPT_SECTOR_MOST;
    table first, backup;
    const table *t = &first;
    uint64_t sectors;

    memset(out, 0, sizeof(*out));
    if (sector < 512 || sector > WVD_GPT_SECTOR_MOST || (sector & (sector - 1)) || !length || length % sector ||
        length / sector < 3)
        return WVD_GPT_CORRUPT;
    sectors = length / sector;
    out->primary = read_table(read, ctx, sector, sectors, 1, header, room, &first);
    out->backup = read_table(read, ctx, sector, sectors, sectors - 1, header, room + WVD_GPT_ENTRIES, &backup);
    if (out->primary) {
        if (out->backup)
            return out->primary;
        out->notes |= WVD_GPT_PRIMARY_UNUSABLE;
        t = &backup;
    } else if (out->backup) {
        out->notes |= WVD_GPT_BACKUP_UNUSABLE;
    } else if (first.first != backup.first || first.last != backup.last || first.count != backup.count ||
               first.entry_size != backup.entry_size || first.entries_crc != backup.entries_crc ||
               memcmp(first.disk, backup.disk, sizeof(first.disk))) {
        /* One of them is wrong, and it is not known which: writing to the wrong place is worse than not starting. */
        out->notes |= WVD_GPT_DIFFER;
        return WVD_GPT_CORRUPT;
    }
    for (uint32_t i = 0; i < t->count; i++) {
        const uint8_t *e = t->entries + (size_t)i * t->entry_size;
        uint64_t from, to;

        if (!memcmp(e, unused, 16) || memcmp(e + 16, guid, 16))
            continue;
        from = le64(e + 32);
        to = le64(e + 40);
        if (from < t->first || to > t->last || from > to)
            return WVD_GPT_CORRUPT;
        if (!out->count++) {
            out->start = from * sector;
            out->size = (to - from + 1) * sector;
        }
    }
    return 0;
}
