/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * VHDX images: fixed, dynamic and differencing.
 *
 * Based on auxos user/vhdmap/vhdx.c (35a221b0f3, relicensed by its author) and, for the log, on the
 * description in [MS-VHDX] and QEMU block/vhdx-log.c v10.0.0 (LGPL-2.0-or-later):
 * Copyright (c) 2013 Red Hat, Inc., Jeff Cody <jcody@redhat.com>
 *
 * An image that was not closed cleanly has metadata updates in its log which must be applied before
 * anything else is read. They are kept as patches laid over the file; opening for writing applies them.
 *
 * Changes of the BAT and of sector bitmaps go through the log. Those of the bitmaps are collected until the next flush: until
 * then a sector that was written may as well turn out not to be, and be the parent's again.
 */
#include "wvd_int.h"
#include "wvd_fs.h"

#define MIB (1u << 20)
#define HEADER_SIZE 4096u
#define TABLE_SIZE 65536u
#define SECTOR 4096u                    /* unit of the log */
#define MAX_LOG_SIZE (64u * MIB)
#define MAX_PATCHES 65536u              /* every read of a dirty image looks at all of them */
#define MAX_DISK_SIZE (64ull << 40)
#define BAT_CACHE_UNIT 4096u
#define LOG_DESC_SIZE 32u
#define MAX_DIRTY 64u                   /* changed sectors of bitmaps; with one more they fit an entry and the smallest log */

enum { BLOCK_NOT_PRESENT, BLOCK_UNDEFINED, BLOCK_ZERO, BLOCK_UNMAPPED,
       BLOCK_UNMAPPED_V095 = 5, BLOCK_FULLY_PRESENT, BLOCK_PARTIALLY_PRESENT };

/* GUIDs as stored */
static const uint8_t guid_bat[16] =
    { 0x66,0x77,0xc2,0x2d,0x23,0xf6,0x00,0x42,0x9d,0x64,0x11,0x5e,0x9b,0xfd,0x4a,0x08 };
static const uint8_t guid_metadata[16] =
    { 0x06,0xa2,0x7c,0x8b,0x90,0x47,0x9a,0x4b,0xb8,0xfe,0x57,0x5f,0x05,0x0f,0x88,0x6e };
static const uint8_t guid_file_params[16] =
    { 0x37,0x67,0xa1,0xca,0x36,0xfa,0x43,0x4d,0xb3,0xb6,0x33,0xf0,0xaa,0x44,0xe7,0x6b };
static const uint8_t guid_disk_size[16] =
    { 0x24,0x42,0xa5,0x2f,0x1b,0xcd,0x76,0x48,0xb2,0x11,0x5d,0xbe,0xd8,0x3b,0xf4,0xb8 };
static const uint8_t guid_disk_id[16] =
    { 0xab,0x12,0xca,0xbe,0xe6,0xb2,0x23,0x45,0x93,0xef,0xc3,0x09,0xe0,0x00,0xc7,0x46 };
static const uint8_t guid_logical_sector[16] =
    { 0x1d,0xbf,0x41,0x81,0x6f,0xa9,0x09,0x47,0xba,0x47,0xf2,0x33,0xa8,0xfa,0xab,0x5f };
static const uint8_t guid_physical_sector[16] =
    { 0xc7,0x48,0xa3,0xcd,0x5d,0x44,0x71,0x44,0x9c,0xc9,0xe9,0x88,0x52,0x51,0xc5,0x56 };
static const uint8_t guid_parent_locator[16] =
    { 0x2d,0x5f,0xd3,0xa8,0x0b,0xb3,0x4d,0x45,0xab,0xf7,0xd3,0xd8,0x48,0x34,0xab,0x0c };

typedef struct patch {
    uint64_t offset;                    /* in the file */
    uint64_t length;
    uint64_t data;                      /* file offset of the data sector in the log; 0: zeros */
    uint8_t lead[8], trail[4];          /* ends of the sector, which the log keeps apart */
} patch;

typedef struct vhdx_log {
    uint64_t offset;                    /* in the file */
    uint32_t size;
    uint8_t guid[16];
} vhdx_log;

typedef struct log_entry {
    uint32_t start;                     /* in the log */
    uint32_t length;
    uint32_t tail;
    uint32_t descs;
    uint64_t seq;
    uint64_t flushed, last;             /* file sizes */
} log_entry;

typedef struct vhdx_writer {
    uint8_t header[HEADER_SIZE];        /* the current one */
    uint8_t sector[SECTOR];             /* of the BAT, being changed */
    uint8_t *entry;                     /* room sectors and the one in front of them */
    uint32_t room;
    uint8_t *dirty;                     /* sectors of bitmaps, not in the file yet */
    uint64_t dirty_at[MAX_DIRTY];
    uint32_t dirties;
    uint32_t slot;                      /* 1 or 2: where the current header is, in units of 64 KiB */
    vhdx_log log;
    uint32_t log_at;
    uint64_t log_seq;
    bool begun;                         /* the header names our log */
    bool marked;                        /* the header has new GUIDs since the file was opened */
    uint64_t next;                      /* the payload block behind the ones that got a place last */
    uint32_t run;                       /* blocks that got one from the front to the end, up to next */
    uint64_t ahead[64];                 /* payload blocks that got a place ahead of their first write */
    uint32_t aheads;
} vhdx_writer;

#define ADD_AHEAD (32u << 20)           /* bytes of blocks that one growth of a sequential write adds at most */

typedef struct vhdx_state {
    uint64_t file_size;                 /* with the growth recorded in the log */
    patch *patches;                     /* later ones win */
    uint32_t patch_count;
    uint64_t regions_end;               /* what is used of the file besides the blocks */
    uint64_t bat_offset;
    uint32_t bat_size;
    uint32_t chunk_ratio;               /* payload blocks for each sector bitmap entry in the BAT */
    wvd_cache bat;                      /* offsets are relative to bat_offset */
    bool differencing;
    wvd_cache bitmap;                   /* sector bitmaps of a differencing image; offsets in the file */
    vhdx_writer *w;                     /* NULL: read only */
} vhdx_state;

static bool vhdx_probe(wvd_source *src)
{
    uint8_t id[8];

    return !wvd_src_read(src, 0, id, sizeof(id)) && !memcmp(id, "vhdxfile", 8);
}

/* CRC-32C with the 4 checksum bytes at offset 4 taken as zeros */
static uint32_t crc_blanked(const uint8_t *p, size_t len)
{
    static const uint8_t zero[4] = { 0 };

    return wvd_crc32c(wvd_crc32c(wvd_crc32c(0, p, 4), zero, 4), p + 8, len - 8);
}

/* Read the file as it is after replaying the log. */
static int file_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    vhdx_state *s = img->priv;
    uint8_t *out = buf;
    size_t have;
    int r;

    if (!in_range(offset, len, s->file_size))
        return WVD_ECORRUPT;
    have = offset < img->src->size ? (size_t)WVD_MIN((uint64_t)len, img->src->size - offset) : 0;
    memset(out + have, 0, len - have);
    r = wvd_src_read(img->src, have ? offset : 0, out, have);
    for (uint32_t i = 0; !r && i < s->patch_count; i++) {
        const patch *p = &s->patches[i];
        uint64_t from = p->offset > offset ? p->offset : offset;
        uint64_t to = WVD_MIN(p->offset + p->length, offset + len);

        if (from >= to)
            continue;
        if (!p->data) {
            memset(out + (from - offset), 0, (size_t)(to - from));
            continue;
        }
        r = wvd_src_read(img->src, p->data + (from - p->offset), out + (from - offset), (size_t)(to - from));
        for (uint64_t at = from; !r && at < to; at++) {
            uint64_t in = at - p->offset;

            if (in < 8)
                out[at - offset] = p->lead[in];
            else if (in >= SECTOR - 4)
                out[at - offset] = p->trail[in - (SECTOR - 4)];
            else
                at = p->offset + SECTOR - 5;    /* on to the trailing bytes */
        }
    }
    return r;
}

static int log_read_sector(wvd_image *img, const vhdx_log *log, uint32_t at, uint8_t *buf)
{
    return wvd_src_read(img->src, log->offset + at % log->size, buf, SECTOR);
}

