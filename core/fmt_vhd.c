/* SPDX-License-Identifier: GPL-2.0-or-later AND MIT */
/*
 * VHD (Virtual PC, Hyper-V generation 1) images: fixed, dynamic and differencing.
 *
 * The layout and the choice between the two disk sizes follow QEMU block/vpc.c v10.0.0:
 * Copyright (c) 2005 Alex Beregszaszi
 * Copyright (c) 2009 Kevin Wolf <kwolf@suse.de>
 * under the MIT license, see LICENSES/MIT.txt.
 */
#include "wvd_int.h"

#define FOOTER_SIZE 512u
#define DYN_HEADER_SIZE 1024u
#define TYPE_FIXED 2u
#define TYPE_DYNAMIC 3u
#define TYPE_DIFFERENCING 4u
#define CHS_MAX_SECTORS (65535ull * 16 * 255)
#define MAX_SECTORS 0xff000000ull       /* 2040 GiB */
#define BAT_UNUSED 0xffffffffu
#define BAT_CACHE_UNIT 4096u
#define BITMAP_CACHE_UNIT 512u

typedef struct vhd_state {
    uint32_t type;
    uint32_t bitmap_size;
    uint64_t bat_offset;
    wvd_cache bat;                      /* offsets are relative to bat_offset */
    uint64_t bat_size;
    uint64_t tables_end;                /* what is used of the file besides the blocks */
    wvd_cache bitmap;                   /* of differencing images: which sectors are here; offsets in the file */
    uint8_t *marked;                    /* a bit for each block whose bitmap is known to be filled; NULL: not writable */
    uint8_t footer[FOOTER_SIZE];
} vhd_state;

static bool checksum_ok(const uint8_t *p, size_t len, size_t at)
{
    uint32_t sum = 0;

    for (size_t i = 0; i < len; i++)
        if (i < at || i >= at + 4)
            sum += p[i];
    return WVD_SUM_OK(~sum == rd_be32(p + at));
}

static bool footer_ok(const uint8_t *f)
{
    return !memcmp(f, "conectix", 8) && checksum_ok(f, FOOTER_SIZE, 64);
}

/*
 * The footer at the end counts. Its copy at the start is used only when the end is damaged, and never
 * for a fixed disk: there the start of the file is sector 0 of the disk, which the disk's user writes.
 */
static int find_footer(wvd_source *src, uint8_t *f, bool *from_copy)
{
    int r;

    *from_copy = false;
    if (src->size < FOOTER_SIZE)
        return WVD_ENOFMT;
    r = wvd_src_read(src, src->size - FOOTER_SIZE, f, FOOTER_SIZE);
    if (r || footer_ok(f))
        return r;
    r = wvd_src_read(src, 0, f, FOOTER_SIZE);
    if (r)
        return r;
    if (!footer_ok(f) || rd_be32(f + 60) == TYPE_FIXED)
        return WVD_ENOFMT;
    *from_copy = true;
    return WVD_OK;
}

static bool vhd_probe(wvd_source *src)
{
    uint8_t f[FOOTER_SIZE];
    bool copy;

    return !find_footer(src, f, &copy);
}

static int bat_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    vhd_state *s = img->priv;
    size_t n = (size_t)WVD_MIN((uint64_t)len, s->bat_size - offset);

    memset((uint8_t *)buf + n, 0xff, len - n);
    return wvd_src_read(img->src, s->bat_offset + offset, buf, n);
}

static int bitmap_read(wvd_image *img, uint64_t offset, void *buf, size_t len)
{
    return wvd_src_read(img->src, offset, buf, len);
}

