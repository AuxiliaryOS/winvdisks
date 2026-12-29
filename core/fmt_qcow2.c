/* SPDX-License-Identifier: GPL-2.0-or-later AND MIT */
/*
 * qcow2 images, versions 2 and 3: backing files, zlib and zstd compressed clusters.
 *
 * Follows QEMU block/qcow2.c and block/qcow2-cluster.c v10.0.0 and the auxos port of them (35a221b0f3):
 * Copyright (c) 2004-2006 Fabrice Bellard
 * under the MIT license, see LICENSES/MIT.txt.
 *
 * Reference counts matter for writing only. New clusters come from a pool that is counted in advance, so that a
 * power cut can leave clusters that nobody uses, but never one in use that is counted as free. Clusters which are
 * no longer used are given back late, and used again when the image is opened anew or gets smaller.
 */
#include "wvd_int.h"

#define HEADER_V2_SIZE 72u
#define HEADER_V3_SIZE 104u
#define MAX_L1_SIZE (32u << 20)
#define MAX_BACKING_NAME 1023u
#define L2_CACHE_UNIT 65536u

#define INCOMPAT_DIRTY       (1ull << 0)
#define INCOMPAT_CORRUPT     (1ull << 1)
#define INCOMPAT_COMPRESSION (1ull << 3)

#define EXT_BACKING_FORMAT 0xE2792ACAu
#define OFFSET_MASK 0x00fffffffffffe00ull       /* of an L2 table or a cluster */
#define L2_COMPRESSED (1ull << 62)
#define L2_ZERO 1ull
#define COPIED (1ull << 63)                     /* in L1 and L2: used once, so it may be changed in place */
#define MAX_REFTABLE_SIZE (8u << 20)
#define POOL_BYTES (4u << 20)
#define MAX_DROPS 256u

typedef struct qcow2_writer {
    uint8_t *table;                     /* the refcount table as on disk, big-endian */
    uint32_t table_entries;
    uint64_t table_offset;
    uint64_t pool, pool_end;            /* clusters, by number */
    uint64_t fresh;                     /* those from here on are zeros in the file */
    uint8_t *cluster;                   /* being put together */
    uint8_t refs[4096];
    struct { uint64_t first; uint32_t count; } drop[MAX_DROPS];     /* to be given back */
    uint32_t drops;
    bool begun;
    /* For getting smaller: */
    enum { RELEASE, PLAN, MOVE_DATA, MOVE_TABLES, MOVE_COUNTS, CUT } state;
    uint32_t rounds;
    uint64_t at;                        /* the next cluster of the disk, entry of L1 or of the refcount table */
    uint64_t end;                       /* clusters of the file from here on are to move ... */
    uint64_t to;                        /* ... to free ones in front of it, from here on */
    uint8_t piece[4096];                /* of a table */
    uint8_t counts[4096];
    uint64_t counts_at;                 /* the first cluster that counts is about; UINT64_MAX: none */
    uint8_t *copy;                      /* a cluster */
} qcow2_writer;

typedef struct qcow2_state {
    uint32_t version;
    uint32_t cluster_bits;
    bool zstd;
    uint8_t *l1;                        /* as on disk, big-endian */
    uint32_t l1_entries;
    wvd_cache l2;
    uint8_t *packed;                    /* input of the last decompression */
    uint8_t *cluster;                   /* its output ... */
    uint64_t cluster_entry;             /* ... and the L2 entry it belongs to, 0: none */
    uint64_t l1_offset;
    qcow2_writer *w;                    /* NULL: read only */
} qcow2_state;

static bool qcow2_probe(wvd_source *src)
{
    uint8_t h[8];

    return !wvd_src_read(src, 0, h, sizeof(h)) && !memcmp(h, "QFI\xfb", 4) &&
           (rd_be32(h + 4) == 2 || rd_be32(h + 4) == 3);
}

static int l2_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    return wvd_src_read(img->src, offset, buf, len);
}

/* Only the format of the backing file matters among the header extensions. */
static int read_extensions(wvd_image *img, uint64_t offset, uint64_t end)
{
    while (end - offset >= 8) {
        uint8_t e[8];
        uint32_t type, len;
        int r = wvd_src_read(img->src, offset, e, sizeof(e));

        if (r)
            return r;
        offset += 8;
        type = rd_be32(e);
        len = rd_be32(e + 4);
        if (!type)
            return WVD_OK;
        if (len > end - offset)
            return WVD_ECORRUPT;
        if (type == EXT_BACKING_FORMAT) {
            if (len >= sizeof(img->parent_format))
                return WVD_EUNSUPP;     /* longer than any name we know */
            r = wvd_src_read(img->src, offset, img->parent_format, len);
            if (r)
                return r;
            img->parent_format[len] = 0;
        }
        offset += WVD_MIN(((uint64_t)len + 7) & ~7ull, end - offset);
    }
    return WVD_OK;
}

static int read_backing_name(wvd_image *img, uint64_t offset, uint32_t len, uint32_t cluster)
{
    if (!len || len > MAX_BACKING_NAME || !in_range(offset, len, cluster))
        return WVD_ECORRUPT;
    img->parent_path = wvd_alloc(len + 1);
    if (!img->parent_path)
        return WVD_ENOMEM;
    return wvd_src_read(img->src, offset, img->parent_path, len);
}