static uint32_t desc_sectors(uint32_t descs)
{
    return (uint32_t)(((uint64_t)descs * LOG_DESC_SIZE + 64 + SECTOR - 1) / SECTOR);
}

/* Is there a whole, correct entry at start? */
static int log_check_entry(wvd_image *img, const vhdx_log *log, uint32_t start, uint8_t *buf,
                           log_entry *e, bool *valid)
{
    uint32_t stored, crc = 0;
    int r = log_read_sector(img, log, start, buf);

    *valid = false;
    if (r || memcmp(buf, "loge", 4) || memcmp(buf + 32, log->guid, 16))
        return r;
    e->start = start;
    stored = rd_le32(buf + 4);
    e->length = rd_le32(buf + 8);
    e->tail = rd_le32(buf + 12);
    e->seq = rd_le64(buf + 16);
    e->descs = rd_le32(buf + 24);
    e->flushed = rd_le64(buf + 48);
    e->last = rd_le64(buf + 56);
    if (!e->seq || !e->length || e->length % SECTOR || e->length > log->size || e->tail % SECTOR ||
        e->tail >= log->size || desc_sectors(e->descs) > e->length / SECTOR)
        return WVD_OK;
    for (uint32_t at = 0; at < e->length; at += SECTOR) {
        if (at) {
            r = log_read_sector(img, log, start + at, buf);
            if (r)
                return r;
            crc = wvd_crc32c(crc, buf, SECTOR);
        } else {
            crc = crc_blanked(buf, SECTOR);
        }
    }
    *valid = WVD_SUM_OK(crc == stored);
    return WVD_OK;
}

/*
 * The entries to replay are the run of consecutive sequence numbers with the highest numbers, from the
 * entry which the last one names as the tail. first is that entry, last the last one.
 */
static int log_find(wvd_image *img, const vhdx_log *log, uint8_t *buf, log_entry *first, log_entry *last,
                    bool *found)
{
    uint32_t start = 0;

    *found = false;
    while (start < log->size) {
        log_entry head = { 0 }, tail = { 0 }, e;
        uint32_t next = start, used = 0;
        bool any = false, has_tail = false, valid;

        for (;;) {
            int r = log_check_entry(img, log, next % log->size, buf, &e, &valid);

            if (r)
                return r;
            if (!valid || (any && e.seq != head.seq + 1) || e.length > log->size - used)
                break;
            any = true;
            head = e;
            used += e.length;
            next += e.length;
        }
        if (!any) {
            start += SECTOR;
            continue;
        }
        /* Walk the run again for the entry the head points to. */
        for (uint32_t at = start; at < next && !has_tail; at += tail.length) {
            int r = log_check_entry(img, log, at % log->size, buf, &tail, &valid);

            if (r)
                return r;
            if (!valid)
                return WVD_EIO;         /* it was valid a moment ago */
            has_tail = tail.start == head.tail;
        }
        if (has_tail && (!*found || head.seq > last->seq)) {
            *found = true;
            *first = tail;
            *last = head;
        }
        /* A run starting inside this one would end at the same head, so go on behind it. */
        start = next;
    }
    return WVD_OK;
}

/* Turn the descriptors of one entry into patches. */
static int log_load_entry(wvd_image *img, const vhdx_log *log, const log_entry *e, uint8_t *buf)
{
    vhdx_state *s = img->priv;
    uint32_t data = desc_sectors(e->descs) * SECTOR;
    uint32_t loaded = UINT32_MAX;

    for (uint32_t i = 0; i < e->descs; i++) {
        uint32_t at = 64 + i * LOG_DESC_SIZE;
        const uint8_t *d = buf + at % SECTOR;
        patch *p = &s->patches[s->patch_count];
        int r;

        if (loaded != at / SECTOR) {
            loaded = at / SECTOR;
            r = log_read_sector(img, log, e->start + loaded * SECTOR, buf);
            if (r)
                return r;
        }
        p->offset = rd_le64(d + 16);
        if (rd_le64(d + 24) != e->seq || p->offset % SECTOR)
            return WVD_ECORRUPT;
        if (!memcmp(d, "zero", 4)) {
            p->length = rd_le64(d + 8);
            p->data = 0;
        } else if (!memcmp(d, "desc", 4)) {
            uint8_t head[8], seq_low[4];

            if (data >= e->length)
                return WVD_ECORRUPT;
            p->length = SECTOR;
            p->data = log->offset + (e->start + data) % log->size;
            memcpy(p->trail, d + 4, 4);
            memcpy(p->lead, d + 8, 8);
            data += SECTOR;
            r = wvd_src_read(img->src, p->data, head, 8);
            if (!r)
                r = wvd_src_read(img->src, p->data + SECTOR - 4, seq_low, 4);
            if (r)
                return r;
            if (memcmp(head, "data", 4) || rd_le32(head + 4) != (uint32_t)(e->seq >> 32) ||
                rd_le32(seq_low) != (uint32_t)e->seq)
                return WVD_ECORRUPT;
        } else {
            return WVD_ECORRUPT;
        }
        if (p->length % SECTOR || !in_range(p->offset, p->length, INT64_MAX))
            return WVD_ECORRUPT;
        s->patch_count++;
    }
    return WVD_OK;
}

static int log_replay(wvd_image *img, const vhdx_log *log, uint8_t *buf)
{
    vhdx_state *s = img->priv;
    log_entry first, last, e;
    uint64_t descs = 0;
    bool valid;
    int r = log_find(img, log, buf, &first, &last, &valid);

    /* Opening for writing sets the log GUID before the first entry, so an empty log is fine. */
    if (r || !valid)
        return r;
    img->dirty = true;
    /* The file was at least this long once: it has been cut. */
    if (last.flushed > img->src->size)
        return WVD_ECORRUPT;
    if (last.last > INT64_MAX - MIB)
        return WVD_ECORRUPT;
    if (last.last > s->file_size)
        s->file_size = (last.last + MIB - 1) & ~(uint64_t)(MIB - 1);

    for (int pass = 0; pass < 2; pass++) {
        uint32_t at = first.start;

        do {
            r = log_check_entry(img, log, at, buf, &e, &valid);
            if (r)
                return r;
            if (!valid)
                return WVD_EIO;
            if (pass)
                r = log_load_entry(img, log, &e, buf);
            else
                descs += e.descs;
            if (r)
                return r;
            at = (at + e.length) % log->size;
        } while (e.seq != last.seq);
        if (!pass) {
            if (!descs)
                return WVD_OK;
            if (descs > MAX_PATCHES)
                return WVD_EUNSUPP;
            s->patches = wvd_alloc((size_t)descs * sizeof(patch));
            if (!s->patches)
                return WVD_ENOMEM;
        }
    }
    return WVD_OK;
}

static bool header_ok(const uint8_t *h)
{
    return !memcmp(h, "head", 4) && WVD_SUM_OK(crc_blanked(h, HEADER_SIZE) == rd_le32(h + 4)) &&
           rd_le16(h + 66) == 1;
}

/* Pick the current header and replay the log it names. buf holds TABLE_SIZE bytes. */
static int load_header(wvd_image *img, uint8_t *buf)
{
    static const uint8_t zero[16] = { 0 };
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    uint8_t *h = buf, *h2 = buf + HEADER_SIZE;
    bool ok, ok2;
    vhdx_log log;
    int r = wvd_src_read(img->src, 1 * TABLE_SIZE, h, HEADER_SIZE);

    if (!r)
        r = wvd_src_read(img->src, 2 * TABLE_SIZE, h2, HEADER_SIZE);
    if (r)
        return r;
    ok = header_ok(h);
    ok2 = header_ok(h2);
    if (!ok && !ok2)
        return WVD_ECORRUPT;
    if (!ok || (ok2 && rd_le64(h2 + 8) > rd_le64(h + 8)))
        h = h2;
    memcpy(img->id, h + 32, 16);        /* data write GUID */
    if (w) {
        memcpy(w->header, h, HEADER_SIZE);
        w->slot = h == h2 ? 2 : 1;
        w->log.size = rd_le32(h + 68);
        w->log.offset = rd_le64(h + 72);
        /* Without a usable log there is no safe way to change the BAT. */
        if (rd_le16(h + 64) || !w->log.size || w->log.size % MIB || w->log.offset % MIB || w->log.offset < MIB ||
            !in_range(w->log.offset, w->log.size, img->src->size))
            return WVD_EROFS;
    }
    if (!memcmp(h + 48, zero, 16))
        return WVD_OK;
    if (rd_le16(h + 64))                /* log version */
        return WVD_EUNSUPP;
    memcpy(log.guid, h + 48, 16);
    log.size = rd_le32(h + 68);
    log.offset = rd_le64(h + 72);
    if (!log.size)
        return WVD_OK;
    if (log.size % MIB || log.offset % MIB || log.offset < MIB || !in_range(log.offset, log.size, img->src->size))
        return WVD_ECORRUPT;
    if (log.size > MAX_LOG_SIZE)
        return WVD_EUNSUPP;
    return log_replay(img, &log, buf);
}