/* h: the dynamic header. The relative path of a locator is best, then the names. */
static int read_parent(wvd_image *img, const uint8_t *h)
{
    vhd_state *s = img->priv;
    int r = WVD_ENOPARENT;

    for (uint32_t i = 0; i < 8; i++) {
        const uint8_t *l = h + 576 + i * 24;
        /* The space is in sectors, or as some write it in bytes: the larger one that fits is on the safe side. */
        uint64_t end = rd_be64(l + 16) + rd_be32(l + 4) * 512ull;

        if (end > img->src->size)
            end = rd_be64(l + 16) + WVD_MAX(rd_be32(l + 4), rd_be32(l + 8));
        if (rd_be32(l) && end > s->tables_end && end <= img->src->size)
            s->tables_end = end;
    }
    memcpy(img->parent_id, h + 40, 16);
    memcpy(img->parent_format, "vhd", 4);
    for (int pass = 0; pass < 2 && r; pass++) {
        for (uint32_t i = 0; i < 8 && r; i++) {
            const uint8_t *l = h + 576 + i * 24;
            uint32_t len = rd_be32(l + 8);
            uint8_t *name;

            if (memcmp(l, pass ? "W2ku" : "W2ru", 4) || len < 2 || len > 4096)
                continue;
            name = wvd_alloc(len);
            if (!name)
                return WVD_ENOMEM;
            r = wvd_src_read(img->src, rd_be64(l + 16), name, len);
            if (!r)
                r = wvd_set_parent_path(img, name, len / 2, false, !pass);
            wvd_free(name);
            if (r == WVD_ENOMEM)
                return r;
        }
    }
    return r ? wvd_set_parent_path(img, h + 64, 256, true, false) : WVD_OK;
}

static int open_dynamic(wvd_image *img, vhd_state *s, uint64_t header)
{
    uint8_t h[DYN_HEADER_SIZE];
    int r = wvd_src_read(img->src, header, h, sizeof(h));

    if (r)
        return r;
    if (memcmp(h, "cxsparse", 8) || !checksum_ok(h, sizeof(h), 36))
        return WVD_ECORRUPT;
    img->block_size = rd_be32(h + 32);
    if (!is_pow2(img->block_size) || img->block_size < 512)
        return WVD_ECORRUPT;
    /* one bit for each sector, in whole sectors */
    s->bitmap_size = ((img->block_size / 4096) + 511) & ~511u;
    if (!s->bitmap_size)
        s->bitmap_size = 512;
    s->bat_offset = rd_be64(h + 16);
    s->bat_size = (uint64_t)rd_be32(h + 28) * 4;
    if (s->bat_size / 4 * img->block_size < img->size || !in_range(s->bat_offset, s->bat_size, img->src->size))
        return WVD_ECORRUPT;
    s->tables_end = WVD_MAX(s->bat_offset + s->bat_size, header + DYN_HEADER_SIZE);
    if (s->type == TYPE_DIFFERENCING) {
        r = read_parent(img, h);
        if (!r)
            r = wvd_cache_init(&s->bitmap, img, BITMAP_CACHE_UNIT, bitmap_read);
        if (r)
            return r;
    }
    return wvd_cache_init(&s->bat, img, BAT_CACHE_UNIT, bat_read);
}

/*
 * A power cut while the file got longer has taken the footer: write it again, from its copy. It goes to the end of the file, but
 * not into a block. A block that is not there in full is not for us to repair.
 */
static int repair_end(wvd_image *img)
{
    vhd_state *s = img->priv;
    uint64_t end = (s->tables_end + 511) & ~511ull, at = ((img->src->size + 511) & ~511ull) - FOOTER_SIZE;
    int r = WVD_OK;

    for (uint64_t i = 0; !r && i < s->bat_size / 4; i++) {
        const uint8_t *e = NULL;

        r = wvd_cache_get(&s->bat, i * 4, 4, &e);
        if (!r && rd_be32(e) != BAT_UNUSED)
            end = WVD_MAX(end, (uint64_t)rd_be32(e) * 512 + s->bitmap_size + img->block_size);
    }
    if (!r && end > img->src->size)
        r = WVD_EROFS;
    at = WVD_MAX(at, end);
    if (!r && at + FOOTER_SIZE > img->src->size)
        r = wvd_src_grow(img->src, at + FOOTER_SIZE);
    if (!r)
        r = wvd_meta_write(img, at, s->footer, FOOTER_SIZE);
    if (!r)
        r = wvd_meta_flush(img);
    if (!r)
        img->dirty = false;
    return r;
}