/* *end: behind the last cluster that is counted */
static int last_used(wvd_image *img, uint64_t *last)
{
    qcow2_writer *w = ((qcow2_state *)img->priv)->w;
    uint32_t bits = ((qcow2_state *)img->priv)->cluster_bits, per_block = img->block_size / 2;
    uint64_t end = (img->src->size + img->block_size - 1) >> bits;

    while (end) {
        uint64_t index = (end - 1) / per_block, block = index < w->table_entries ? rd_be64(w->table + index * 8) & ~511ull : 0;
        uint32_t have = (uint32_t)(end - index * per_block), n = WVD_MIN(have, (uint32_t)sizeof(w->refs) / 2);
        int r;

        if (!block) {
            end -= have;
            continue;
        }
        r = wvd_src_read(img->src, block + (have - n) * 2ull, w->refs, n * 2);
        if (r)
            return r;
        while (n && !rd_be16(w->refs + (n - 1) * 2))
            n--, end--;
        if (n)
            break;
    }
    *last = end;
    return WVD_OK;
}

/* A file that was made longer in advance, and not used up: the last cluster that is counted is the last one in use. */
static int find_end(wvd_image *img)
{
    uint32_t bits = ((qcow2_state *)img->priv)->cluster_bits;
    uint64_t end = 0;
    int r = last_used(img, &end);

    if (!r)
        img->src->unused(img->src, WVD_MIN(end << bits, img->src->size));
    return r;
}

/* Reference counts of 16 bits, which is what everybody uses, and only if they are known to be right. */
static int open_writer(wvd_image *img, const uint8_t *h)
{
    qcow2_state *s = img->priv;
    uint32_t clusters = rd_be32(h + 56), order = s->version >= 3 ? rd_be32(h + 96) : 4;
    uint64_t offset = rd_be64(h + 48);
    qcow2_writer *w;

    img->fixed = rd_be32(h + 60);       /* snapshots: clusters have more than one user */
    if (img->dirty || order != 4 || !clusters || clusters > MAX_REFTABLE_SIZE >> s->cluster_bits ||
        (offset & (img->block_size - 1)))
        return WVD_EROFS;
    w = s->w = wvd_alloc(sizeof(*w));
    if (!w)
        return WVD_ENOMEM;
    w->table_offset = offset;
    w->table_entries = (clusters << s->cluster_bits) / 8;
    w->table = wvd_alloc((size_t)w->table_entries * 8);
    w->cluster = wvd_alloc(img->block_size);
    if (!w->table || !w->cluster)
        return WVD_ENOMEM;
    {
        int r = wvd_src_read(img->src, offset, w->table, (size_t)w->table_entries * 8);

        return !r && img->src->resize && img->src->unused ? find_end(img) : r;
    }
}

static int qcow2_open(wvd_image *img)
{
    uint8_t h[HEADER_V3_SIZE] = { 0 };
    uint64_t incompat, l1_offset, l1_needed, backing;
    uint32_t header_size = HEADER_V2_SIZE;
    qcow2_state *s;
    int r;

    if (!qcow2_probe(img->src))
        return WVD_ENOFMT;
    s = img->priv = wvd_alloc(sizeof(*s));
    if (!s)
        return WVD_ENOMEM;
    r = wvd_src_read(img->src, 0, h, HEADER_V2_SIZE);
    if (r)
        return r;
    s->version = rd_be32(h + 4);
    s->cluster_bits = rd_be32(h + 20);
    if (s->cluster_bits < 9 || s->cluster_bits > 21)
        return WVD_ECORRUPT;
    img->block_size = 1u << s->cluster_bits;
    if (s->version >= 3) {
        r = wvd_src_read(img->src, 0, h, HEADER_V3_SIZE);
        if (r)
            return r;
        header_size = rd_be32(h + 100);
        if (header_size < HEADER_V3_SIZE || header_size > img->block_size)
            return WVD_ECORRUPT;
    }
    if (rd_be32(h + 32))                /* encrypted */
        return WVD_EUNSUPP;
    incompat = rd_be64(h + 72);
    if (incompat & INCOMPAT_CORRUPT)
        return WVD_ECORRUPT;
    /* What is left out: an external data file, subclusters. */
    if (incompat & ~(INCOMPAT_DIRTY | INCOMPAT_COMPRESSION))
        return WVD_EUNSUPP;
    img->dirty = incompat & INCOMPAT_DIRTY;
    if (incompat & INCOMPAT_COMPRESSION) {
        uint8_t type;

        if (header_size == HEADER_V3_SIZE)
            return WVD_ECORRUPT;
        r = wvd_src_read(img->src, HEADER_V3_SIZE, &type, 1);
        if (r)
            return r;
        if (type != 1)
            return type ? WVD_EUNSUPP : WVD_ECORRUPT;
        s->zstd = true;
    }

    /* QEMU keeps the size in bytes, but shows whole sectors. */
    img->size = rd_be64(h + 24);
    if (img->size > INT64_MAX - 511)
        return WVD_ECORRUPT;
    img->size = (img->size + 511) & ~511ull;
    l1_offset = rd_be64(h + 40);
    s->l1_entries = rd_be32(h + 36);
    /* each L1 entry covers cluster / 8 clusters */
    l1_needed = img->size ? ((img->size - 1) >> (2 * s->cluster_bits - 3)) + 1 : 0;
    if (s->l1_entries > MAX_L1_SIZE / 8 || l1_needed > s->l1_entries || (l1_offset & (img->block_size - 1)))
        return WVD_ECORRUPT;
    s->l1 = wvd_alloc(s->l1_entries ? (size_t)s->l1_entries * 8 : 1);
    if (!s->l1)
        return WVD_ENOMEM;
    r = wvd_src_read(img->src, l1_offset, s->l1, (size_t)s->l1_entries * 8);
    if (r)
        return r;

    backing = rd_be64(h + 8);
    if (backing > img->block_size || (backing && backing < header_size))
        return WVD_ECORRUPT;
    r = read_extensions(img, header_size, backing ? backing : img->block_size);
    if (!r && backing)
        r = read_backing_name(img, backing, rd_be32(h + 16), img->block_size);
    s->l1_offset = l1_offset;
    if (!r && img->writable)
        r = open_writer(img, h);
    if (r)
        return r;
    return wvd_cache_init(&s->l2, img, WVD_MIN(img->block_size, L2_CACHE_UNIT), l2_read);
}

