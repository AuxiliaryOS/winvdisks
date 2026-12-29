/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NTFS 3.x. Layout as in external/ntfs-3g/include/ntfs-3g/layout.h and auxos kernel/fs/ntfs (8d847bc58b).
 *
 * A journal that was not closed cleanly is refused, as nothing here can replay it: let Windows mount the volume.
 */
#include "wvd_int.h"
#include "wvd_fs.h"

#define AT_LIST 0x20u
#define AT_VOLUME_INFORMATION 0x70u
#define AT_DATA 0x80u
#define AT_INDEX_ROOT 0x90u
#define AT_INDEX_ALLOCATION 0xA0u
#define AT_BITMAP 0xB0u
#define AT_REPARSE 0xC0u
#define AT_END 0xFFFFFFFFu
#define MREF(x) ((x) & 0xFFFFFFFFFFFFull)
#define MAX_LIST (256u * 1024u)
#define MAX_BITMAP (1u << 20)           /* directories of 32 GiB */

enum { MFT_MFT = 0, MFT_LOGFILE = 2, MFT_VOLUME = 3, MFT_ROOT = 5 };

typedef struct ntfs {
    wvd_source *dev;
    uint32_t cluster_size, record_size;
    uint64_t clusters;
    wvd_fs_map mft;
    uint16_t name[256];
    uint32_t want;
    uint8_t *rec;                       /* the base record of what is looked at ... */
    uint64_t rec_no;                    /* ... and its number */
    uint8_t *ext;                       /* an extension record of it */
    uint8_t *block;                     /* 64 KiB: index blocks */
} ntfs;

static bool ntfs_probe(wvd_source *dev)
{
    uint8_t b[16];

    return !wvd_src_read(dev, 0, b, sizeof(b)) && !memcmp(b + 3, "NTFS    ", 8);
}

/* The last two bytes of every 512 were swapped for a counter, which must be the same everywhere. */
static int fixup(uint8_t *p, uint32_t size, const char *magic)
{
    uint32_t at = rd_le16(p + 4), n = rd_le16(p + 6);

    if (memcmp(p, magic, 4) || n != size / 512 + 1 || at % 2 || at + n * 2 > 510)
        return WVD_ECORRUPT;
    for (uint32_t i = 1; i < n; i++) {
        uint8_t *tail = p + i * 512 - 2;

        if (memcmp(tail, p + at, 2))
            return WVD_ECORRUPT;
        memcpy(tail, p + at + i * 2, 2);
    }
    return WVD_OK;
}

static int check_record(ntfs *f, uint8_t *p)
{
    int r = fixup(p, f->record_size, "FILE");

    if (r)
        return r;
    return (rd_le16(p + 22) & 1) && rd_le32(p + 24) <= f->record_size ? WVD_OK : WVD_ECORRUPT;
}

static int read_record(ntfs *f, uint64_t ref, uint8_t *p)
{
    uint64_t n = MREF(ref);
    int r;

    if (n >= f->mft.size / f->record_size)
        return WVD_ECORRUPT;
    r = wvd_fs_map_read(f->dev, &f->mft, n * f->record_size, p, f->record_size);
    if (!r)
        r = check_record(f, p);
    if (p == f->rec)
        f->rec_no = n;
    if (!r && ref >> 48 && ref >> 48 != rd_le16(p + 16))
        r = WVD_ECORRUPT;               /* the record belongs to another file by now */
    return r;
}

/* name: ASCII, "" for the attribute without one */
static bool name_is(const uint8_t *units, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!name[i] || rd_le16(units + i * 2) != (uint8_t)name[i])
            return false;
    return !name[n];
}

/* The attribute in record p, with its header checked; NULL: none. lowest: for the parts of a split one. */
static const uint8_t *find_attr(const ntfs *f, const uint8_t *p, uint32_t type, const char *name, uint64_t lowest)
{
    uint32_t at = rd_le16(p + 20), used = WVD_MIN(rd_le32(p + 24), f->record_size);

    while (at % 8 == 0 && at + 24 <= used && rd_le32(p + at) != AT_END) {
        const uint8_t *a = p + at;
        uint32_t len = rd_le32(a + 4), n = a[9], name_at = rd_le16(a + 10);

        if (len < 24 || len > used - at || (a[8] && len < 64) || (n && name_at + n * 2 > len))
            return NULL;
        if (rd_le32(a) == type && name_is(a + name_at, n, name) && (a[8] ? rd_le64(a + 16) : 0) == lowest)
            return a;
        at += len;
    }
    return NULL;
}