static int vhd_open(wvd_image *img)
{
    uint8_t f[FOOTER_SIZE];
    vhd_state *s;
    uint64_t sectors, chs;
    int r;

    s = img->priv = wvd_alloc(sizeof(*s));
    if (!s)
        return WVD_ENOMEM;
    r = find_footer(img->src, f, &img->dirty);
    if (r)
        return r;
    memcpy(s->footer, f, sizeof(s->footer));
    memcpy(img->id, f + 68, 16);

    /*
     * Virtual PC and old QEMU show the size of the CHS geometry, everyone else the size field. At the
     * largest geometry the size field is right for all of them.
     */
    chs = (uint64_t)rd_be16(f + 56) * f[58] * f[59];
    sectors = rd_be64(f + 48) / 512;
    if ((!memcmp(f + 28, "vpc ", 4) || !memcmp(f + 28, "qemu", 4)) && chs != CHS_MAX_SECTORS)
        sectors = chs;
    if (sectors > MAX_SECTORS)
        return WVD_ECORRUPT;
    img->size = sectors * 512;

    s->type = rd_be32(f + 60);
    switch (s->type) {
    case TYPE_FIXED:
        if (img->writable && img->src->size % 512)
            return WVD_EROFS;
        return img->size <= img->src->size - FOOTER_SIZE ? WVD_OK : WVD_ECORRUPT;
    case TYPE_DYNAMIC:
    case TYPE_DIFFERENCING:
        r = open_dynamic(img, s, rd_be64(f + 16));
        if (!r && img->writable && !(s->marked = wvd_alloc((size_t)(img->size / img->block_size / 8 + 1))))
            r = WVD_ENOMEM;
        if (!r && img->writable && (img->dirty || img->src->size % 512))
            r = repair_end(img);
        return r;
    default:
        return WVD_ECORRUPT;
    }
}

static void vhd_close(wvd_image *img)
{
    vhd_state *s = img->priv;

    if (s) {
        wvd_cache_free(&s->bat);
        wvd_cache_free(&s->bitmap);
        wvd_free(s->marked);
    }
    wvd_free(s);
}

static bool is_marked(const vhd_state *s, uint32_t block) { return s->marked[block >> 3] >> (block & 7) & 1; }
static void set_marked(vhd_state *s, uint32_t block) { s->marked[block >> 3] |= (uint8_t)(1u << (block & 7)); }

static int vhd_map(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    vhd_state *s = img->priv;
    uint32_t in = (uint32_t)(offset & (img->block_size - 1));
    const uint8_t *e;
    uint64_t data;
    int r;

    if (s->type == TYPE_FIXED) {
        m->type = WVD_MAP_DATA;
        m->offset = offset;
        return WVD_OK;
    }
    m->length = WVD_MIN(m->length, (uint64_t)img->block_size - in);
    r = wvd_cache_get(&s->bat, offset / img->block_size * 4, 4, &e);
    if (r)
        return r;
    if (rd_be32(e) == BAT_UNUSED) {
        m->type = WVD_MAP_NONE;
        return WVD_OK;
    }
    /* Without a parent, a sector not marked in the bitmap was never written and holds zeros. */
    data = (uint64_t)rd_be32(e) * 512 + s->bitmap_size;
    if (!in_range(data, img->block_size, img->src->size))
        return WVD_ECORRUPT;
    m->type = WVD_MAP_DATA;
    m->offset = data + in;
    if (s->type == TYPE_DIFFERENCING) {
        uint32_t sector = in / 512, n = 0, want = (uint32_t)((in % 512 + m->length + 511) / 512);
        uint64_t bitmap = data - s->bitmap_size;
        bool here = false;

        /* As far as the sectors come from the same image. */
        do {
            bool bit;

            r = wvd_cache_get(&s->bitmap, bitmap + (sector + n) / 8, 1, &e);
            if (r)
                return r;
            bit = *e & (0x80 >> (sector + n) % 8);
            if (n && bit != here)
                break;
            here = bit;
        } while (++n < want);
        m->length = WVD_MIN(m->length, (uint64_t)n * 512 - in % 512);
        if (!here)
            m->type = WVD_MAP_NONE;
    }
    return WVD_OK;
}

/*
 * A new block goes to where the footer is or a bit further, and the footer moves behind it. Until the BAT names the block, a power cut
 * costs nothing: the footer is at the end, or its copy at the start serves.
 */