/* ---- reference counts ---- */

static uint64_t cluster_at(const qcow2_state *s, uint64_t number) { return number << s->cluster_bits; }

/*
 * Set the counts of clusters [first, first + count) to value, or with value -1 count one user less.
 */
static int change_refs(wvd_image *img, uint64_t first, uint64_t count, int value)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    uint32_t per_block = img->block_size / 2;

    while (count) {
        uint64_t index = first / per_block, block;
        uint32_t in = (uint32_t)(first % per_block), n = per_block - in;
        int r;

        n = (uint32_t)WVD_MIN((uint64_t)WVD_MIN(n, sizeof(w->refs) / 2), count);
        block = index < w->table_entries ? rd_be64(w->table + index * 8) & ~511ull : 0;
        if (!block || (block & (img->block_size - 1)))
            return WVD_ECORRUPT;
        block += in * 2ull;
        r = wvd_src_read(img->src, block, w->refs, n * 2);
        if (r)
            return r;
        for (uint32_t i = 0; i < n; i++) {
            uint16_t old = rd_be16(w->refs + i * 2);

            if (value < 0 && !old)
                return WVD_ECORRUPT;
            wr_be16(w->refs + i * 2, value < 0 ? (uint16_t)(old - 1) : (uint16_t)value);
        }
        r = wvd_meta_write(img, block, w->refs, n * 2);
        if (r)
            return r;
        first += n;
        count -= n;
    }
    return WVD_OK;
}

static int is_free(wvd_image *img, uint64_t number, bool *yes)
{
    qcow2_writer *w = ((qcow2_state *)img->priv)->w;
    uint32_t per_block = img->block_size / 2;
    uint64_t index = number / per_block, block;
    uint8_t ref[2];
    int r;

    block = index < w->table_entries ? rd_be64(w->table + index * 8) & ~511ull : 0;
    *yes = true;
    if (!block)
        return WVD_OK;
    r = wvd_src_read(img->src, block + number % per_block * 2, ref, 2);
    *yes = !rd_be16(ref);
    return r;
}

static int zero_clusters(wvd_image *img, uint64_t first, uint64_t count)
{
    qcow2_state *s = img->priv;
    int r = WVD_OK;

    memset(s->w->cluster, 0, img->block_size);
    for (uint64_t i = 0; !r && i < count; i++)
        r = wvd_src_write(img->src, cluster_at(s, first + i), s->w->cluster, img->block_size);
    return r;
}

/*
 * Count the next clusters at the end of the file as used and put them into the pool, together with the refcount
 * blocks, and if need be the larger refcount table, that this takes. Uses w->cluster.
 */
static int fill_pool_with(wvd_image *img, uint64_t count)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    uint32_t per_block = img->block_size / 2, blocks = 0;
    uint64_t start = (img->src->size + img->block_size - 1) >> s->cluster_bits;
    uint64_t next, end;
    uint64_t old_offset = w->table_offset, old_clusters = ((uint64_t)w->table_entries * 8) >> s->cluster_bits;
    uint64_t table_clusters = 0;
    uint64_t fresh = start;
    uint32_t first_new;
    uint8_t *table = NULL;
    int r;

    /* What the last session did not use, and any other free clusters there. */
    for (uint64_t back = 0; start > 1 && back < count; back++) {
        bool yes;

        r = is_free(img, start - 1, &yes);
        if (r)
            return r;
        if (!yes)
            break;
        start--;
    }
    /* The blocks and the table count themselves, too. */
    for (;;) {
        uint64_t need = (start + count + table_clusters + blocks - 1) / per_block + 1, missing = 0, clusters;

        for (uint64_t i = start / per_block; i < need; i++)
            missing += i >= w->table_entries || !(rd_be64(w->table + i * 8) & ~511ull);
        clusters = need > w->table_entries ? ((need + need / 2) * 8 + img->block_size - 1) >> s->cluster_bits : 0;
        if (missing <= blocks && clusters <= table_clusters)
            break;
        blocks = (uint32_t)WVD_MAX(missing, (uint64_t)blocks);
        table_clusters = WVD_MAX(clusters, table_clusters);
        if (table_clusters > MAX_REFTABLE_SIZE >> s->cluster_bits)
            return WVD_ENOSPC;
    }
    next = start;
    end = start + count + table_clusters + blocks;
    r = wvd_src_grow(img->src, cluster_at(s, end));
    if (r)
        return r;
    if (table_clusters) {
        table = wvd_alloc((size_t)cluster_at(s, table_clusters));
        if (!table)
            return WVD_ENOMEM;
        memcpy(table, w->table, (size_t)w->table_entries * 8);
        wvd_free(w->table);             /* the longer copy serves as well, whatever happens below */
        w->table = table;
        w->table_entries = (uint32_t)(cluster_at(s, table_clusters) / 8);
        next += table_clusters;
    }
    first_new = (uint32_t)(start / per_block);
    r = zero_clusters(img, next, blocks);
    for (uint64_t i = first_new; !r && i <= (end - 1) / per_block; i++)
        if (!(rd_be64(w->table + i * 8) & ~511ull))
            wr_be64(w->table + i * 8, cluster_at(s, next++));
    if (!r)
        r = change_refs(img, start, end - start, 1);
    if (!r)
        r = wvd_meta_flush(img);
    if (r)
        goto fail;
    if (table_clusters) {
        uint8_t h[12];

        r = wvd_meta_write(img, cluster_at(s, start), w->table, (size_t)w->table_entries * 8);
        if (!r)
            r = wvd_meta_flush(img);
        wr_be64(h, cluster_at(s, start));
        wr_be32(h + 8, (uint32_t)table_clusters);
        if (!r)
            r = wvd_meta_write(img, 48, h, sizeof(h));
        if (!r) {
            w->table_offset = cluster_at(s, start);
            r = wvd_meta_flush(img);
        }
        if (!r)
            r = change_refs(img, old_offset >> s->cluster_bits, old_clusters, -1);
    } else if (blocks) {
        uint32_t from = first_new * 8 & ~511u, to = ((uint32_t)((end - 1) / per_block) * 8 + 8 + 511) & ~511u;

        to = WVD_MIN(to, w->table_entries * 8);
        r = wvd_meta_write(img, w->table_offset + from, w->table + from, to - from);
        if (!r)
            r = wvd_meta_flush(img);
    }
    if (r)
        goto fail;
    w->pool = next;
    w->pool_end = end;
    w->fresh = fresh;
    return WVD_OK;