static int load_regions(wvd_image *img, uint64_t table, uint8_t *buf, uint64_t *meta, uint32_t *meta_size)
{
    vhdx_state *s = img->priv;
    bool have_bat = false, have_meta = false;
    uint32_t count;
    int r = file_read(img, table, buf, TABLE_SIZE);

    if (r)
        return r;
    count = rd_le32(buf + 8);
    if (memcmp(buf, "regi", 4) || !WVD_SUM_OK(crc_blanked(buf, TABLE_SIZE) == rd_le32(buf + 4)) || count > 2047)
        return WVD_ECORRUPT;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = buf + 16 + i * 32;
        uint64_t offset = rd_le64(e + 16);
        uint32_t size = rd_le32(e + 24);

        if (offset < MIB || offset % MIB || !size || size % MIB || !in_range(offset, size, s->file_size))
            return WVD_ECORRUPT;
        s->regions_end = WVD_MAX(s->regions_end, offset + size);
        if (!memcmp(e, guid_bat, 16)) {
            if (have_bat)
                return WVD_ECORRUPT;
            have_bat = true;
            s->bat_offset = offset;
            s->bat_size = size;
        } else if (!memcmp(e, guid_metadata, 16)) {
            if (have_meta)
                return WVD_ECORRUPT;
            have_meta = true;
            *meta = offset;
            *meta_size = size;
        } else if (rd_le32(e + 28) & 1) {
            return WVD_EUNSUPP;         /* a region we would have to understand */
        }
    }
    return have_bat && have_meta ? WVD_OK : WVD_ECORRUPT;
}

static int hex_digit(uint16_t c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "{01234567-89ab-cdef-0123-456789abcdef}" in UTF-16 to a GUID as stored */
static bool parse_guid(const uint8_t *p, uint32_t units, uint8_t *guid)
{
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    uint32_t n = 0;

    for (uint32_t i = 0; i < units && n < 32; i++) {
        uint16_t c = rd_le16(p + i * 2);
        int d = hex_digit(c);

        if (d < 0) {
            if (c != '{' && c != '-')
                return false;
            continue;
        }
        guid[order[n / 2]] = (uint8_t)(n % 2 ? guid[order[n / 2]] | d : d << 4);
        n++;
    }
    return n == 32;
}

/* The parent locator: pairs of strings. */
static int load_parent(wvd_image *img, uint64_t at, uint32_t size)
{
    static const char *const keys[] = { "parent_linkage", "relative_path", "absolute_win32_path", "volume_path" };
    uint32_t count, best = WVD_ARRAY_SIZE(keys);
    bool linked = false;
    uint8_t *p;
    int r;

    if (size < 20 || size > TABLE_SIZE)
        return WVD_ECORRUPT;
    p = wvd_alloc(size);
    if (!p)
        return WVD_ENOMEM;
    r = file_read(img, at, p, size);
    count = rd_le16(p + 18);
    if (!r && count * 12 + 20 > size)
        r = WVD_ECORRUPT;
    for (uint32_t i = 0; !r && i < count; i++) {
        const uint8_t *e = p + 20 + i * 12;
        uint32_t key = rd_le32(e), value = rd_le32(e + 4), kl = rd_le16(e + 8), vl = rd_le16(e + 10), k;

        if (!in_range(key, kl, size) || !in_range(value, vl, size)) {
            r = WVD_ECORRUPT;
            break;
        }
        for (k = 0; k < WVD_ARRAY_SIZE(keys); k++) {
            uint32_t n = 0;

            while (n < kl / 2 && keys[k][n] && rd_le16(p + key + n * 2) == (uint8_t)keys[k][n])
                n++;
            if (n == kl / 2 && !keys[k][n])
                break;
        }
        if (!k) {
            linked = parse_guid(p + value, vl / 2, img->parent_id);
        } else if (k < best) {
            r = wvd_set_parent_path(img, p + value, vl / 2, false, k == 1);
            if (r == WVD_ENOPARENT)
                r = WVD_OK;             /* another one may do */
            else if (!r)
                best = k;
        }
    }
    wvd_free(p);
    if (r)
        return r;
    memcpy(img->parent_format, "vhdx", 5);
    return linked && best < WVD_ARRAY_SIZE(keys) ? WVD_OK : WVD_ENOPARENT;
}

static int load_metadata(wvd_image *img, uint64_t meta, uint32_t meta_size, uint8_t *buf)
{
    static const struct { const uint8_t *guid; uint32_t size; } items[] = {
        { guid_file_params, 8 }, { guid_disk_size, 8 }, { guid_logical_sector, 4 },
        { guid_physical_sector, 4 }, { guid_disk_id, 16 },
    };
    uint8_t value[WVD_ARRAY_SIZE(items)][16];
    uint32_t have = 0, count, flags, locator = 0, locator_size = 0;
    int r = file_read(img, meta, buf, TABLE_SIZE);

    if (r)
        return r;
    count = rd_le16(buf + 10);
    if (memcmp(buf, "metadata", 8) || count > 2047)
        return WVD_ECORRUPT;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = buf + 32 + i * 32;
        uint32_t offset = rd_le32(e + 16), size = rd_le32(e + 20), k;

        for (k = 0; k < WVD_ARRAY_SIZE(items) && memcmp(e, items[k].guid, 16); k++)
            ;
        if (k == WVD_ARRAY_SIZE(items)) {
            if (!memcmp(e, guid_parent_locator, 16)) {
                if (locator || offset < TABLE_SIZE || !in_range(offset, size, meta_size))
                    return WVD_ECORRUPT;
                locator = offset;
                locator_size = size;
            } else if (rd_le32(e + 24) & 4) {
                return WVD_EUNSUPP;     /* an item we would have to understand */
            }
            continue;
        }
        if ((have & (1u << k)) || size < items[k].size || offset < TABLE_SIZE || !in_range(offset, size, meta_size))
            return WVD_ECORRUPT;
        have |= 1u << k;
        r = file_read(img, meta + offset, value[k], items[k].size);
        if (r)
            return r;
    }
    if ((have & 7) != 7)
        return WVD_ECORRUPT;
    img->block_size = rd_le32(value[0]);
    flags = rd_le32(value[0] + 4);
    img->size = rd_le64(value[1]);
    img->sector_size = rd_le32(value[2]);
    img->physical_sector_size = have & 8 ? rd_le32(value[3]) : img->sector_size;
    if (!is_pow2(img->block_size) || img->block_size < MIB || img->block_size > 256 * MIB ||
        img->size > MAX_DISK_SIZE || (img->sector_size != 512 && img->sector_size != 4096) ||
        (img->physical_sector_size != 512 && img->physical_sector_size != 4096))
        return WVD_ECORRUPT;
    img->fixed = flags & 1;             /* "leave blocks allocated" */
    if (!(flags & 2))
        return WVD_OK;
    ((vhdx_state *)img->priv)->differencing = true;
    return locator ? load_parent(img, meta + locator, locator_size) : WVD_ECORRUPT;
}

static uint8_t *find_dirty(vhdx_writer *w, uint64_t offset)
{
    for (uint32_t i = 0; w && i < w->dirties; i++)
        if (w->dirty_at[i] == offset)
            return w->dirty + (size_t)i * SECTOR;
    return NULL;
}

/* One sector */
static int bitmap_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    const uint8_t *newer = find_dirty(((vhdx_state *)img->priv)->w, offset);

    if (!newer)
        return file_read(img, offset, buf, len);
    memcpy(buf, newer, len);
    return WVD_OK;
}