static int add_block(wvd_image *img, uint32_t block)
{
    vhd_state *s = img->priv;
    /* The data begins at a multiple of 4 KiB, so that requests can go to the disk as they are. */
    uint64_t at = ((img->src->size - FOOTER_SIZE + s->bitmap_size + 4095) & ~4095ull) - s->bitmap_size;
    uint64_t end = at + s->bitmap_size + img->block_size;
    uint8_t e[4];
    int r;

    if (at / 512 >= BAT_UNUSED)
        return WVD_ENOSPC;
    r = wvd_src_grow(img->src, end + FOOTER_SIZE);
    if (!r)
        r = wvd_meta_write(img, end, s->footer, FOOTER_SIZE);
    if (!r)
        r = wvd_meta_flush(img);
    for (uint32_t i = 0; !r && i < s->bitmap_size; i += 512) {
        uint8_t ones[512];

        /* In a differencing image the sectors are the parent's until they are written. */
        memset(ones, s->type == TYPE_DIFFERENCING ? 0 : 0xff, sizeof(ones));
        r = wvd_src_write(img->src, at + i, ones, sizeof(ones));
        if (!r && s->type == TYPE_DIFFERENCING)
            wvd_cache_update(&s->bitmap, at + i, ones, sizeof(ones));
    }
    if (!r)
        r = wvd_meta_flush(img);
    if (r)
        return r;
    wr_be32(e, (uint32_t)(at / 512));
    r = wvd_meta_write(img, s->bat_offset + (uint64_t)block * 4, e, 4);
    if (!r) {
        wvd_cache_update(&s->bat, (uint64_t)block * 4, e, 4);
        set_marked(s, block);
    }
    return r;
}

/* Whole sectors inside one block. The data goes first: once its bit is set, a sector must not show anything else. */
static int write_difference(wvd_image *img, uint64_t offset, const void *buf, size_t *len)
{
    vhd_state *s = img->priv;
    uint32_t block = (uint32_t)(offset / img->block_size), in = (uint32_t)(offset & (img->block_size - 1));
    uint32_t first = in / 512, count, from, to;
    uint64_t data;
    const uint8_t *e = NULL;
    bool missing = false;
    int r = wvd_cache_get(&s->bat, (uint64_t)block * 4, 4, &e);

    if (!r && rd_be32(e) == BAT_UNUSED) {
        r = add_block(img, block);
        if (!r)
            r = wvd_cache_get(&s->bat, (uint64_t)block * 4, 4, &e);
    }
    if (r)
        return r;
    data = (uint64_t)rd_be32(e) * 512 + s->bitmap_size;
    if (!in_range(data, img->block_size, img->src->size))
        return WVD_ECORRUPT;
    *len = (size_t)WVD_MIN((uint64_t)*len, (uint64_t)img->block_size - in);
    count = (uint32_t)(*len / 512);
    r = wvd_src_write(img->src, data + in, buf, *len);
    for (uint32_t i = first; !r && !missing && i < first + count; i++) {
        r = wvd_cache_get(&s->bitmap, data - s->bitmap_size + i / 8, 1, &e);
        missing = !r && !(*e & (0x80 >> i % 8));
    }
    if (r || !missing)
        return r;
    r = wvd_meta_flush(img);
    from = first / 8 & ~511u;
    to = ((first + count - 1) / 8 | 511) + 1;
    for (uint32_t at = from; !r && at < to; at += 512) {
        uint8_t bits[512];

        r = wvd_cache_get(&s->bitmap, data - s->bitmap_size + at, 512, &e);
        if (r)
            break;
        memcpy(bits, e, sizeof(bits));
        for (uint32_t i = WVD_MAX(first, at * 8); i < WVD_MIN(first + count, (at + 512) * 8); i++)
            bits[i / 8 - at] |= (uint8_t)(0x80 >> i % 8);
        r = wvd_meta_write(img, data - s->bitmap_size + at, bits, sizeof(bits));
        if (!r)
            wvd_cache_update(&s->bitmap, data - s->bitmap_size + at, bits, sizeof(bits));
    }
    return r;
}

static int vhd_in_place(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    vhd_state *s = img->priv;
    int r = vhd_map(img, offset, m);

    /* vhd_write looks after the sector bitmap. */
    if (!r && (s->type == TYPE_DIFFERENCING || (s->type == TYPE_DYNAMIC && !is_marked(s, (uint32_t)(offset / img->block_size)))))
        m->type = WVD_MAP_INDIRECT;
    return r;
}