fail:                                   /* the table in memory may be ahead of the one on disk now */
    return wvd_unsure(img, r);
}

/* Where there is no room for many, a few may still fit. */
static int fill_pool(wvd_image *img)
{
    uint64_t count = WVD_MAX(POOL_BYTES >> ((qcow2_state *)img->priv)->cluster_bits, 8u);
    int r = fill_pool_with(img, count);

    while (r == WVD_ENOSPC && !img->failed && count > 1) {
        count /= 2;
        r = fill_pool_with(img, count);
    }
    return r;
}

static int take_cluster(wvd_image *img, uint64_t *offset)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;

    if (w->pool == w->pool_end) {
        int r = fill_pool(img);

        if (r)
            return r;
    }
    *offset = cluster_at(s, w->pool++);
    /* An L1 or L2 entry has no room for more. */
    return *offset & ~OFFSET_MASK ? WVD_ENOSPC : WVD_OK;
}

/* Give back what nobody uses any more; first the entries that no longer name it must be on disk. */
static int process_drops(wvd_image *img)
{
    qcow2_writer *w = ((qcow2_state *)img->priv)->w;
    int r;

    if (!w->drops)
        return WVD_OK;
    r = wvd_meta_flush(img);
    if (r)
        return r;
    while (!r && w->drops) {
        w->drops--;
        r = change_refs(img, w->drop[w->drops].first, w->drop[w->drops].count, -1);
    }
    return r;
}

static int drop_clusters(wvd_image *img, uint64_t offset, uint64_t len)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;

    if (w->drops == MAX_DROPS) {
        int r = process_drops(img);

        if (r)
            return r;
    }
    w->drop[w->drops].first = offset >> s->cluster_bits;
    w->drop[w->drops++].count = (uint32_t)(((offset + len - 1) >> s->cluster_bits) - (offset >> s->cluster_bits) + 1);
    return WVD_OK;
}

/* ---- getting smaller, see compact.c ---- */

#define PIECE 4096u
#define MOVES 64u

static int begin_writing(wvd_image *img);
static int l2_entry(wvd_image *img, uint64_t offset, uint64_t *entry);

/* A cluster of data that nothing else uses */
static bool is_plain(uint64_t entry)
{
    return (entry & COPIED) && (entry & OFFSET_MASK) && !(entry & (L2_COMPRESSED | L2_ZERO));
}

static int qcow2_has_block(wvd_image *img, uint64_t block, bool *there)
{
    uint64_t entry;
    int r = l2_entry(img, block * img->block_size, &entry);

    *there = !r && is_plain(entry);
    return r;
}

/* The L2 table that names cluster number of the disk, if it belongs to this image alone; else 0 */
static uint64_t table_of(const wvd_image *img, uint64_t number)
{
    const qcow2_state *s = img->priv;
    uint64_t entry = rd_be64(s->l1 + (number >> (s->cluster_bits - 3)) * 8);

    return entry & COPIED ? entry & OFFSET_MASK : 0;
}