static int bat_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    return file_read(img, ((vhdx_state *)img->priv)->bat_offset + offset, buf, len);
}

/*
 * Make a new header the current one: it goes over the older of the two, so one is always good. log_guid NULL:
 * the log is empty, the file is clean.
 */
static int put_header(wvd_image *img, const uint8_t *log_guid)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    uint8_t *h = w->header;
    int r = wvd_meta_flush(img);

    if (r)
        return r;
    wr_le64(h + 8, rd_le64(h + 8) + 1);
    if (log_guid)
        memcpy(h + 48, log_guid, 16);
    else
        memset(h + 48, 0, 16);
    wr_le32(h + 4, crc_blanked(h, HEADER_SIZE));
    r = wvd_meta_write(img, (uint64_t)(3 - w->slot) * TABLE_SIZE, h, HEADER_SIZE);
    if (!r)
        r = wvd_meta_flush(img);
    if (!r)
        w->slot = 3 - w->slot;
    return r;
}

/* Put the replayed log into the file, before anything else is written. */
static int apply_log(wvd_image *img, uint8_t *buf)
{
    vhdx_state *s = img->priv;
    int r = wvd_src_grow(img->src, s->file_size);

    if (r)
        return r;
    /* A patch is read together with all others, so it does not matter which of them wins. */
    for (uint32_t i = 0; !r && i < s->patch_count; i++) {
        const patch *p = &s->patches[i];

        if (!in_range(p->offset, p->length, s->file_size))
            return WVD_ECORRUPT;
        /* The log itself is needed until the end. */
        if (p->offset < s->w->log.offset + s->w->log.size && s->w->log.offset < p->offset + p->length)
            return WVD_ECORRUPT;
        for (uint64_t done = 0; !r && done < p->length;) {
            size_t n = (size_t)WVD_MIN(p->length - done, (uint64_t)TABLE_SIZE);

            r = file_read(img, p->offset + done, buf, n);
            if (!r)
                r = wvd_src_write(img->src, p->offset + done, buf, n);
            done += n;
        }
    }
    if (!r)
        r = put_header(img, NULL);
    if (r)
        return r;
    wvd_free(s->patches);
    s->patches = NULL;
    s->patch_count = 0;
    img->dirty = false;
    return WVD_OK;
}

static int release_ahead(wvd_image *img, uint32_t *released);
static int end_log(wvd_image *img);
static int cut_behind_end(wvd_image *img);

/* Behind what nothing of the file is used. */
static int used_end(wvd_image *img, uint64_t *used)
{
    vhdx_state *s = img->priv;
    const uint64_t blocks = (img->size - 1) / img->block_size + 1;
    uint64_t end = WVD_MAX(s->regions_end, s->w->log.offset + s->w->log.size);
    uint64_t count = s->differencing ? ((blocks - 1) / s->chunk_ratio + 1) * (s->chunk_ratio + 1ull) : blocks + (blocks - 1) / s->chunk_ratio;

    for (uint64_t i = 0; i < WVD_MIN(count, (uint64_t)s->bat_size / 8); i++) {
        const uint8_t *e;
        uint64_t data;
        int r = wvd_cache_get(&s->bat, i * 8, 8, &e);

        if (r)
            return r;
        data = rd_le64(e) & ~(uint64_t)(MIB - 1);
        if (data)
            end = WVD_MAX(end, data + (i % (s->chunk_ratio + 1ull) == s->chunk_ratio ? MIB : img->block_size));
    }
    *used = end;
    return WVD_OK;
}

/* A file that was made longer in advance, and not used up: new blocks go where the last one ends. */
static int find_end(wvd_image *img)
{
    vhdx_state *s = img->priv;
    uint64_t end = 0;
    int r = used_end(img, &end);

    if (!r && end <= img->src->size) {
        img->src->unused(img->src, end);
        s->file_size = img->src->size;
    }
    return r;
}

/*
 * After a session that did not end, blocks may have their places without ever having been written: the last ones of the
 * file, at most as many as one growth gives ahead. Those of them that hold zeros are given back.
 */
static int reclaim_ahead(wvd_image *img)
{
    vhdx_state *s = img->priv;
    const uint64_t blocks = (img->size - 1) / img->block_size + 1;
    uint64_t places[WVD_ARRAY_SIZE(s->w->ahead)];
    /* As many as can have been ahead at a time, and no more than four growths' worth of reading. */
    const uint32_t most = WVD_MIN((uint32_t)WVD_ARRAY_SIZE(places), 4 * ADD_AHEAD / img->block_size);
    uint32_t found = 0, released = 0;

    if (ADD_AHEAD / img->block_size < 2)
        return WVD_OK;
    for (uint64_t block = 0; block < blocks; block++) {
        const uint8_t *e;
        uint64_t entry, place;
        uint32_t at = 0;
        int r = wvd_cache_get(&s->bat, (block + block / s->chunk_ratio) * 8, 8, &e);

        if (r)
            return r;
        entry = rd_le64(e);
        place = entry & ~(uint64_t)(MIB - 1);
        if ((entry & 7) != BLOCK_FULLY_PRESENT || (found == most && place <= places[0]))
            continue;
        /* the last `most` of the file, in the order of their places */
        if (found == most) {
            found--;
            memmove(places, places + 1, found * sizeof(*places));
            memmove(s->w->ahead, s->w->ahead + 1, found * sizeof(*s->w->ahead));
        }
        while (at < found && places[at] < place)
            at++;
        memmove(places + at + 1, places + at, (found - at) * sizeof(*places));
        memmove(s->w->ahead + at + 1, s->w->ahead + at, (found - at) * sizeof(*s->w->ahead));
        places[at] = place;
        s->w->ahead[at] = block;
        found++;
    }
    s->w->aheads = found;
    int r = release_ahead(img, &released);

    if (!r && released)
        r = cut_behind_end(img);
    return r;
}

static int vhdx_open(wvd_image *img)
{
    uint64_t meta = 0, blocks;
    uint32_t meta_size = 0;
    vhdx_state *s;
    uint8_t *buf;
    int r;

    if (!vhdx_probe(img->src))
        return WVD_ENOFMT;
    s = img->priv = wvd_alloc(sizeof(*s));
    buf = wvd_alloc(TABLE_SIZE);
    if (!s || !buf) {
        wvd_free(buf);
        return WVD_ENOMEM;
    }
    s->file_size = img->src->size;
    if (img->writable) {
        s->w = wvd_alloc(sizeof(*s->w));
        if (!s->w) {
            wvd_free(buf);
            return WVD_ENOMEM;
        }
    }
    r = load_header(img, buf);
    if (!r) {
        r = load_regions(img, 3 * TABLE_SIZE, buf, &meta, &meta_size);
        if (r == WVD_ECORRUPT)          /* the second copy */
            r = load_regions(img, 4 * TABLE_SIZE, buf, &meta, &meta_size);
    }
    if (!r)
        r = load_metadata(img, meta, meta_size, buf);
    const bool unended = !r && s->w && img->dirty;      /* apply_log clears it */

    if (!r && s->w && (img->dirty || s->patch_count))
        r = apply_log(img, buf);
    wvd_free(buf);
    if (r)
        return r;
    if (!img->size)
        return WVD_ECORRUPT;
    s->chunk_ratio = (uint32_t)(((uint64_t)img->sector_size << 23) / img->block_size);
    blocks = (img->size - 1) / img->block_size + 1;
    if (blocks + (blocks - 1) / s->chunk_ratio + s->differencing > s->bat_size / 8)
        return WVD_ECORRUPT;
    if (s->w) {
        s->w->room = s->differencing ? MAX_DIRTY : 1;
        s->w->next = UINT64_MAX;
        s->w->entry = wvd_alloc((s->w->room + 1) * (size_t)SECTOR);
        if (!s->w->entry || (s->differencing && !(s->w->dirty = wvd_alloc((size_t)MAX_DIRTY * SECTOR))))
            return WVD_ENOMEM;
    }
    if (s->differencing) {
        r = wvd_cache_init(&s->bitmap, img, SECTOR, bitmap_read);
        if (r)
            return r;
    }
    r = wvd_cache_init(&s->bat, img, BAT_CACHE_UNIT, bat_read);
    if (!r && unended && !s->differencing && !img->fixed)
        r = reclaim_ahead(img);
    return !r && s->w && img->src->resize && img->src->unused ? find_end(img) : r;
}