static const uint8_t *resident(const uint8_t *a, uint32_t *len)
{
    uint32_t at = rd_le16(a + 20);

    *len = rd_le32(a + 16);
    return !a[8] && in_range(at, *len, rd_le32(a + 4)) ? a + at : NULL;
}

/* Add the runs of one part of an attribute. What lies behind valid has no data yet. */
static int add_runs(ntfs *f, const uint8_t *a, uint64_t valid, uint64_t *next, wvd_fs_map *map)
{
    uint32_t len = rd_le32(a + 4), at = rd_le16(a + 32);
    uint64_t vcn = rd_le64(a + 16);
    int64_t lcn = 0;

    if (vcn != *next)
        return WVD_ECORRUPT;
    while (at < len && a[at]) {
        uint32_t nl = a[at] & 15, no = a[at] >> 4;
        uint64_t count = 0, from, bytes, split;
        int64_t delta = 0;
        int r = WVD_OK;

        if (!nl || nl > 8 || no > 8 || nl + no >= len - at)
            return WVD_ECORRUPT;
        for (uint32_t i = 0; i < nl; i++)
            count |= (uint64_t)a[at + 1 + i] << (8 * i);
        for (uint32_t i = 0; i < no; i++)
            delta |= (int64_t)((uint64_t)a[at + 1 + nl + i] << (8 * i));
        if (no && no < 8 && (a[at + nl + no] & 0x80))
            delta -= (int64_t)1 << (8 * no);
        at += 1 + nl + no;
        if (!count || count > (uint64_t)INT64_MAX / f->cluster_size || vcn > (uint64_t)INT64_MAX / f->cluster_size - count)
            return WVD_ECORRUPT;
        if (no) {
            lcn = (int64_t)((uint64_t)lcn + (uint64_t)delta);
            if (lcn < 0 || !in_range((uint64_t)lcn, count, f->clusters))
                return WVD_ECORRUPT;
            from = vcn * f->cluster_size;
            bytes = count * f->cluster_size;
            split = valid <= from ? 0 : WVD_MIN(valid - from, bytes);
            r = wvd_fs_map_add(f->dev, map, from, (uint64_t)lcn * f->cluster_size, split, false);
            if (!r)
                r = wvd_fs_map_add(f->dev, map, from + split, (uint64_t)lcn * f->cluster_size + split, bytes - split, true);
        }
        if (r)
            return r;
        vcn += count;
    }
    *next = vcn;
    return WVD_OK;
}

/* All of a nonresident attribute of the record in f->rec. Compressed and encrypted ones are refused. */
static int map_attr(ntfs *f, uint32_t type, const char *name, wvd_fs_map *map)
{
    const uint8_t *a = find_attr(f, f->rec, AT_LIST, "", 0), *v;
    uint64_t next = 0, valid = 0, size = 0;
    uint8_t *list = NULL;
    uint32_t len = 0;
    int r = WVD_OK;

    if (a) {
        if (a[8]) {
            wvd_fs_map m = { 0 };
            uint64_t n = 0;

            m.size = rd_le64(a + 48);
            if (m.size > MAX_LIST || !m.size)
                return WVD_EUNSUPP;
            len = (uint32_t)m.size;
            r = add_runs(f, a, rd_le64(a + 56), &n, &m);
            list = r ? NULL : wvd_alloc(len);
            if (!r)
                r = list ? wvd_fs_map_read(f->dev, &m, 0, list, len) : WVD_ENOMEM;
            wvd_fs_map_free(&m);
        } else {
            v = resident(a, &len);
            if (!v || !len)
                return WVD_ECORRUPT;
            list = wvd_alloc(len);
            if (!list)
                return WVD_ENOMEM;
            memcpy(list, v, len);
        }
    }
    for (uint32_t at = 0; !r; ) {
        const uint8_t *rec = f->rec, *e;

        if (list) {                     /* the next entry for this attribute */
            if (at + 26 > len)
                break;
            e = list + at;
            if (rd_le16(e + 4) < 26 || rd_le16(e + 4) > len - at || e[7] + e[6] * 2u > rd_le16(e + 4)) {
                r = WVD_ECORRUPT;
                break;
            }
            at += rd_le16(e + 4);
            /* As in ntfs_map, for a reparse point that is not in the base record */
            if (type == AT_DATA && rd_le32(e) == AT_REPARSE) {
                r = WVD_EUNSUPP;
                break;
            }
            if (rd_le32(e) != type || !name_is(e + e[7], e[6], name))
                continue;
            if (rd_le64(e + 8) != next) {
                r = WVD_ECORRUPT;
                break;
            }
            if (MREF(rd_le64(e + 16)) != f->rec_no) {
                r = read_record(f, rd_le64(e + 16), f->ext);
                rec = f->ext;
            }
        }
        a = r ? NULL : find_attr(f, rec, type, name, next);
        if (!r && !a)
            r = list ? WVD_ECORRUPT : WVD_ENOENT;
        if (!r && !a[8])
            r = WVD_EUNSUPP;            /* small enough to be inside the record */
        if (!r && !next) {
            if (rd_le16(a + 12) & 0x40FF)
                r = WVD_EUNSUPP;
            size = rd_le64(a + 48);
            valid = WVD_MIN(rd_le64(a + 56), size);
        }
        if (!r)
            r = add_runs(f, a, valid, &next, map);
        if (!list)
            break;
    }
    wvd_free(list);
    if (!r && (!next || size > next * f->cluster_size))
        r = next ? WVD_ECORRUPT : WVD_ENOENT;
    if (!r)
        map->size = size;
    return r;
}