/* Take the clusters out of which nothing is needed. The entries are changed a piece of a table at a time. */
static int release_clusters(wvd_image *img)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    const uint64_t all = (img->size - 1) / img->block_size + 1, per_table = img->block_size / 8;
    const uint32_t per_piece = WVD_MIN(PIECE, img->block_size) / 8;
    uint32_t taken = 0;

    for (uint32_t looked = 0; taken < 2048 && looked < 256; looked++) {
        uint64_t table, slot;
        bool change = false;
        int r;

        w->at = wvd_next_candidate(img, w->at);
        if (w->at == all) {
            w->state = PLAN;
            break;
        }
        table = table_of(img, w->at);
        if (!table) {
            w->at = (w->at / per_table + 1) * per_table;
            if (w->at >= all)
                w->at = all;
            continue;
        }
        slot = table + w->at % per_table / per_piece * per_piece * 8;
        r = wvd_src_read(img->src, slot, w->piece, per_piece * 8);
        if (r)
            return r;
        for (uint64_t first = w->at / per_piece * per_piece; w->at < WVD_MIN(first + per_piece, all); w->at++) {
            uint8_t *e = w->piece + (w->at - first) * 8;
            uint64_t entry = rd_be64(e);

            if (!wvd_block_unused(img, w->at))
                continue;
            wvd_mark(img, w->at * img->block_size, 1, false);
            /* Without an entry, the parent would show through; version 2 has no way to say that there are zeros. */
            if (!is_plain(entry) || (img->parent && s->version < 3))
                continue;
            wr_be64(e, img->parent ? L2_ZERO : 0);
            change = true;
            taken++;
            if (w->drops && w->drop[w->drops - 1].first + w->drop[w->drops - 1].count == (entry & OFFSET_MASK) >> s->cluster_bits &&
                w->drop[w->drops - 1].count < UINT32_MAX) {
                w->drop[w->drops - 1].count++;
            } else {
                if (w->drops == MAX_DROPS) {    /* first the entries that are changed already */
                    r = wvd_meta_write(img, slot, w->piece, per_piece * 8);
                    if (r)
                        return r;
                    wvd_cache_update(&s->l2, slot, w->piece, per_piece * 8);
                }
                r = drop_clusters(img, entry & OFFSET_MASK, img->block_size);
                if (r)
                    return r;
            }
        }
        if (change) {
            r = wvd_meta_write(img, slot, w->piece, per_piece * 8);
            if (r)
                return r;
            wvd_cache_update(&s->l2, slot, w->piece, per_piece * 8);
        }
    }
    return process_drops(img);
}

/* The count of a cluster, from a copy of a piece of the counts; 0 also where there are none. */
static int count_of(wvd_image *img, uint64_t number, uint16_t *count, bool *known)
{
    qcow2_writer *w = ((qcow2_state *)img->priv)->w;
    const uint32_t per_block = img->block_size / 2, n = WVD_MIN((uint32_t)sizeof(w->counts), img->block_size) / 2;
    uint64_t first = number / n * n, index = number / per_block;
    uint64_t block = index < w->table_entries ? rd_be64(w->table + index * 8) & ~511ull : 0;

    *known = block;
    *count = 0;
    if (!block)
        return WVD_OK;
    if (w->counts_at != first) {
        int r = wvd_src_read(img->src, block + first % per_block * 2, w->counts, n * 2);

        w->counts_at = r ? UINT64_MAX : first;
        if (r)
            return r;
    }
    *count = rd_be16(w->counts + (number - first) * 2);
    return WVD_OK;
}

/* The next free cluster in front of end, counted as used, but not on the disk yet; 0: there is none */
static int take_free(wvd_image *img, uint64_t *number)
{
    qcow2_writer *w = ((qcow2_state *)img->priv)->w;

    for (; w->to < w->end; w->to++) {
        uint16_t count;
        bool known;
        int r = count_of(img, w->to, &count, &known);

        if (r)
            return r;
        if (!count && known) {
            *number = w->to++;
            w->counts_at = UINT64_MAX;
            return change_refs(img, *number, 1, 1);
        }
    }
    *number = 0;
    return WVD_OK;
}

static int copy_cluster(wvd_image *img, uint64_t from, uint64_t to)
{
    qcow2_state *s = img->priv;
    int r = wvd_src_read(img->src, cluster_at(s, from), s->w->copy, img->block_size);

    return r ? r : wvd_src_write(img->src, cluster_at(s, to), s->w->copy, img->block_size);
}

/* How many clusters are in use: with all of them at the front, the file ends there. */
static int plan(wvd_image *img)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    uint64_t clusters = (img->src->size + img->block_size - 1) >> s->cluster_bits, used = 0;
    uint64_t l1_end = (s->l1_offset + s->l1_entries * 8ull + img->block_size - 1) >> s->cluster_bits;
    uint64_t table_end = (w->table_offset + w->table_entries * 8ull + img->block_size - 1) >> s->cluster_bits;
    int r = process_drops(img);

    if (!r && w->pool != w->pool_end)   /* what was taken in advance: it is at the end */
        r = change_refs(img, w->pool, w->pool_end - w->pool, 0);
    w->pool = w->pool_end = 0;
    w->counts_at = UINT64_MAX;
    for (uint64_t i = 0; !r && i < clusters; i++) {
        uint16_t count;
        bool known;

        r = count_of(img, i, &count, &known);
        if (!known)
            i = (i / (img->block_size / 2) + 1) * (img->block_size / 2) - 1;
        used += count != 0;
    }
    w->end = WVD_MAX(used, WVD_MAX(l1_end, table_end));     /* these two do not move */
    w->to = 1;
    w->at = 0;
    w->state = MOVE_DATA;
    return r ? r : wvd_meta_flush(img);
}