/* The place in the file of the bitmap for the sectors of the chunk that holds offset; 0: it has none. */
static int find_bitmap(wvd_image *img, uint64_t offset, uint64_t *bitmap)
{
    vhdx_state *s = img->priv;
    uint64_t chunk = offset / img->block_size / s->chunk_ratio, entry;
    const uint8_t *e;
    int r = wvd_cache_get(&s->bat, ((chunk + 1) * (s->chunk_ratio + 1ull) - 1) * 8, 8, &e);

    if (r)
        return r;
    entry = rd_le64(e);
    *bitmap = (entry & 7) == BLOCK_FULLY_PRESENT ? entry & ~(uint64_t)(MIB - 1) : 0;
    return *bitmap && !in_range(*bitmap, MIB, s->file_size) ? WVD_ECORRUPT : WVD_OK;
}

/* Which sectors at offset, up to the length in m, are here, and which are the parent's: a run of one kind. */
static int map_partial(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    vhdx_state *s = img->priv;
    uint32_t in = (uint32_t)(offset % img->sector_size), n = 0;
    uint64_t sector = offset / img->sector_size & ((8ull << 20) - 1), want = (in + m->length - 1) / img->sector_size + 1;
    uint64_t bitmap;
    bool here = false;
    int r = find_bitmap(img, offset, &bitmap);

    if (r)
        return r;
    if (!bitmap)
        return WVD_ECORRUPT;
    do {
        const uint8_t *e;
        bool bit;

        r = wvd_cache_get(&s->bitmap, bitmap + (sector + n) / 8, 1, &e);
        if (r)
            return r;
        bit = *e >> (sector + n) % 8 & 1;
        if (n && bit != here)
            break;
        here = bit;
    } while (++n < want);
    m->length = WVD_MIN(m->length, (uint64_t)n * img->sector_size - in);
    if (!here)
        m->type = WVD_MAP_NONE;
    return WVD_OK;
}

static int vhdx_map(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    vhdx_state *s = img->priv;
    uint64_t block = offset / img->block_size, entry, data;
    uint32_t in = (uint32_t)(offset & (img->block_size - 1));
    const uint8_t *e;
    bool partial = false;
    int r;

    m->length = WVD_MIN(m->length, (uint64_t)img->block_size - in);
    r = wvd_cache_get(&s->bat, (block + block / s->chunk_ratio) * 8, 8, &e);
    if (r)
        return r;
    entry = rd_le64(e);
    switch (entry & 7) {
    case BLOCK_NOT_PRESENT:
        m->type = s->differencing ? WVD_MAP_NONE : WVD_MAP_ZERO;
        return WVD_OK;
    case BLOCK_UNDEFINED:
    case BLOCK_ZERO:
    case BLOCK_UNMAPPED:
    case BLOCK_UNMAPPED_V095:
        m->type = WVD_MAP_ZERO;
        return WVD_OK;
    case BLOCK_FULLY_PRESENT:
        break;
    default:                            /* partially present */
        if (!s->differencing)
            return WVD_ECORRUPT;
        partial = true;
    }
    data = entry & ~(uint64_t)(MIB - 1);
    if (data < MIB || !in_range(data, img->block_size, s->file_size))
        return WVD_ECORRUPT;
    m->type = WVD_MAP_DATA;
    m->offset = data + in;
    if (partial) {
        r = map_partial(img, offset, m);
        if (r || m->type == WVD_MAP_NONE)
            return r;
    }
    for (uint32_t i = 0; i < s->patch_count; i++) {
        const patch *p = &s->patches[i];

        if (p->offset < m->offset + m->length && m->offset < p->offset + p->length)
            m->type = WVD_MAP_INDIRECT;
    }
    return WVD_OK;
}

static int vhdx_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    wvd_map_result m = { .length = len };
    int r = vhdx_map(img, offset, &m);

    if (r)
        return r;
    return m.length == len && m.type != WVD_MAP_ZERO ? file_read(img, m.offset, buf, len) : WVD_EINVAL;
}

/* The first write: a new file write GUID and data write GUID. By the latter a child sees that its parent has changed. */
static int mark_changed(wvd_image *img)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    int r;

    if (w->marked)
        return WVD_OK;
    wvd_random(w->header + 16, 32);
    r = put_header(img, NULL);
    if (r)
        return r;
    memcpy(img->id, w->header + 32, 16);        /* a child made from here on names this one */
    w->marked = true;
    return WVD_OK;
}

/* The metadata is about to change: a new GUID starts an empty log. */
static int begin_writing(wvd_image *img)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    int r;

    if (w->begun)
        return WVD_OK;
    r = mark_changed(img);
    if (r)
        return r;
    wvd_random(w->log.guid, 16);
    w->log_at = 0;
    w->log_seq = 1;
    r = put_header(img, w->log.guid);
    if (!r)
        w->begun = true;
    return r;
}

/* The log goes round. */
static int log_write(wvd_image *img, uint32_t at, const uint8_t *data, uint32_t len)
{
    const vhdx_log *log = &((vhdx_state *)img->priv)->w->log;
    uint32_t n = WVD_MIN(len, log->size - at);
    int r = wvd_meta_write(img, log->offset + at, data, n);

    return r || n == len ? r : wvd_meta_write(img, log->offset, data + n, len - n);
}

/* Replace count sectors of the file, all of them or none. What was written before is on the disk first. */
static int log_commit(wvd_image *img, const uint64_t *offsets, const uint8_t *sectors, uint32_t count)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    uint32_t length = (count + 1) * SECTOR;
    uint8_t *e = w->entry;
    int r = wvd_meta_flush(img);        /* also the change before this one: it leaves the log now */

    if (r)
        return r;
    memset(e, 0, SECTOR);
    memcpy(e, "loge", 4);
    wr_le32(e + 8, length);
    wr_le32(e + 12, w->log_at);
    wr_le64(e + 16, w->log_seq);
    wr_le32(e + 24, count);
    memcpy(e + 32, w->log.guid, 16);
    wr_le64(e + 48, img->src->size);
    wr_le64(e + 56, img->src->size);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *d = e + 64 + i * LOG_DESC_SIZE, *data = e + (i + 1) * (size_t)SECTOR;
        const uint8_t *from = sectors + (size_t)i * SECTOR;

        memcpy(d, "desc", 4);
        memcpy(d + 4, from + SECTOR - 4, 4);
        memcpy(d + 8, from, 8);
        wr_le64(d + 16, offsets[i]);
        wr_le64(d + 24, w->log_seq);
        memcpy(data, from, SECTOR);
        memcpy(data, "data", 4);
        wr_le32(data + 4, (uint32_t)(w->log_seq >> 32));
        wr_le32(data + SECTOR - 4, (uint32_t)w->log_seq);
    }
    wr_le32(e + 4, crc_blanked(e, length));
    r = log_write(img, w->log_at, e, length);
    if (!r)
        r = wvd_meta_flush(img);
    for (uint32_t i = 0; !r && i < count; i++)
        r = wvd_meta_write(img, offsets[i], sectors + (size_t)i * SECTOR, SECTOR);
    if (r)
        return r;
    w->log_at = (w->log_at + length) % w->log.size;
    w->log_seq++;
    return WVD_OK;
}

static int write_bitmaps(wvd_image *img)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    int r = w->dirties ? log_commit(img, w->dirty_at, w->dirty, w->dirties) : WVD_OK;

    if (!r)
        w->dirties = 0;
    return r;
}

static int vhdx_flush(wvd_image *img)
{
    return ((vhdx_state *)img->priv)->w ? write_bitmaps(img) : WVD_OK;
}

static void vhdx_close(wvd_image *img)
{
    vhdx_state *s = img->priv;

    if (s) {
        uint32_t released = 0;

        /* What fails here leaves blocks with their places, or the log to be replayed. */
        if (s->w && s->w->begun && !img->failed)
            (void)release_ahead(img, &released);
        if (s->w && s->w->begun && !img->failed)
            (void)end_log(img);
        if (released && !img->failed)
            (void)cut_behind_end(img);
        wvd_cache_free(&s->bat);
        wvd_cache_free(&s->bitmap);
        wvd_free(s->patches);
        if (s->w) {
            wvd_free(s->w->entry);
            wvd_free(s->w->dirty);
        }
        wvd_free(s->w);
    }
    wvd_free(s);
}