/* Does the journal say that nothing is left to do? */
static int check_journal(ntfs *f)
{
    wvd_fs_map m = { 0 };
    bool erased = true, clean = false;
    uint32_t page = 4096;
    int r = read_record(f, MFT_LOGFILE, f->rec);

    if (!r)
        r = map_attr(f, AT_DATA, "", &m);
    /* Two restart pages: the one written last counts, so both have to be clean. */
    for (int i = 0; !r && i < 2; i++) {
        uint8_t *p = f->block;
        uint32_t area;

        r = (uint64_t)page * i + 4096 > m.size ? WVD_ECORRUPT : wvd_fs_map_read(f->dev, &m, (uint64_t)page * i, p, 4096);
        if (r)
            break;
        for (uint32_t k = 0; erased && k < 4096; k++)
            erased = p[k] == 0xFF;
        if (erased)                     /* reset by a formatter or a repair tool */
            continue;
        area = rd_le16(p + 24);
        if (memcmp(p, "RSTR", 4) || area + 16 > 510) {
            /* The second page may never have been written. CHKD: it was, and chkdsk has been at it. */
            clean = clean && i && memcmp(p, "RSTR", 4) && memcmp(p, "CHKD", 4);
            break;
        }
        if (!i && is_pow2(rd_le32(p + 16)) && rd_le32(p + 16) >= 512 && rd_le32(p + 16) <= 65536)
            page = rd_le32(p + 16);
        clean = rd_le16(p + area + 12) == 0xFFFF || (rd_le16(p + area + 14) & 2);
        if (!clean)
            break;
    }
    wvd_fs_map_free(&m);
    return r ? r : erased || clean ? WVD_OK : WVD_EUNSUPP;
}

static int ntfs_lookup(void *fs, const wvd_fs_node *dir, const char *name, size_t len, wvd_fs_node *out);
static int ntfs_map(void *fs, const wvd_fs_node *node, wvd_fs_map *map);

/* Windows sleeps, and will go on with what it remembers of this volume. */
static int hibernated(ntfs *f, const wvd_fs_node *root, bool *yes)
{
    wvd_fs_node node;
    wvd_fs_map m = { 0 };
    uint8_t h[4] = { 0 };
    int r = ntfs_lookup(f, root, "hiberfil.sys", 12, &node);

    *yes = false;
    if (r)
        return r == WVD_ENOENT ? WVD_OK : r;
    r = ntfs_map(f, &node, &m);
    if (!r && m.size >= 4)
        r = wvd_fs_map_read(f->dev, &m, 0, h, 4);
    wvd_fs_map_free(&m);
    *yes = r || rd_le32(h);
    return r == WVD_EUNSUPP || r == WVD_ENOENT ? WVD_OK : r;
}