static int move_data(wvd_image *img)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    const uint64_t all = (img->size - 1) / img->block_size + 1, per_table = img->block_size / 8;
    const uint32_t per_piece = WVD_MIN(PIECE, img->block_size) / 8;

    for (uint32_t looked = 0; looked < 256; looked++) {
        struct { uint64_t from, to; uint32_t slot; } m[MOVES];
        uint64_t table, slot, first;
        uint32_t n = 0;
        bool none = false;
        int r;

        if (w->at >= all) {
            w->at = 0;
            w->state = MOVE_TABLES;
            return WVD_OK;
        }
        table = table_of(img, w->at);
        if (!table) {
            w->at = (w->at / per_table + 1) * per_table;
            continue;
        }
        first = w->at / per_piece * per_piece;
        slot = table + first % per_table * 8;
        r = wvd_src_read(img->src, slot, w->piece, per_piece * 8);
        for (; !r && n < MOVES && w->at < WVD_MIN(first + per_piece, all); w->at++) {
            uint64_t entry = rd_be64(w->piece + (w->at - first) * 8), from = (entry & OFFSET_MASK) >> s->cluster_bits, to;

            if (!is_plain(entry) || from < w->end)
                continue;
            r = take_free(img, &to);
            if (r || !to) {
                none = !to;
                break;
            }
            m[n].from = from;
            m[n].to = to;
            m[n++].slot = (uint32_t)(w->at - first) * 8;
        }
        if (!r && n) {
            r = wvd_meta_flush(img);            /* counted before they are named */
            for (uint32_t i = 0; !r && i < n; i++) {
                r = copy_cluster(img, m[i].from, m[i].to);
                wr_be64(w->piece + m[i].slot, cluster_at(s, m[i].to) | COPIED);
            }
            if (!r)
                r = wvd_meta_flush(img);
            if (!r)
                r = wvd_meta_write(img, slot, w->piece, per_piece * 8);
            if (!r)
                wvd_cache_update(&s->l2, slot, w->piece, per_piece * 8);
            for (uint32_t i = 0; !r && i < n; i++)
                r = drop_clusters(img, cluster_at(s, m[i].from), img->block_size);
        }
        if (none)
            w->state = CUT;
        if (r || n || none)
            return r;
    }
    return WVD_OK;
}

static int move_tables(wvd_image *img)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;

    for (; w->at < s->l1_entries; w->at++) {
        uint8_t *e = s->l1 + w->at * 8;
        uint64_t entry = rd_be64(e), from = (entry & OFFSET_MASK) >> s->cluster_bits, to;
        int r;

        if (!(entry & COPIED) || from < w->end)
            continue;
        r = take_free(img, &to);
        if (r)
            return r;
        if (!to) {
            w->state = CUT;
            return WVD_OK;
        }
        r = wvd_meta_flush(img);
        if (!r)
            r = copy_cluster(img, from, to);
        if (!r)
            r = wvd_meta_flush(img);
        if (r)
            return r;
        wvd_cache_update(&s->l2, cluster_at(s, to), w->copy, img->block_size);
        wr_be64(e, cluster_at(s, to) | COPIED);
        r = wvd_meta_write(img, s->l1_offset + w->at * 8, e, 8);
        if (r) {
            wr_be64(e, entry);
            return r;
        }
        w->at++;
        return drop_clusters(img, cluster_at(s, from), img->block_size);
    }
    w->at = 0;
    w->state = MOVE_COUNTS;
    return process_drops(img);
}

/* Blocks of counts move, too, and go where they count nothing but themselves behind the end. */
static int move_counts(wvd_image *img)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    const uint32_t per_block = img->block_size / 2;

    for (; w->at < w->table_entries; w->at++) {
        uint8_t *e = w->table + w->at * 8;
        uint64_t entry = rd_be64(e), from = (entry & ~511ull) >> s->cluster_bits, to = 0;
        bool empty = w->at * per_block >= w->end;
        int r;

        if (!(entry & ~511ull) || (from < w->end && !empty))
            continue;
        r = wvd_src_read(img->src, cluster_at(s, from), w->copy, img->block_size);
        for (uint32_t i = 0; !r && empty && i < per_block; i++)
            empty = !rd_be16(w->copy + i * 2) || w->at * per_block + i == from;
        if (!r && !empty) {
            if (from < w->end)
                continue;
            r = take_free(img, &to);
            if (!r && !to) {
                w->state = CUT;
                return WVD_OK;
            }
            if (!r)
                r = wvd_meta_flush(img);
            if (!r)
                r = copy_cluster(img, from, to);
            if (!r)
                r = wvd_meta_flush(img);
        }
        if (r)
            return r;
        w->counts_at = UINT64_MAX;
        wr_be64(e, cluster_at(s, to));
        r = wvd_meta_write(img, w->table_offset + w->at * 8, e, 8);
        if (!r)
            r = wvd_meta_flush(img);
        if (r)
            return r;
        /* An empty one that counted itself is gone with its count. */
        if (to || from / per_block != w->at)
            r = change_refs(img, from, 1, -1);
        w->at++;
        return r;
    }
    w->state = CUT;
    return WVD_OK;
}

static int qcow2_compact(wvd_image *img, bool *done)
{
    qcow2_state *s = img->priv;
    qcow2_writer *w = s->w;
    uint64_t end = 0;
    int r = begin_writing(img);

    if (!r && !w->copy && !(w->copy = wvd_alloc(img->block_size)))
        r = WVD_ENOMEM;
    if (r)
        return r;
    w->counts_at = UINT64_MAX;          /* the counts may have changed since the last call */
    switch (w->state) {
    case RELEASE: return release_clusters(img);
    case PLAN: return plan(img);
    case MOVE_DATA: return move_data(img);
    case MOVE_TABLES: return move_tables(img);
    case MOVE_COUNTS: return move_counts(img);
    default: break;
    }
    r = process_drops(img);
    if (!r && w->pool != w->pool_end)
        r = change_refs(img, w->pool, w->pool_end - w->pool, 0);
    w->pool = w->pool_end = 0;
    if (!r)
        r = wvd_meta_flush(img);
    if (!r)
        r = last_used(img, &end);
    if (!r && end > w->end && w->rounds++ < 2) {        /* clusters that were taken meanwhile */
        w->state = PLAN;
        return WVD_OK;
    }
    w->state = RELEASE;
    w->at = 0;
    w->rounds = 0;
    wvd_free(w->copy);
    w->copy = NULL;
    *done = true;
    return r ? r : wvd_src_shrink(img->src, WVD_MIN(end << s->cluster_bits, img->src->size));
}

static int qcow2_flush(wvd_image *img)
{
    return process_drops(img);
}