/*
 * New places at the end of the file, of size bytes each, for *count entries in the BAT from number on, which are in one
 * sector of it: one entry of the log has them all. All of them or none. If growing for more than one runs out of space
 * before any metadata of this call is touched, try one alone and report how many got places.
 */
static int add_block(wvd_image *img, uint64_t number, uint32_t *count, uint32_t size, uint32_t state)
{
    vhdx_state *s = img->priv;
    uint64_t at, entry = number * 8, base = entry & ~(uint64_t)(SECTOR - 1);
    uint32_t n = *count;
    int r = begin_writing(img);

    if (r)
        return r;
    at = (img->src->size + MIB - 1) & ~(uint64_t)(MIB - 1);
    r = wvd_src_grow(img->src, at + (uint64_t)n * size);
    if (r == WVD_ENOSPC && n > 1 && !img->failed) {
        n = 1;
        at = (img->src->size + MIB - 1) & ~(uint64_t)(MIB - 1);
        r = wvd_src_grow(img->src, at + (uint64_t)n * size);
    }
    s->file_size = img->src->size;
    if (r)
        return r;
    r = file_read(img, s->bat_offset + base, s->w->sector, SECTOR);
    if (r)
        return r;
    for (uint32_t i = 0; i < n; i++)
        wr_le64(s->w->sector + (entry - base) + i * 8, (at + (uint64_t)i * size) | state);
    base += s->bat_offset;
    r = log_commit(img, &base, s->w->sector, 1);
    base -= s->bat_offset;
    if (!r) {
        wvd_cache_update(&s->bat, base, s->w->sector, SECTOR);
        *count = n;
    }
    return r;
}

/*
 * A payload block that has none yet. Where the one before it was the last to get one, the image is being written from
 * the front to the end, and the ones that follow get theirs with it: a log entry and two flushes for all of them, not for
 * each. They read as zeros, as before. Never more than the run has had so far: two neighbours written somewhere give no
 * sixteen. And no more than can be remembered, to be given back. A differencing image reads its parent where there is no
 * block, so not there.
 */
static int add_payload(wvd_image *img, uint64_t block)
{
    vhdx_state *s = img->priv;
    const uint64_t number = block + block / s->chunk_ratio;
    const uint64_t blocks = (img->size - 1) / img->block_size + 1;
    uint32_t count = 1;
    int r = WVD_OK;

    if (block != s->w->next)
        s->w->run = 0;
    if (!s->differencing && !img->fixed) {
        const uint32_t room = (uint32_t)WVD_ARRAY_SIZE(s->w->ahead) - s->w->aheads + 1;
        const uint32_t most = WVD_MIN(WVD_MIN(ADD_AHEAD / img->block_size, s->w->run), room);

        while (!r && count < most && block + count < blocks) {
            const uint64_t after = block + count, at = after + after / s->chunk_ratio;
            const uint8_t *e;

            if (at != number + count || at * 8 / SECTOR != number * 8 / SECTOR)
                break;                          /* a bitmap entry in between, or the next sector */
            r = wvd_cache_get(&s->bat, at * 8, 8, &e);
            if (!r && (rd_le64(e) & 7) > 3)
                break;                          /* it has a place: states 0 to 3 have none and read as zeros, or anything */
            count += !r;
        }
    }
    if (!r)
        r = add_block(img, number, &count, img->block_size, BLOCK_FULLY_PRESENT);
    if (!r) {
        s->w->next = block + count;
        s->w->run += count;
    }
    for (uint32_t i = 1; !r && i < count; i++)
        s->w->ahead[s->w->aheads++] = block + i;
    return r;
}

/* [offset, offset + length) is about to be written: its blocks are not candidates for being given back any more. */
static void note_written(wvd_image *img, uint64_t offset, uint64_t length)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    const uint64_t first = offset / img->block_size, last = (offset + length - 1) / img->block_size;
    uint32_t kept = 0;

    for (uint32_t i = 0; i < w->aheads; i++)
        if (w->ahead[i] < first || w->ahead[i] > last)
            w->ahead[kept++] = w->ahead[i];
    w->aheads = kept;
}

/* Set or clear the bits of count sectors from the one at offset on, which are in one block. On the disk with the next flush */
static int mark_sectors(wvd_image *img, uint64_t bitmap, uint64_t offset, uint64_t count, bool set)
{
    vhdx_state *s = img->priv;
    uint64_t first = offset / img->sector_size & ((8ull << 20) - 1), end = first + count;

    for (uint64_t at = first / 8 & ~(uint64_t)(SECTOR - 1); at * 8 < end; at += SECTOR) {
        vhdx_writer *w = s->w;
        bool change = false;
        const uint8_t *e;
        uint8_t *own;
        int r = wvd_cache_get(&s->bitmap, bitmap + at, SECTOR, &e);

        if (r)
            return r;
        for (uint64_t i = WVD_MAX(first, at * 8); !change && i < WVD_MIN(end, (at + SECTOR) * 8); i++)
            change = !(e[i / 8 - at] & 1 << i % 8) == set;
        if (!change)
            continue;
        own = find_dirty(w, bitmap + at);
        if (!own) {
            if (w->dirties == MAX_DIRTY) {
                r = write_bitmaps(img);
                if (r)
                    return r;
            }
            own = w->dirty + (size_t)w->dirties * SECTOR;
            memcpy(own, e, SECTOR);
            w->dirty_at[w->dirties++] = bitmap + at;
        }
        for (uint64_t i = WVD_MAX(first, at * 8); i < WVD_MIN(end, (at + SECTOR) * 8); i++) {
            uint8_t *b = &own[i / 8 - at], bit = (uint8_t)(1 << i % 8);

            *b = (uint8_t)(set ? *b | bit : *b & ~bit);
        }
        wvd_cache_update(&s->bitmap, bitmap + at, own, SECTOR);
    }
    return WVD_OK;
}

/* Sectors of one block which are the parent's so far, or a mixture. */
static int write_difference(wvd_image *img, uint64_t offset, const void *buf, size_t *len)
{
    vhdx_state *s = img->priv;
    uint64_t block = offset / img->block_size, number = block + block / s->chunk_ratio, bitmap = 0, entry;
    uint32_t in = (uint32_t)(offset & (img->block_size - 1));
    const uint8_t *e = NULL;
    int r = begin_writing(img);

    if (!r)
        r = find_bitmap(img, offset, &bitmap);
    if (!r && !bitmap) {
        uint32_t one = 1;

        r = add_block(img, (block / s->chunk_ratio + 1) * (s->chunk_ratio + 1ull) - 1, &one, MIB, BLOCK_FULLY_PRESENT);
        if (!r)
            r = find_bitmap(img, offset, &bitmap);
    }
    if (!r)
        r = wvd_cache_get(&s->bat, number * 8, 8, &e);
    if (r)
        return r;
    if ((rd_le64(e) & 7) != BLOCK_PARTIALLY_PRESENT) {
        /* The bits mean nothing until the block is partially present, so they may be anything now. */
        r = mark_sectors(img, bitmap, offset - in, img->block_size / img->sector_size, false);
        if (!r)
            r = write_bitmaps(img);     /* before the block gets its state */
        if (!r) {
            uint32_t one = 1;

            r = add_block(img, number, &one, img->block_size, BLOCK_PARTIALLY_PRESENT);
        }
        if (!r)
            r = wvd_cache_get(&s->bat, number * 8, 8, &e);
        if (r)
            return r;
    }
    entry = rd_le64(e) & ~(uint64_t)(MIB - 1);
    if (entry < MIB || !in_range(entry, img->block_size, s->file_size))
        return WVD_ECORRUPT;
    *len = (size_t)WVD_MIN((uint64_t)*len, (uint64_t)img->block_size - in);
    r = wvd_src_write(img->src, entry + in, buf, *len);
    return r ? r : mark_sectors(img, bitmap, offset, *len / img->sector_size, true);
}