static int ntfs_mount(wvd_source *dev, void **fs, wvd_fs_node *root, bool *writable)
{
    ntfs *f = *fs = wvd_alloc(sizeof(*f));
    uint32_t bps, spc;
    uint64_t mft, next = 0;
    wvd_fs_map m = { 0 };
    const uint8_t *a, *v;
    uint8_t b[512];
    bool sleeping;
    int r;

    if (!f)
        return WVD_ENOMEM;
    f->dev = dev;
    f->block = wvd_alloc(65536);
    if (!f->block)
        return WVD_ENOMEM;
    r = wvd_src_read(dev, 0, b, sizeof(b));
    if (r)
        return r;
    bps = rd_le16(b + 11);
    spc = b[13] > 128 ? (256u - b[13] < 16 ? 1u << (256 - b[13]) : 0) : b[13];
    if (memcmp(b + 3, "NTFS    ", 8) || !is_pow2(bps) || bps < 512 || bps > 4096 || !is_pow2(spc) || bps * spc > 2u << 20)
        return WVD_ECORRUPT;
    f->cluster_size = bps * spc;
    f->clusters = rd_le64(b + 40) / spc;
    if (!f->clusters || f->clusters > dev->size / f->cluster_size)
        return WVD_ECORRUPT;
    if (b[64] < 128)
        f->record_size = b[64] <= 65536 / f->cluster_size ? b[64] * f->cluster_size : 0;
    else
        f->record_size = 256u - b[64] <= 16 ? 1u << (256 - b[64]) : 0;
    if (!is_pow2(f->record_size) || f->record_size < 512 || f->record_size > 65536)
        return WVD_ECORRUPT;
    f->rec = wvd_alloc(f->record_size);
    f->ext = wvd_alloc(f->record_size);
    if (!f->rec || !f->ext)
        return WVD_ENOMEM;

    /* The first part of the MFT names the places of the others. */
    mft = rd_le64(b + 48);
    if (mft >= f->clusters)
        return WVD_ECORRUPT;
    r = wvd_src_read(dev, mft * f->cluster_size, f->rec, f->record_size);
    if (!r)
        r = check_record(f, f->rec);
    a = r ? NULL : find_attr(f, f->rec, AT_DATA, "", 0);
    if (!r && (!a || !a[8]))
        r = WVD_ECORRUPT;
    if (r)
        return r;
    f->mft.size = rd_le64(a + 48);
    r = add_runs(f, a, UINT64_MAX, &next, &f->mft);
    if (!r && find_attr(f, f->rec, AT_LIST, "", 0)) {
        f->mft.size = WVD_MIN(f->mft.size, next * f->cluster_size);
        r = map_attr(f, AT_DATA, "", &m);
        if (r) {
            wvd_fs_map_free(&m);
        } else {
            wvd_fs_map_free(&f->mft);
            f->mft = m;
        }
    }
    if (!r)
        r = check_journal(f);
    if (!r)
        r = read_record(f, MFT_VOLUME, f->rec);
    if (r)
        return r;
    a = find_attr(f, f->rec, AT_VOLUME_INFORMATION, "", 0);
    v = a ? resident(a, &bps) : NULL;
    if (!v || bps < 12)
        return WVD_ECORRUPT;
    if (v[8] != 3)
        return WVD_EUNSUPP;
    root->id = MFT_ROOT;
    root->dir = true;
    *writable = !rd_le16(v + 10);
    if (*writable) {
        r = hibernated(f, root, &sleeping);
        *writable = !sleeping;
    }
    return r;
}

static void ntfs_unmount(void *fs)
{
    ntfs *f = fs;

    wvd_fs_map_free(&f->mft);
    wvd_free(f->rec);
    wvd_free(f->ext);
    wvd_free(f->block);
    wvd_free(f);
}

static int ntfs_map(void *fs, const wvd_fs_node *node, wvd_fs_map *map)
{
    ntfs *f = fs;
    int r = read_record(f, node->id, f->rec);

    if (r)
        return r;
    /* With a reparse point, what looks like a hole may be stored elsewhere. */
    if (find_attr(f, f->rec, AT_REPARSE, "", 0))
        return WVD_EUNSUPP;
    r = map_attr(f, AT_DATA, "", map);
    return r == WVD_ENOENT ? WVD_EUNSUPP : r;
}

/* The name as it is spelled wins. Otherwise one that differs in case only, if all such names are of one file. */
typedef struct match {
    uint64_t exact;                     /* 0: none */
    uint64_t folded;
    bool several;                       /* several files differ from the name in case only */
} match;

static bool name_exact(const ntfs *f, const uint8_t *units)
{
    for (uint32_t i = 0; i < f->want; i++)
        if (rd_le16(units + i * 2) != f->name[i])
            return false;
    return true;
}