/* Clusters that were taken in advance are free again. */
static int qcow2_settle(wvd_image *img)
{
    qcow2_writer *w = ((qcow2_state *)img->priv)->w;
    int r = process_drops(img);

    if (!r && w->pool != w->pool_end) {
        r = change_refs(img, w->pool, w->pool_end - w->pool, 0);
        w->pool = w->pool_end = 0;
        if (!r)
            r = wvd_meta_flush(img);
    }
    return r;
}

static void qcow2_close(wvd_image *img)
{
    qcow2_state *s = img->priv;

    if (!s)
        return;
    if (s->w) {
        /* Whatever fails here only leaves clusters counted that nobody uses. */
        if (img->writable && !img->failed && !process_drops(img) && s->w->pool != s->w->pool_end)
            (void)change_refs(img, s->w->pool, s->w->pool_end - s->w->pool, 0);
        if (s->w->begun)
            (void)img->src->flush(img->src);
        wvd_free(s->w->table);
        wvd_free(s->w->cluster);
        wvd_free(s->w->copy);
        wvd_free(s->w);
    }
    wvd_cache_free(&s->l2);
    wvd_free(s->l1);
    wvd_free(s->packed);
    wvd_free(s->cluster);
    wvd_free(s);
}

/* The L2 entry for offset; 0 when there is no L2 table. */
static int l2_entry(wvd_image *img, uint64_t offset, uint64_t *entry)
{
    qcow2_state *s = img->priv;
    uint64_t index = offset >> s->cluster_bits, l2;
    const uint8_t *e;
    int r;

    *entry = 0;
    l2 = rd_be64(s->l1 + (index >> (s->cluster_bits - 3)) * 8) & OFFSET_MASK;
    if (!l2)
        return WVD_OK;
    if (l2 & (img->block_size - 1))
        return WVD_ECORRUPT;
    r = wvd_cache_get(&s->l2, l2 + (index & ((img->block_size >> 3) - 1)) * 8, 8, &e);
    if (!r)
        *entry = rd_be64(e);
    return r;
}

static int qcow2_map(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    qcow2_state *s = img->priv;
    uint32_t in = (uint32_t)(offset & (img->block_size - 1));
    uint64_t entry, data;
    int r = l2_entry(img, offset, &entry);

    if (r)
        return r;
    m->length = WVD_MIN(m->length, (uint64_t)img->block_size - in);
    if (entry & L2_COMPRESSED) {
        m->type = WVD_MAP_INDIRECT;
        return WVD_OK;
    }
    data = entry & OFFSET_MASK;
    if (entry & L2_ZERO) {              /* new in version 3 */
        m->type = WVD_MAP_ZERO;
        return s->version >= 3 ? WVD_OK : WVD_ECORRUPT;
    }
    if (!data) {
        m->type = WVD_MAP_NONE;
        return WVD_OK;
    }
    if ((data & (img->block_size - 1)) || data >= img->src->size)
        return WVD_ECORRUPT;
    m->type = WVD_MAP_DATA;
    m->offset = data + in;
    return WVD_OK;
}

/* Where a compressed cluster is. */
static void packed_range(const qcow2_state *s, uint64_t entry, uint64_t *at, uint64_t *size)
{
    uint32_t shift = 62 - (s->cluster_bits - 8);

    *at = entry & ((1ull << shift) - 1);
    *size = (((entry >> shift) & ((1u << (s->cluster_bits - 8)) - 1)) + 1) * 512 - (*at & 511);
}

/* Compressed clusters only. The last one stays unpacked, since readers ask for it piece by piece. */
static int qcow2_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    qcow2_state *s = img->priv;
    uint32_t in = (uint32_t)(offset & (img->block_size - 1));
    uint64_t entry, at, size;
    int r = l2_entry(img, offset, &entry);

    if (r)
        return r;
    if (!(entry & L2_COMPRESSED) || len > img->block_size - in)
        return WVD_EINVAL;
    /* The sector count has cluster_bits - 8 bits, so a damaged entry can name two clusters. */
    if (!s->packed)
        s->packed = wvd_alloc((size_t)img->block_size * 2);
    if (!s->cluster)
        s->cluster = wvd_alloc(img->block_size);
    if (!s->packed || !s->cluster)
        return WVD_ENOMEM;
    if (entry != s->cluster_entry) {
        s->cluster_entry = 0;
        packed_range(s, entry, &at, &size);
        if (at >= img->src->size)
            return WVD_ECORRUPT;
        size = WVD_MIN(size, img->src->size - at);
        r = wvd_src_read(img->src, at, s->packed, (size_t)size);
        if (r)
            return r;
        r = (s->zstd ? wvd_zstd : wvd_inflate_raw)(s->packed, (size_t)size, s->cluster, img->block_size);
        if (r)
            return r;
        s->cluster_entry = entry;
    }
    memcpy(buf, s->cluster + in, len);
    return WVD_OK;
}

/* ---- writing ---- */