static int vhd_write(wvd_image *img, uint64_t offset, const void *buf, size_t *len)
{
    vhd_state *s = img->priv;
    wvd_map_result m = { .length = *len };
    int r;

    if (s->type == TYPE_DIFFERENCING)
        return write_difference(img, offset, buf, len);
    r = vhd_map(img, offset, &m);

    if (!r && m.type == WVD_MAP_NONE) {
        r = add_block(img, (uint32_t)(offset / img->block_size));
        if (!r)
            r = vhd_map(img, offset, &m);
    }
    if (r)
        return r;
    /* Blocks of other writers may have sectors that are not marked as present. */
    if (s->type == TYPE_DYNAMIC && !is_marked(s, (uint32_t)(offset / img->block_size))) {
        uint64_t bitmap = m.offset - offset % img->block_size - s->bitmap_size;
        uint8_t ones[512];

        memset(ones, 0xff, sizeof(ones));
        for (uint32_t i = 0; !r && i < s->bitmap_size; i += 512)
            r = wvd_src_write(img->src, bitmap + i, ones, sizeof(ones));
        if (r)
            return r;
        set_marked(s, (uint32_t)(offset / img->block_size));
    }
    *len = (size_t)m.length;
    return wvd_src_write(img->src, m.offset, buf, *len);
}

/* ---- for compact.c; an item is an entry of the BAT, its place that of the bitmap in front of the block ---- */

static uint64_t vhd_item_of(wvd_image *img, uint64_t block) { (void)img; return block; }
static uint64_t vhd_item_count(wvd_image *img) { return (img->size - 1) / img->block_size + 1; }

static int vhd_item(wvd_image *img, uint64_t index, uint64_t *pos, uint32_t *size)
{
    vhd_state *s = img->priv;
    const uint8_t *e;
    int r = wvd_cache_get(&s->bat, index * 4, 4, &e);

    if (r)
        return r;
    *size = s->bitmap_size + img->block_size;
    *pos = rd_be32(e) == BAT_UNUSED ? 0 : (uint64_t)rd_be32(e) * 512;
    return *pos && !in_range(*pos, *size, img->src->size) ? WVD_ECORRUPT : WVD_OK;
}

static int vhd_has_block(wvd_image *img, uint64_t block, bool *there)
{
    uint64_t pos;
    uint32_t size;
    int r = vhd_item(img, block, &pos, &size);

    *there = !r && pos;
    return r;
}

static int vhd_set_items(wvd_image *img, const uint64_t *index, const uint64_t *pos, uint32_t count)
{
    vhd_state *s = img->priv;
    int r = wvd_meta_flush(img);

    for (uint32_t i = 0; !r && i < count; i++) {
        uint8_t e[4];

        wr_be32(e, pos ? (uint32_t)(pos[i] / 512) : BAT_UNUSED);
        r = wvd_meta_write(img, s->bat_offset + index[i] * 4, e, 4);
        if (r)
            break;
        wvd_cache_update(&s->bat, index[i] * 4, e, 4);
        if (!pos)
            s->marked[index[i] >> 3] &= (uint8_t)~(1u << (index[i] & 7));
    }
    if (s->type == TYPE_DIFFERENCING)   /* it goes by places */
        memset(s->bitmap.slot, 0, sizeof(s->bitmap.slot));
    return r ? r : wvd_meta_flush(img);
}

/* The footer goes there when there is no block. */
static uint64_t vhd_item_floor(wvd_image *img) { return (((vhd_state *)img->priv)->tables_end + 511) & ~511ull; }

static uint64_t vhd_item_place(wvd_image *img, uint64_t from, uint32_t size)
{
    uint32_t bitmap = ((vhd_state *)img->priv)->bitmap_size;

    (void)size;
    return ((from + bitmap + 4095) & ~4095ull) - bitmap;
}

/* There is a footer at the end of the file at any time. */
static int vhd_cut(wvd_image *img, uint64_t end)
{
    int r = WVD_OK;

    if (end + FOOTER_SIZE < img->src->size) {
        r = wvd_meta_write(img, end, ((vhd_state *)img->priv)->footer, FOOTER_SIZE);
        if (!r)
            r = wvd_meta_flush(img);
        if (!r)
            r = wvd_src_shrink(img->src, end + FOOTER_SIZE);
    }
    return r;
}

const wvd_format wvd_format_vhd = {
    .name = "vhd",
    .probe = vhd_probe,
    .open = vhd_open,
    .close = vhd_close,
    .map = vhd_map,
    .in_place = vhd_in_place,
    .write = vhd_write,
    .has_block = vhd_has_block,
    .item_of = vhd_item_of,
    .item_count = vhd_item_count,
    .item = vhd_item,
    .set_items = vhd_set_items,
    .item_floor = vhd_item_floor,
    .item_place = vhd_item_place,
    .cut = vhd_cut,
};