static int vhdx_write(wvd_image *img, uint64_t offset, const void *buf, size_t *len)
{
    wvd_map_result m = { .length = *len };
    int r = mark_changed(img);

    if (!r)
        r = vhdx_map(img, offset, &m);
    if (!r && m.type != WVD_MAP_DATA && !img->src->resize)
        r = WVD_ENOSPC;
    if (!r && m.type == WVD_MAP_NONE)
        return write_difference(img, offset, buf, len);
    if (!r && m.type == WVD_MAP_ZERO) {
        r = add_payload(img, offset / img->block_size);
        if (!r)
            r = vhdx_map(img, offset, &m);
    }
    if (r)
        return r;
    if (m.type != WVD_MAP_DATA)
        return WVD_ECORRUPT;
    *len = (size_t)m.length;
    note_written(img, offset, *len);
    return wvd_src_write(img->src, m.offset, buf, *len);
}

static int vhdx_in_place(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    int r = vhdx_map(img, offset, m);

    /* The first write changes the headers. */
    if (!r && !((vhdx_state *)img->priv)->w->marked)
        m->type = WVD_MAP_INDIRECT;
    if (!r && m->type == WVD_MAP_DATA && m->length)
        note_written(img, offset, m->length);
    return r;
}

/* ---- for compact.c; an item is an entry of the BAT ---- */

static uint64_t vhdx_item_of(wvd_image *img, uint64_t block) { return block + block / ((vhdx_state *)img->priv)->chunk_ratio; }

static uint64_t vhdx_item_count(wvd_image *img)
{
    vhdx_state *s = img->priv;
    uint64_t blocks = (img->size - 1) / img->block_size + 1;
    uint64_t n = s->differencing ? ((blocks - 1) / s->chunk_ratio + 1) * (s->chunk_ratio + 1ull) : blocks + (blocks - 1) / s->chunk_ratio;

    return WVD_MIN(n, (uint64_t)s->bat_size / 8);
}

static bool is_bitmap(const vhdx_state *s, uint64_t index) { return index % (s->chunk_ratio + 1ull) == s->chunk_ratio; }

static int vhdx_item(wvd_image *img, uint64_t index, uint64_t *pos, uint32_t *size)
{
    vhdx_state *s = img->priv;
    const uint8_t *e;
    uint64_t entry;
    int r = wvd_cache_get(&s->bat, index * 8, 8, &e);

    if (r)
        return r;
    entry = rd_le64(e);
    *size = is_bitmap(s, index) ? MIB : img->block_size;
    *pos = (entry & 7) >= BLOCK_FULLY_PRESENT ? entry & ~(uint64_t)(MIB - 1) : 0;
    return *pos && !in_range(*pos, *size, s->file_size) ? WVD_ECORRUPT : WVD_OK;
}

static int vhdx_has_block(wvd_image *img, uint64_t block, bool *there)
{
    uint64_t pos;
    uint32_t size;
    int r = vhdx_item(img, vhdx_item_of(img, block), &pos, &size);

    *there = !r && pos;
    return r;
}

static int vhdx_set_items(wvd_image *img, const uint64_t *index, const uint64_t *pos, uint32_t count)
{
    vhdx_state *s = img->priv;
    int r = begin_writing(img);

    if (!r)
        r = write_bitmaps(img);         /* by their old places */
    for (uint32_t i = 0; !r && i < count;) {
        uint64_t base = index[i] * 8 & ~(uint64_t)(SECTOR - 1), at = s->bat_offset + base;

        r = file_read(img, at, s->w->sector, SECTOR);
        for (; !r && i < count && (index[i] * 8 & ~(uint64_t)(SECTOR - 1)) == base; i++) {
            uint8_t *e = s->w->sector + (index[i] * 8 - base);

            /* Without a block, a differencing image would show what its parent has there. */
            wr_le64(e, pos ? pos[i] | (rd_le64(e) & 7) : s->differencing ? BLOCK_ZERO : BLOCK_NOT_PRESENT);
        }
        if (!r)
            r = log_commit(img, &at, s->w->sector, 1);
        if (!r)
            wvd_cache_update(&s->bat, base, s->w->sector, SECTOR);
    }
    if (s->differencing)                /* it goes by places */
        memset(s->bitmap.slot, 0, sizeof(s->bitmap.slot));
    return r;
}

static uint64_t vhdx_item_floor(wvd_image *img)
{
    vhdx_state *s = img->priv;

    return WVD_MAX(s->regions_end, s->w->log.offset + s->w->log.size);
}

static uint64_t vhdx_item_place(wvd_image *img, uint64_t from, uint32_t size)
{
    (void)img, (void)size;
    return (from + MIB - 1) & ~(uint64_t)(MIB - 1);
}

static bool all_zeros(wvd_image *img, uint64_t at, uint32_t length, uint8_t *buf, int *r)
{
    for (uint32_t done = 0; done < length; done += SECTOR * 16) {
        *r = wvd_src_read(img->src, at + done, buf, SECTOR * 16);
        if (*r)
            return false;
        for (uint32_t i = 0; i < SECTOR * 16; i++)
            if (buf[i])
                return false;
    }
    return true;
}

/*
 * Blocks that got their places ahead and were never written give them up: without a block, a dynamic image reads zeros
 * too, so only one that holds zeros goes. Not while the image is being made smaller, which has a list of its own.
 */
static int release_ahead(wvd_image *img, uint32_t *released)
{
    vhdx_state *s = img->priv;
    vhdx_writer *w = s->w;
    uint64_t index[WVD_ARRAY_SIZE(w->ahead)];
    uint8_t *buf;
    uint32_t n = 0;
    int r = WVD_OK;

    *released = 0;
    if (!w->aheads || s->differencing || img->fixed || img->failed || wvd_compacting(img))
        return WVD_OK;
    buf = wvd_alloc(SECTOR * 16);
    if (!buf)
        return WVD_OK;                  /* it only stays as large as it is */
    for (uint32_t i = 0; !r && i < w->aheads; i++) {
        const uint64_t item = vhdx_item_of(img, w->ahead[i]);
        uint64_t pos = 0;
        uint32_t size = 0;

        r = vhdx_item(img, item, &pos, &size);
        if (!r && pos && all_zeros(img, pos, size, buf, &r))
            index[n++] = item;
    }
    wvd_free(buf);
    w->aheads = 0;
    w->next = UINT64_MAX;
    if (!r && n)
        r = vhdx_set_items(img, index, NULL, n);
    if (!r)
        *released = n;
    return r;
}

/* An empty log, and headers that say so. */
static int end_log(wvd_image *img)
{
    vhdx_writer *w = ((vhdx_state *)img->priv)->w;
    int r = WVD_OK;

    if (!w || !w->begun)
        return WVD_OK;
    r = write_bitmaps(img);
    if (!r)
        r = put_header(img, NULL);
    if (!r)
        w->begun = false;
    return r;
}

/*
 * What was given back at the end of the file leaves it, once the log is empty: one that is replayed names a size of the
 * file that it has to have. Metadata failures or a lost mapping are reported; an optional shrink that only failed to save
 * space while the source remains usable leaves the file longer than it has to be.
 */
static int cut_behind_end(wvd_image *img)
{
    vhdx_state *s = img->priv;
    uint64_t end = 0;
    int r = end_log(img);

    if (r || !img->src->shrink)
        return r;
    r = used_end(img, &end);
    if (r || end >= img->src->size)
        return r;
    r = wvd_meta_flush(img);
    if (r)
        return r;
    r = wvd_src_shrink(img->src, end);
    s->file_size = img->src->size;
    if (!r)
        return s->file_size < end ? wvd_unsure(img, WVD_ECORRUPT) : WVD_OK;
    /*
     * Only known no-op optional refusals (EUNSUPP/EROFS) with size still covering end may succeed,
     * after a flush confirms the source has not lost its mapping. Any real shrink error (EIO/ECORRUPT/etc.)
     * or an unexpected size shorter than end is latched and propagated directly.
     */
    if ((r == WVD_EUNSUPP || r == WVD_EROFS) && s->file_size >= end)
        return wvd_meta_flush(img);
    return wvd_unsure(img, r);
}