/* The entries of one index node, whose header is at p. */
static int scan_index(const ntfs *f, const uint8_t *p, uint32_t len, match *m)
{
    uint32_t at = rd_le32(p), end = rd_le32(p + 4);

    if (len < 16 || end > len)
        return WVD_ECORRUPT;
    while (at % 8 == 0 && at <= end && end - at >= 16) {
        const uint8_t *e = p + at;
        uint32_t n = rd_le16(e + 8), key = rd_le16(e + 10);

        if (rd_le16(e + 12) & 2)
            return WVD_OK;
        if (n < 16 || n > end - at || key < 66 || key + 16 > n || 66 + e[16 + 64] * 2u > key)
            return WVD_ECORRUPT;
        if (e[16 + 64] == f->want && wvd_fs_name_equal(f->name, e + 16 + 66, f->want)) {
            if (name_exact(f, e + 16 + 66)) {
                m->exact = rd_le64(e);
                return WVD_OK;
            }
            m->several = m->several || (m->folded && m->folded != rd_le64(e));
            m->folded = rd_le64(e);
        }
        at += n;
    }
    return WVD_ECORRUPT;
}

/* The index blocks in use. */
static int scan_blocks(ntfs *f, uint32_t block_size, match *found)
{
    const uint8_t *a = find_attr(f, f->rec, AT_BITMAP, "$I30", 0), *v = NULL;
    wvd_fs_map m = { 0 }, bits = { 0 };
    uint8_t *bitmap = NULL;
    uint32_t len = 0;
    int r;

    if (a && !a[8]) {
        v = resident(a, &len);
        r = v ? WVD_OK : WVD_ECORRUPT;
    } else {
        r = map_attr(f, AT_BITMAP, "$I30", &bits);
        if (!r && bits.size > MAX_BITMAP)
            r = WVD_EUNSUPP;
        len = (uint32_t)bits.size;
    }
    if (!r && len) {
        bitmap = wvd_alloc(len);
        r = bitmap ? WVD_OK : WVD_ENOMEM;
        if (!r && v)
            memcpy(bitmap, v, len);
        else if (!r)
            r = wvd_fs_map_read(f->dev, &bits, 0, bitmap, len);
    }
    if (!r)
        r = map_attr(f, AT_INDEX_ALLOCATION, "$I30", &m);
    for (uint64_t i = 0; !r && !found->exact && i < m.size / block_size && i / 8 < len; i++) {
        if (!(bitmap[i / 8] >> (i % 8) & 1))
            continue;
        r = wvd_fs_map_read(f->dev, &m, i * block_size, f->block, block_size);
        if (!r)
            r = fixup(f->block, block_size, "INDX");
        if (!r)
            r = scan_index(f, f->block + 24, block_size - 24, found);
    }
    wvd_fs_map_free(&m);
    wvd_fs_map_free(&bits);
    wvd_free(bitmap);
    return r;
}

static int ntfs_lookup(void *fs, const wvd_fs_node *dir, const char *name, size_t len, wvd_fs_node *out)
{
    ntfs *f = fs;
    const uint8_t *a, *v;
    uint32_t n = 0, block_size;
    uint64_t ref = 0;
    match found = { 0 };
    int r;

    f->want = wvd_fs_utf16(name, len, f->name, 256);
    if (!f->want)
        return WVD_ENOENT;
    r = read_record(f, dir->id, f->rec);
    if (r)
        return r;
    if (find_attr(f, f->rec, AT_REPARSE, "", 0))
        return WVD_EUNSUPP;             /* a mount point */
    a = find_attr(f, f->rec, AT_INDEX_ROOT, "$I30", 0);
    if (!a && find_attr(f, f->rec, AT_LIST, "", 0))
        return WVD_EUNSUPP;             /* the root of the index moved out of the base record */
    v = a ? resident(a, &n) : NULL;
    if (!v || n < 32)
        return WVD_ECORRUPT;
    block_size = rd_le32(v + 8);
    r = scan_index(f, v + 16, n - 16, &found);
    if (!r && !found.exact && (v[28] & 1))
        r = is_pow2(block_size) && block_size >= 512 && block_size <= 65536 ? scan_blocks(f, block_size, &found) : WVD_ECORRUPT;
    ref = found.exact ? found.exact : found.several ? 0 : found.folded;
    if (!r && !ref)
        r = WVD_ENOENT;
    if (!r)
        r = read_record(f, ref, f->rec);
    if (!r) {
        out->id = ref;
        out->dir = rd_le16(f->rec + 22) & 2;
        out->size = 0;                  /* map says it */
    }
    return r;
}

const wvd_fs_driver wvd_fs_ntfs = {
    .name = "ntfs",
    .probe = ntfs_probe,
    .mount = ntfs_mount,
    .unmount = ntfs_unmount,
    .lookup = ntfs_lookup,
    .map = ntfs_map,
};