/* An L2 table of our own for offset: a new one, or a copy of one shared with a snapshot. */
static int own_l2(wvd_image *img, uint64_t offset, uint64_t *l2)
{
    qcow2_state *s = img->priv;
    uint64_t index = offset >> (2 * s->cluster_bits - 3), entry = rd_be64(s->l1 + index * 8), at;
    int r;

    *l2 = entry & OFFSET_MASK;
    if (*l2 & (img->block_size - 1))
        return WVD_ECORRUPT;
    if (*l2 && (entry & COPIED))
        return WVD_OK;
    r = take_cluster(img, &at);
    if (r)
        return r;
    if (*l2)
        r = wvd_src_read(img->src, *l2, s->w->cluster, img->block_size);
    else
        memset(s->w->cluster, 0, img->block_size);
    /* Clusters shared by the old table and the copy have two users or more, and no COPIED flag in either. */
    if (!r)
        r = wvd_src_write(img->src, at, s->w->cluster, img->block_size);
    if (!r)
        r = wvd_meta_flush(img);
    if (r)
        return r;
    wvd_cache_update(&s->l2, at, s->w->cluster, img->block_size);
    wr_be64(s->l1 + index * 8, at | COPIED);
    r = wvd_meta_write(img, s->l1_offset + index * 8, s->l1 + index * 8, 8);
    if (r) {
        wr_be64(s->l1 + index * 8, entry);
        return r;
    }
    if (*l2)
        r = drop_clusters(img, *l2, img->block_size);
    *l2 = at;
    return r;
}

static int begin_writing(wvd_image *img)
{
    qcow2_state *s = img->priv;
    uint8_t zero[8] = { 0 };
    int r = WVD_OK;

    if (s->w->begun)
        return WVD_OK;
    /* A file may end within its last cluster, the rest of which is zeros. Without room for it, only that cluster is not written. */
    if (img->src->size & (img->block_size - 1))
        r = wvd_src_grow(img->src, (img->src->size + img->block_size - 1) & ~(uint64_t)(img->block_size - 1));
    if (r && r != WVD_ENOSPC)
        return r;
    r = WVD_OK;
    /* The autoclear features describe data, such as bitmaps, that our writes make out of date. */
    if (s->version >= 3)
        r = wvd_src_write(img->src, 88, zero, sizeof(zero));
    if (!r)
        r = img->src->flush(img->src);
    s->w->begun = !r;
    return r;
}

/* This cluster belongs to this image alone, and so does the table that names it. */
static bool own_cluster(const qcow2_state *s, uint64_t offset, uint64_t entry)
{
    return (entry & COPIED) && !(entry & (L2_COMPRESSED | L2_ZERO)) && (entry & OFFSET_MASK) &&
           (rd_be64(s->l1 + (offset >> (2 * s->cluster_bits - 3)) * 8) & COPIED);
}

static int qcow2_in_place(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    qcow2_state *s = img->priv;
    uint64_t entry;
    int r = l2_entry(img, offset, &entry);

    if (!r)
        r = qcow2_map(img, offset, m);
    if (!r && (!s->w->begun || !own_cluster(s, offset, entry)))
        m->type = WVD_MAP_INDIRECT;
    return r;
}

static int qcow2_write(wvd_image *img, uint64_t offset, const void *buf, size_t *len)
{
    qcow2_state *s = img->priv;
    uint32_t in = (uint32_t)(offset & (img->block_size - 1));
    uint32_t n = (uint32_t)WVD_MIN((uint64_t)*len, (uint64_t)img->block_size - in);
    uint64_t entry = 0, l2 = 0, at = 0, slot, start = offset - in;
    uint8_t e[8];
    bool zeros;
    int r = begin_writing(img);

    if (!r)
        r = l2_entry(img, offset, &entry);
    if (r)
        return r;
    *len = n;
    if (own_cluster(s, offset, entry)) {
        at = entry & OFFSET_MASK;
        if (at & (img->block_size - 1) || at >= img->src->size)
            return WVD_ECORRUPT;
        r = wvd_src_grow(img->src, at + in + n);        /* the last cluster, when there was no room for all of it: begin_writing */
        return r ? r : wvd_src_write(img->src, at + in, buf, n);
    }
    zeros = entry & L2_COMPRESSED ? false : entry & L2_ZERO ? true : !(entry & OFFSET_MASK) && !img->parent;
    r = own_l2(img, offset, &l2);
    if (!r)
        r = take_cluster(img, &at);
    if (r)
        return r;
    if (n < img->block_size) {
        uint8_t *c = s->w->cluster;
        size_t have = (size_t)WVD_MIN((uint64_t)img->block_size, img->size - start);

        memset(c + have, 0, img->block_size - have);
        r = wvd_read(img, start, c, have);
        if (r)
            return r;
        memcpy(c + in, buf, n);
        r = wvd_src_write(img->src, at, c, img->block_size);
    } else {
        r = wvd_src_write(img->src, at, buf, n);
    }
    /*
     * After a power cut the cluster must hold the old data or the new. Without a flush it might be what the new
     * place held before, which is all right only if that and the old data are zeros.
     */
    if (!r && (!zeros || at >> s->cluster_bits < s->w->fresh))
        r = wvd_meta_flush(img);
    if (r)
        return r;
    slot = l2 + ((offset >> s->cluster_bits) & ((img->block_size >> 3) - 1)) * 8;
    wr_be64(e, at | COPIED);
    r = wvd_meta_write(img, slot, e, 8);
    if (r)
        return r;
    wvd_cache_update(&s->l2, slot, e, 8);
    if (entry & L2_COMPRESSED) {
        uint64_t size;

        packed_range(s, entry, &at, &size);
        return drop_clusters(img, at, size);
    }
    return entry & OFFSET_MASK ? drop_clusters(img, entry & OFFSET_MASK, img->block_size) : WVD_OK;
}

const wvd_format wvd_format_qcow2 = {
    .name = "qcow2",
    .probe = qcow2_probe,
    .open = qcow2_open,
    .close = qcow2_close,
    .map = qcow2_map,
    .in_place = qcow2_in_place,
    .read = qcow2_read,
    .write = qcow2_write,
    .flush = qcow2_flush,
    .settle = qcow2_settle,
    .has_block = qcow2_has_block,
    .compact = qcow2_compact,
};