/* An empty log, and headers that say so */
static int vhdx_settle(wvd_image *img)
{
    uint32_t released = 0;
    int r = release_ahead(img, &released);

    if (!r)
        r = end_log(img);
    if (!r && released)
        r = cut_behind_end(img);
    return r;
}

/* What is in the log names a size of the file that it has to have: empty the log first. */
static int vhdx_cut(wvd_image *img, uint64_t end)
{
    vhdx_state *s = img->priv;
    int r = vhdx_settle(img);

    if (!r)
        r = wvd_meta_flush(img);
    if (!r)
        r = wvd_src_shrink(img->src, end);
    s->file_size = img->src->size;
    return r;
}

const wvd_format wvd_format_vhdx = {
    .name = "vhdx",
    .probe = vhdx_probe,
    .open = vhdx_open,
    .close = vhdx_close,
    .map = vhdx_map,
    .in_place = vhdx_in_place,
    .read = vhdx_read,
    .write = vhdx_write,
    .flush = vhdx_flush,
    .settle = vhdx_settle,
    .has_block = vhdx_has_block,
    .item_of = vhdx_item_of,
    .item_count = vhdx_item_count,
    .item = vhdx_item,
    .set_items = vhdx_set_items,
    .item_floor = vhdx_item_floor,
    .item_place = vhdx_item_place,
    .cut = vhdx_cut,
};

static void put_guid(uint8_t *at, const uint8_t *guid) { memcpy(at, guid, 16); }

/* ASCII to UTF-16, with a NUL that is not counted; the bytes */
static uint32_t put_ascii(uint8_t *at, const char *text)
{
    uint32_t n = 0;

    for (; text[n]; n++) {
        at[n * 2] = (uint8_t)text[n];
        at[n * 2 + 1] = 0;
    }
    return n * 2;
}

/* The parent locator, in buf; its length, 0: path is not valid or too long */
static uint32_t make_locator(const wvd_image *parent, const char *path, uint8_t *buf)
{
    static const uint8_t type[16] = { 0xb7,0xef,0x4a,0xb0,0x9e,0xd1,0x81,0x4a,0xb7,0x89,0x25,0xb8,0xe9,0x44,0x59,0x13 };
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    static const char digits[] = "0123456789abcdef";
    char text[39] = "{";
    uint16_t units[1024];
    uint32_t n, at = 20 + 2 * 12, end;

    for (uint32_t i = 0, k = 1; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            text[k++] = '-';
        text[k++] = digits[parent->id[order[i]] >> 4];
        text[k++] = digits[parent->id[order[i]] & 15];
    }
    text[37] = '}';
    n = wvd_fs_utf16(path, strlen(path), units, WVD_ARRAY_SIZE(units));
    if (!n)
        return 0;
    put_guid(buf, type);
    buf[18] = 2;
    for (uint32_t i = 0; i < 2; i++) {
        uint8_t *e = buf + 20 + i * 12;

        wr_le32(e, at);
        end = at + put_ascii(buf + at, i ? "relative_path" : "parent_linkage");
        wr_le32(e + 4, end);
        e[8] = (uint8_t)(end - at);
        at = end;
        if (!i) {
            end = at + put_ascii(buf + at, text);
        } else {
            const bool dot = !(path[0] == '.' && path[1] == '.');

            if (dot)
                end = at + put_ascii(buf + at, ".\\");
            for (uint32_t k = 0; k < n; k++, end += 2) {
                uint16_t u = units[k] == '/' ? '\\' : units[k];

                buf[end] = (uint8_t)u;
                buf[end + 1] = (uint8_t)(u >> 8);
            }
        }
        e[10] = (uint8_t)(end - at);
        e[11] = (uint8_t)((end - at) >> 8);
        at = end;
    }
    return at;
}

int wvd_vhdx_create(wvd_source *src, uint64_t size, uint32_t sector_size, const wvd_image *parent, const char *path, uint8_t *buf)
{
    static const struct { const uint8_t *guid; uint32_t size, flags; } items[] = {
        { guid_file_params, 8, 4 }, { guid_disk_size, 8, 6 }, { guid_disk_id, 16, 6 },
        { guid_logical_sector, 4, 6 }, { guid_physical_sector, 4, 6 }, { guid_parent_locator, 0, 4 },
    };
    const uint32_t count = WVD_ARRAY_SIZE(items) - !parent;
    /*
     * Not the usual 32 MiB: a block can be given back only when nothing in it is needed, and Windows puts small files everywhere.
     * After deleting 1.7 of 1.9 GiB, with blocks of 8 MiB 1 GiB stayed in use, with 2 MiB 0.4.
     */
    const uint32_t block = 2 * MIB, ratio = (uint32_t)(((uint64_t)sector_size << 23) / block);
    uint64_t blocks = (size - 1) / block + 1;
    uint64_t entries = parent ? ((blocks - 1) / ratio + 1) * (ratio + 1ull) : blocks + (blocks - 1) / ratio;
    uint64_t bat = (entries * 8 + MIB - 1) & ~(uint64_t)(MIB - 1);
    uint32_t at = TABLE_SIZE, locator = 0;
    int r;

    if (size > MAX_DISK_SIZE)
        return WVD_EUNSUPP;
    r = wvd_src_grow(src, 3 * MIB + bat);       /* zeros: the log, and no blocks in the BAT */
    /* metadata */
    if (parent) {
        locator = make_locator(parent, path, buf);
        if (!r)
            r = locator ? wvd_src_write(src, 2 * MIB + 2 * TABLE_SIZE, buf, locator) : WVD_EINVAL;
        memset(buf, 0, TABLE_SIZE);
    }
    memcpy(buf, "metadata", 8);
    buf[10] = (uint8_t)count;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *e = buf + 32 + i * 32, value[16] = { 0 };

        put_guid(e, items[i].guid);
        wr_le32(e + 16, at);
        wr_le32(e + 20, items[i].size);
        wr_le32(e + 24, items[i].flags);
        switch (i) {
        case 0: wr_le32(value, block), value[4] = parent ? 2 : 0; break;
        case 1: wr_le64(value, size); break;
        case 2: wvd_random(value, 16); break;
        case 3: wr_le32(value, sector_size); break;
        case 4: wr_le32(value, 4096); break;
        default:                        /* the locator is there already */
            wr_le32(e + 16, 2 * TABLE_SIZE);
            wr_le32(e + 20, locator);
            continue;
        }
        if (!r)
            r = wvd_src_write(src, 2 * MIB + at, value, items[i].size);
        at += items[i].size;
    }
    if (!r)
        r = wvd_src_write(src, 2 * MIB, buf, SECTOR);
    /* regions */
    memset(buf, 0, TABLE_SIZE);
    memcpy(buf, "regi", 4);
    wr_le32(buf + 8, 2);
    put_guid(buf + 16, guid_bat);
    wr_le64(buf + 32, 3 * MIB);
    wr_le32(buf + 40, (uint32_t)bat);
    wr_le32(buf + 44, 1);
    put_guid(buf + 48, guid_metadata);
    wr_le64(buf + 64, 2 * MIB);
    wr_le32(buf + 72, MIB);
    wr_le32(buf + 76, 1);
    wr_le32(buf + 4, crc_blanked(buf, TABLE_SIZE));
    for (uint32_t i = 3; !r && i <= 4; i++)
        r = wvd_src_write(src, i * TABLE_SIZE, buf, TABLE_SIZE);
    /* headers */
    memset(buf, 0, TABLE_SIZE);
    memcpy(buf, "head", 4);
    wvd_random(buf + 16, 32);
    buf[66] = 1;
    wr_le32(buf + 68, MIB);
    wr_le64(buf + 72, MIB);
    for (uint32_t i = 1; !r && i <= 2; i++) {
        wr_le64(buf + 8, i);
        wr_le32(buf + 4, crc_blanked(buf, HEADER_SIZE));
        r = wvd_src_write(src, i * TABLE_SIZE, buf, HEADER_SIZE);
    }
    memset(buf, 0, HEADER_SIZE);
    memcpy(buf, "vhdxfile", 8);
    for (uint32_t i = 0; i < 9; i++)
        buf[8 + i * 2] = (uint8_t)"winvdisks"[i];
    return r ? r : wvd_src_write(src, 0, buf, HEADER_SIZE);
}
