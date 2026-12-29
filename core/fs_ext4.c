/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ext2, ext3 and ext4: extent trees and block maps, plain directories (an index does not hide any entry from a
 * linear search). Layout as in the kernel's Documentation/filesystems/ext4 and auxos kernel/fs/ext4 (8d847bc58b).
 *
 * After an unclean unmount the metadata on the disk may be old, and the current one is in the journal. The journal is
 * replayed in memory only: metadata is read through a list of the blocks it has. The disk keeps the journal, and the next
 * system that mounts it replays the same blocks. A file with data among those is refused, as that would undo our writes;
 * who opens it for writing has the journal replayed first (fs.c).
 */
#include "wvd_int.h"
#include "wvd_fs.h"

#define INCOMPAT_FILETYPE 0x2u
#define INCOMPAT_RECOVER 0x4u
/* filetype, extents, 64bit, mmp, flex_bg, ea_inode, dirdata, csum_seed, largedir, inline_data, encrypt, casefold */
#define INCOMPAT_KNOWN (0x2u | 0x40u | 0x80u | 0x100u | 0x200u | 0x400u | 0x1000u | 0x2000u | 0x4000u | 0x8000u | \
                        0x10000u | 0x20000u)
/* Every feature with which changing the data of a file in place is fine; not: read-only, shared blocks. */
#define RO_COMPAT_WRITE (0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x40u | 0x100u | 0x200u | 0x400u | 0x2000u | 0x8000u | \
                         0x10000u)
#define FL_ENCRYPT 0x800u
#define FL_EXTENTS 0x80000u
#define FL_VERITY 0x100000u
#define FL_INLINE 0x10000000u
#define FL_CASEFOLD 0x40000000u
#define MAX_DIR_SIZE (256u << 20)
#define ROOT_INO 2u
#define COMPAT_JOURNAL 0x4u
#define JBD_MAGIC 0xC03B3998u
#define JBD_REVOKE 0x1u
#define JBD_64BIT 0x2u
#define JBD_ASYNC 0x4u
#define JBD_CSUM2 0x8u
#define JBD_CSUM3 0x10u
#define JBD_KNOWN (JBD_REVOKE | JBD_64BIT | JBD_ASYNC | JBD_CSUM2 | JBD_CSUM3)     /* not: fast commits */
#define MAX_LOG_ENTRIES (4u << 20)
#define REVOKED UINT64_MAX

/* A block in the journal, or a note that older copies of it are void. */
typedef struct log_entry {
    uint64_t block;
    uint64_t at;                        /* where on the partition the copy is, or REVOKED */
    uint32_t trans;                     /* counted from the first one in the journal */
    bool escaped;                       /* begins with the magic number of the journal, which is left out there */
} log_entry;

typedef struct ext4 {
    wvd_source *dev;
    bool filetype;
    uint32_t block_size;
    uint64_t blocks;
    uint32_t inodes, inodes_per_group, inode_size;
    uint32_t desc_size;
    uint64_t desc;                      /* offset of the group descriptors */
    bool wide;                          /* 64-bit block numbers */
    uint8_t inode[160];
    uint8_t *buf;                       /* a block, for directories */
    wvd_source *meta;                   /* metadata is read from here: dev, or over */
    wvd_source over;                    /* dev with the blocks of the journal */
    log_entry *log;                     /* sorted by block, each once */
    uint32_t logged, log_room;
    bool errors;                        /* the volume has some on record */
    bool csum;                          /* metadata_csum */
    uint32_t seed, inode_seed;          /* of the volume, and of the inode in inode[] */
    uint32_t first_data, blocks_per_group, cluster_shift;
    bool uninit;                        /* group flags mean something */
    struct group *groups;               /* read when the first file is mapped */
    uint32_t clusters_per_group;
    uint8_t uuid[16];
    bool sparse, sparse2;               /* which groups have a copy of the superblock and the descriptors */
    uint32_t backup[2], reserved_gdt;
    uint32_t journal_ino;               /* 0: none of its own */
    wvd_fs_map journal_map;             /* where it is, found with the groups */
    uint32_t group_count, mapped_group; /* the group whose block bitmap is in bitmap[] */
    uint8_t *bitmap;
} ext4;

static bool ext4_probe(wvd_source *dev)
{
    uint8_t m[2];

    return !wvd_src_read(dev, 1024 + 56, m, 2) && rd_le16(m) == 0xEF53;
}

static int read_block(ext4 *f, uint64_t block, void *buf)
{
    if (!block || block >= f->blocks)
        return WVD_ECORRUPT;
    return wvd_src_read(f->meta, block * f->block_size, buf, f->block_size);
}

/* CRC32C as the kernel does it, without the inversions */
static uint32_t jcrc(uint32_t crc, const void *p, size_t len)
{
    return ~wvd_crc32c(~crc, p, len);
}

/* raw: all of the inode; the fields of its checksum are zeros afterwards */
static int check_inode(ext4 *f, uint32_t ino, uint8_t *raw)
{
    uint32_t want, got;
    uint8_t n[4];
    bool wide;

    wr_le32(n, ino);
    f->inode_seed = jcrc(jcrc(f->seed, n, 4), raw + 100, 4);
    wide = f->inode_size > 128 && rd_le16(raw + 128) >= 4;
    want = rd_le16(raw + 124) | (wide ? (uint32_t)rd_le16(raw + 130) << 16 : 0);
    memset(raw + 124, 0, 2);
    if (wide)
        memset(raw + 130, 0, 2);
    got = jcrc(f->inode_seed, raw, f->inode_size);
    return want == (wide ? got : got & 0xFFFF) ? WVD_OK : WVD_ECORRUPT;
}

static int read_inode(ext4 *f, uint64_t ino)
{
    uint8_t d[64] = { 0 };
    uint64_t group = (ino - 1) / f->inodes_per_group, table;
    uint8_t *raw;
    int r;

    if (!ino || ino > f->inodes)
        return WVD_ECORRUPT;
    r = wvd_src_read(f->meta, f->desc + group * f->desc_size, d, f->wide ? 64 : 32);
    if (r)
        return r;
    table = rd_le32(d + 8) | (uint64_t)rd_le32(d + 40) << 32;
    if (!table || table >= f->blocks)
        return WVD_ECORRUPT;
    memset(f->inode, 0, sizeof(f->inode));
    table = table * f->block_size + (ino - 1) % f->inodes_per_group * f->inode_size;
    raw = wvd_alloc(f->inode_size);
    r = raw ? wvd_src_read(f->meta, table, raw, f->inode_size) : WVD_ENOMEM;
    if (!r) {
        memcpy(f->inode, raw, WVD_MIN(f->inode_size, (uint32_t)sizeof(f->inode)));
        if (f->csum)
            r = check_inode(f, (uint32_t)ino, raw);
    }
    wvd_free(raw);
    return r;
}

static void fill_node(const ext4 *f, uint64_t ino, wvd_fs_node *n)
{
    uint32_t type = rd_le16(f->inode) & 0xF000;

    n->id = ino;
    n->dir = type == 0x4000;
    n->size = rd_le32(f->inode + 4) | (type == 0x8000 || type == 0x4000 ? (uint64_t)rd_le32(f->inode + 108) << 32 : 0);
}

static int parse_super(ext4 *f, const uint8_t *s, bool *writable)
{
    uint32_t incompat = rd_le32(s + 96), ro_compat = rd_le32(s + 100), first, log = rd_le32(s + 24);

    if (rd_le16(s + 56) != 0xEF53)
        return WVD_ECORRUPT;
    if (incompat & ~(INCOMPAT_KNOWN | INCOMPAT_RECOVER))        /* also: META_BG */
        return WVD_EUNSUPP;
    if (log > 6)
        return WVD_ECORRUPT;
    f->block_size = 1024u << log;
    f->filetype = incompat & INCOMPAT_FILETYPE;
    f->wide = incompat & 0x80;
    f->blocks = rd_le32(s + 4) | (f->wide ? (uint64_t)rd_le32(s + 336) << 32 : 0);
    f->inodes = rd_le32(s);
    f->inodes_per_group = rd_le32(s + 40);
    f->inode_size = rd_le32(s + 76) ? rd_le16(s + 88) : 128;
    f->desc_size = f->wide ? rd_le16(s + 254) : 32;
    first = rd_le32(s + 20);
    /* Behind the superblock, which is in block 1 of 1 KiB blocks also where the groups start at 0, as with bigalloc */
    f->desc = (uint64_t)(WVD_MAX(first, f->block_size == 1024 ? 1u : 0u) + 1) * f->block_size;
    if (!f->blocks || f->blocks > f->dev->size / f->block_size || !f->inodes_per_group || !is_pow2(f->inode_size) ||
        f->inode_size < 128 || f->inode_size > f->block_size || f->desc_size < (f->wide ? 64u : 32u) ||
        f->desc_size > 1024 || !is_pow2(f->desc_size) || first > 1)
        return WVD_ECORRUPT;
    f->first_data = first;
    f->blocks_per_group = rd_le32(s + 32);
    f->cluster_shift = ro_compat & 0x200u ? rd_le32(s + 28) - log : 0;                  /* bigalloc */
    if (!f->blocks_per_group || f->cluster_shift > 20 || (f->blocks_per_group >> f->cluster_shift) > f->block_size * 8 ||
        (f->blocks - first - 1) / f->blocks_per_group >= 1u << 20)
        return WVD_ECORRUPT;
    f->group_count = (uint32_t)((f->blocks - first - 1) / f->blocks_per_group) + 1;
    f->clusters_per_group = rd_le32(s + 36);
    if (f->clusters_per_group > f->block_size * 8)
        return WVD_ECORRUPT;
    memcpy(f->uuid, s + 104, 16);
    f->sparse = ro_compat & 0x1u;
    f->sparse2 = rd_le32(s + 92) & 0x200u;
    f->backup[0] = rd_le32(s + 588);
    f->backup[1] = rd_le32(s + 592);
    f->reserved_gdt = rd_le32(s + 92) & 0x10u ? rd_le16(s + 206) : 0;                  /* resize_inode */
    f->uninit = ro_compat & (0x10u | 0x400u);                                          /* gdt_csum, metadata_csum */
    f->csum = ro_compat & 0x400u;
    if (f->csum) {
        if (jcrc(~0u, s, 1020) != rd_le32(s + 1020))
            return WVD_ECORRUPT;
        f->seed = incompat & 0x2000u ? rd_le32(s + 624) : jcrc(~0u, s + 104, 16);      /* csum_seed */
    }
    /* What the writer goes by, too: a volume with errors on record is for reading until it was checked. */
    f->errors = f->errors || (rd_le16(s + 58) & 2);
    *writable = !(ro_compat & ~RO_COMPAT_WRITE) && !f->errors;
    return WVD_OK;
}

static int ext4_map(void *fs, const wvd_fs_node *node, wvd_fs_map *map);

/* The entry of the first logged block that is not below block. */
static uint32_t find_logged(const ext4 *f, uint64_t block)
{
    uint32_t lo = 0, hi = f->logged;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (f->log[mid].block < block)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static int over_read(wvd_source *src, uint64_t offset, void *buf, size_t len)
{
    static const uint8_t magic[4] = { 0xC0, 0x3B, 0x39, 0x98 };
    ext4 *f = src->ctx;
    uint8_t *p = buf;

    while (len) {
        uint64_t block = offset / f->block_size;
        uint32_t in = (uint32_t)(offset % f->block_size), i = find_logged(f, block);
        size_t n = WVD_MIN(len, (size_t)(f->block_size - in));
        bool logged = i < f->logged && f->log[i].block == block;
        int r = wvd_src_read(f->dev, logged ? f->log[i].at + in : offset, p, n);

        if (r)
            return r;
        for (size_t k = 0; logged && f->log[i].escaped && in + k < 4 && k < n; k++)
            p[k] = magic[in + k];
        p += n;
        offset += n;
        len -= n;
    }
    return WVD_OK;
}

static int log_add(ext4 *f, uint64_t block, uint64_t at, uint32_t trans, bool escaped)
{
    log_entry *e;

    if (f->logged == f->log_room) {
        uint32_t room = f->log_room ? f->log_room * 2 : 256;

        if (room > MAX_LOG_ENTRIES)
            return WVD_EUNSUPP;
        e = wvd_alloc((size_t)room * sizeof(*e));
        if (!e)
            return WVD_ENOMEM;
        if (f->logged)
            memcpy(e, f->log, (size_t)f->logged * sizeof(*e));
        wvd_free(f->log);
        f->log = e;
        f->log_room = room;
    }
    e = &f->log[f->logged++];
    e->block = block;
    e->at = at;
    e->trans = trans;
    e->escaped = escaped;
    return WVD_OK;
}

/* By block, then by age. A block is not both logged and revoked by one transaction, unless the copy is void. */
static bool log_less(const log_entry *a, const log_entry *b)
{
    if (a->block != b->block)
        return a->block < b->block;
    if (a->trans != b->trans)
        return a->trans < b->trans;
    return a->at < b->at;
}

static void log_sift(log_entry *e, uint32_t i, uint32_t n)
{
    for (uint32_t c; (c = 2 * i + 1) < n; i = c) {
        log_entry t;

        if (c + 1 < n && log_less(&e[c], &e[c + 1]))
            c++;
        if (!log_less(&e[i], &e[c]))
            break;
        t = e[i];
        e[i] = e[c];
        e[c] = t;
    }
}

/* Sort, and keep the last word on each block. */
static void log_finish(ext4 *f)
{
    log_entry *e = f->log;
    uint32_t n = f->logged, kept = 0;

    for (uint32_t i = n / 2; i--;)
        log_sift(e, i, n);
    for (uint32_t i = n; i-- > 1;) {
        log_entry t = e[0];

        e[0] = e[i];
        e[i] = t;
        log_sift(e, 0, i);
    }
    for (uint32_t i = 0; i < n; i++)
        if ((i + 1 == n || e[i + 1].block != e[i].block) && e[i].at != REVOKED)
            e[kept++] = e[i];
    f->logged = kept;
}

typedef struct journal {
    wvd_fs_map map;
    uint8_t *b, *data;                  /* a block each */
    uint32_t size;                      /* of a block */
    uint32_t first, last;               /* the log goes round in these blocks */
    uint32_t features, seed;
} journal;

/* The checksum of a block whose field for it is at off. */
static bool jcrc_ok(const journal *j, uint8_t *b, uint32_t off)
{
    uint32_t want = rd_be32(b + off);
    bool ok;

    if (!(j->features & (JBD_CSUM2 | JBD_CSUM3)))
        return true;
    memset(b + off, 0, 4);
    ok = jcrc(j->seed, b, j->size) == want;
    wr_be32(b + off, want);
    return ok;
}

static uint32_t jnext(const journal *j, uint32_t block)
{
    return block + 1 < j->last ? block + 1 : j->first;
}

/* The blocks that a descriptor names, which follow it. *at: it, then the last of them. bad: one has a wrong checksum. */
static int log_descriptor(ext4 *f, journal *j, uint32_t *at, uint32_t *left, uint32_t sequence, uint32_t trans, bool *bad)
{
    bool v3 = j->features & JBD_CSUM3, wide = j->features & JBD_64BIT;
    uint32_t bytes = v3 ? 16 : 8 + (j->features & JBD_CSUM2 ? 2 : 0) + (wide ? 4 : 0);
    uint32_t end = j->size - (j->features & (JBD_CSUM2 | JBD_CSUM3) ? 4 : 0);

    for (uint32_t pos = 12; pos + bytes <= end;) {
        const uint8_t *t = j->b + pos;
        uint32_t flags = v3 ? rd_be32(t + 4) : rd_be16(t + 6), crc;
        uint64_t block = rd_be32(t) | (wide ? (uint64_t)rd_be32(t + 8) << 32 : 0);
        uint8_t seq[4];
        int r;

        if (!*left)
            return WVD_ECORRUPT;
        --*left;
        *at = jnext(j, *at);
        r = wvd_fs_map_read(f->dev, &j->map, (uint64_t)*at * j->size, j->data, j->size);
        if (r)
            return r;
        if (j->features & (JBD_CSUM2 | JBD_CSUM3)) {
            wr_be32(seq, sequence);
            crc = jcrc(jcrc(j->seed, seq, 4), j->data, j->size);
            if (v3 ? crc != rd_be32(t + 12) : (crc & 0xFFFF) != rd_be16(t + 4))
                *bad = true;
        }
        if (block >= f->blocks)
            *bad = true;
        else if (!(flags & 4)) {        /* not deleted */
            uint64_t phys = 0;

            /* The journal is a file of whole blocks. */
            for (uint32_t i = 0; i < j->map.count && !phys; i++) {
                const wvd_fs_extent *e = &j->map.ext[i];
                uint64_t off = (uint64_t)*at * j->size;

                if (off >= e->logical && off - e->logical < e->length)
                    phys = e->physical + (off - e->logical);
            }
            r = phys ? log_add(f, block, phys, trans, flags & 1) : WVD_ECORRUPT;
            if (r)
                return r;
        }
        pos += bytes + (flags & 2 ? 0 : 16);    /* a UUID, unless it is the same as before */
        if (flags & 8)                  /* the last one */
            break;
    }
    return WVD_OK;
}

static int log_revoke(ext4 *f, journal *j, uint32_t trans, bool *bad)
{
    uint32_t used = rd_be32(j->b + 12), bytes = j->features & JBD_64BIT ? 8 : 4;

    if (used < 16 || used > j->size - (j->features & (JBD_CSUM2 | JBD_CSUM3) ? 4 : 0)) {
        *bad = true;
        return WVD_OK;
    }
    for (uint32_t pos = 16; pos + bytes <= used; pos += bytes) {
        uint64_t block = bytes == 8 ? rd_be64(j->b + pos) : rd_be32(j->b + pos);
        int r = log_add(f, block, REVOKED, trans, false);

        if (r)
            return r;
    }
    return WVD_OK;
}

/* Go through the log. What is behind the last commit does not count. */
static int read_log(ext4 *f, journal *j, uint32_t at, uint32_t sequence)
{
    uint32_t committed = 0, trans = 0, left = j->last - j->first;
    bool bad = false;
    int r = WVD_OK;

    while (left) {
        left--;
        r = wvd_fs_map_read(f->dev, &j->map, (uint64_t)at * j->size, j->b, j->size);
        if (r)
            return r;
        if (rd_be32(j->b) != JBD_MAGIC || rd_be32(j->b + 8) != sequence)
            break;
        switch (rd_be32(j->b + 4)) {
        case 1:
            if (!jcrc_ok(j, j->b, j->size - 4))
                goto end;
            r = log_descriptor(f, j, &at, &left, sequence, trans, &bad);
            break;
        case 2:
            if (!jcrc_ok(j, j->b, 16))
                goto end;
            if (bad)
                return WVD_ECORRUPT;
            committed = f->logged;
            sequence++;
            trans++;
            break;
        case 5:
            if (!jcrc_ok(j, j->b, j->size - 4))
                goto end;
            r = log_revoke(f, j, trans, &bad);
            break;
        default:
            goto end;
        }
        if (r)
            return r;
        at = jnext(j, at);
    }
end:
    f->logged = committed;
    return WVD_OK;
}

static int load_journal(ext4 *f, const uint8_t *super)
{
    wvd_fs_node node = { .id = rd_le32(super + 224) };
    uint32_t start, sequence, features;
    journal j = { .size = f->block_size };
    uint8_t *b;
    int r;

    if (!(rd_le32(super + 92) & COMPAT_JOURNAL) || rd_le32(super + 228) || !node.id)
        return WVD_EUNSUPP;             /* on another device */
    r = read_inode(f, node.id);
    if (r)
        return r;
    fill_node(f, node.id, &node);
    if (node.dir)
        return WVD_ECORRUPT;
    r = ext4_map(f, &node, &j.map);
    b = j.b = r ? NULL : wvd_alloc(j.size);
    j.data = r ? NULL : wvd_alloc(j.size);
    if (!r && (!j.b || !j.data))
        r = WVD_ENOMEM;
    if (!r)
        r = wvd_fs_map_read(f->dev, &j.map, 0, b, j.size);
    if (r)
        goto out;
    r = WVD_ECORRUPT;
    if (rd_be32(b) != JBD_MAGIC || (rd_be32(b + 4) != 3 && rd_be32(b + 4) != 4) || rd_be32(b + 12) != j.size)
        goto out;
    j.last = rd_be32(b + 16);
    j.first = rd_be32(b + 20);
    sequence = rd_be32(b + 24);
    start = rd_be32(b + 28);
    f->errors = f->errors || rd_be32(b + 32);                                           /* the journal's own record */
    if (rd_be32(b + 4) == 4) {
        features = j.features = rd_be32(b + 40);
        if ((features & ~JBD_KNOWN) || rd_be32(b + 36) || rd_be32(b + 44)) {
            r = WVD_EUNSUPP;
            goto out;
        }
        if (features & (JBD_CSUM2 | JBD_CSUM3)) {
            uint32_t want = rd_be32(b + 252);

            memset(b + 252, 0, 4);
            if (b[80] != 4 || (features & (JBD_CSUM2 | JBD_CSUM3)) == (JBD_CSUM2 | JBD_CSUM3) || jcrc(~0u, b, 1024) != want)
                goto out;
            j.seed = jcrc(~0u, b + 48, 16);
        }
    }
    if (!j.first || j.first >= j.last || j.last > j.map.size / j.size || (start && (start < j.first || start >= j.last)))
        goto out;
    r = start ? read_log(f, &j, start, sequence) : WVD_OK;      /* 0: empty */
    if (!r)
        log_finish(f);
out:
    wvd_free(j.b);
    wvd_free(j.data);
    wvd_fs_map_free(&j.map);
    return r;
}

/*
 * From the superblock as it is on the disk: would our writer take the volume, and find nothing to recover in it? Where it
 * would refuse, or move blocks first, no file is changed in place either. A volume that it merely does not write to, as one
 * with casefold, is not meant.
 */
static bool left_alone(const uint8_t *s, uint32_t block_size)
{
    /* filetype, extents, 64bit, flex_bg, csum_seed, encrypt, casefold: what it knows; "recover" is something to do */
    const uint32_t known = 0x2u | 0x40u | 0x80u | 0x200u | 0x2000u | 0x10000u | 0x20000u;
    uint32_t compat = rd_le32(s + 92), incompat = rd_le32(s + 96), ro_compat = rd_le32(s + 100);
    uint32_t rev = rd_le32(s + 76), first_ino = rev ? rd_le32(s + 84) : 11, inodes = rd_le32(s);
    uint32_t bpg = rd_le32(s + 32), ipg = rd_le32(s + 40), first = rd_le32(s + 20), inode_size = rev ? rd_le16(s + 88) : 128;
    uint32_t desc_size = incompat & 0x80u && rd_le16(s + 254) ? rd_le16(s + 254) : 32, reserved_gdt, state = rd_le16(s + 58);
    uint64_t high = incompat & 0x80u ? 1 : 0;
    uint64_t blocks = rd_le32(s + 4) | high * ((uint64_t)rd_le32(s + 336) << 32);
    uint64_t free_blocks = rd_le32(s + 12) | high * ((uint64_t)rd_le32(s + 344) << 32);
    uint64_t reserved = rd_le32(s + 8) | high * ((uint64_t)rd_le32(s + 340) << 32);
    uint64_t groups, gdt_blocks;

    /* Not unmounted or with errors; files to delete or cut, in the list or in the file of orphans */
    if (!(state & 1) || (state & 2) || rd_le32(s + 232) || (ro_compat & 0x10000u))
        return false;
    if ((incompat & ~known) || (ro_compat & 0x200u) || rev > 1)                        /* also: bigalloc */
        return false;
    if (first_ino <= ROOT_INO || first_ino > inodes || ((compat & 0x10u) && (!rev || first_ino <= 7)))
        return false;
    if (first != (block_size == 1024 ? 1u : 0u) || !bpg || bpg > block_size * 8 || !ipg || ipg > block_size * 8 || blocks <= first ||
        (uint64_t)ipg * inode_size > (uint64_t)bpg * block_size)
        return false;
    groups = (blocks - first + bpg - 1) / bpg;
    if (groups != ((uint64_t)inodes + ipg - 1) / ipg || free_blocks > blocks || reserved > blocks || rd_le32(s + 16) > inodes)
        return false;
    gdt_blocks = (groups * desc_size + block_size - 1) / block_size;
    reserved_gdt = compat & 0x10u ? rd_le16(s + 206) : 0;                              /* resize_inode */
    if (reserved_gdt > block_size / 4 || 1 + gdt_blocks + reserved_gdt > bpg)
        return false;
    return !(ro_compat & 0x400u) || s[373] == 1;                                       /* checksums are crc32c */
}

/*
 * What the writer asks of a journal before it writes with it: its own superblock makes sense, with only features it knows and
 * a right checksum, and all of the log that it names is there and written.
 */
static int journal_usable(const ext4 *f, const wvd_fs_map *map, uint8_t *b)
{
    uint32_t type = rd_be32(b + 4), maxlen = rd_be32(b + 16), first = rd_be32(b + 20), features = type == 4 ? rd_be32(b + 40) : 0;
    uint64_t need = (uint64_t)maxlen * f->block_size, have = 0;

    if (rd_be32(b) != JBD_MAGIC || (type != 3 && type != 4) || rd_be32(b + 12) != f->block_size)
        return WVD_ECORRUPT;
    if (!maxlen || need > map->size || map->size / f->block_size > 10240000u || !first || first >= maxlen)
        return WVD_ECORRUPT;
    if ((features & ~(JBD_REVOKE | JBD_64BIT | JBD_CSUM2 | JBD_CSUM3)) || (type == 4 && (rd_be32(b + 36) || rd_be32(b + 44))))
        return WVD_EUNSUPP;
    for (uint32_t i = 0; i < map->count && map->ext[i].logical <= have && !map->ext[i].unwritten; i++)
        have = map->ext[i].logical + map->ext[i].length;
    if (have < need)
        return WVD_ECORRUPT;
    if (features & (JBD_CSUM2 | JBD_CSUM3)) {
        uint32_t want = rd_be32(b + 252);

        memset(b + 252, 0, 4);
        if (b[80] != 4 || (features & (JBD_CSUM2 | JBD_CSUM3)) == (JBD_CSUM2 | JBD_CSUM3) || jcrc(~0u, b, 1024) != want)
            return WVD_ECORRUPT;
    }
    return WVD_OK;
}

/*
 * The journal of a volume that is to be written, and an error that only it has on record: the writer notes that one in the
 * superblock when it opens the volume.
 */
static int journal_error(ext4 *f, uint32_t ino, bool *recorded)
{
    wvd_fs_node node = { 0 };
    wvd_fs_map map = { 0 };
    uint32_t size = WVD_MAX(f->block_size, 1024u);
    uint8_t *b = wvd_alloc(size);
    int r = b ? read_inode(f, ino) : WVD_ENOMEM;

    if (!r) {
        fill_node(f, ino, &node);
        r = node.dir ? WVD_ECORRUPT : ext4_map(f, &node, &map);
    }
    if (!r)
        r = map.size < size ? WVD_ECORRUPT : wvd_fs_map_read(f->dev, &map, 0, b, size);
    if (!r)
        r = journal_usable(f, &map, b);
    *recorded = !r && rd_be32(b + 32);
    wvd_fs_map_free(&map);
    wvd_free(b);
    return r;
}

static int ext4_mount(wvd_source *dev, void **fs, wvd_fs_node *root, bool *writable)
{
    ext4 *f = *fs = wvd_alloc(sizeof(*f));
    uint32_t journal = 0;
    bool untouched = false;
    int r;

    if (!f)
        return WVD_ENOMEM;
    f->dev = f->meta = dev;
    f->buf = wvd_alloc(65536);
    if (!f->buf)
        return WVD_ENOMEM;
    r = wvd_src_read(dev, 1024, f->buf, 1024);
    if (!r)
        r = parse_super(f, f->buf, writable);
    if (!r) {
        untouched = left_alone(f->buf, f->block_size);                                 /* before the journal is laid over it */
        if (rd_le32(f->buf + 92) & COMPAT_JOURNAL) {
            journal = rd_le32(f->buf + 224);
            untouched = untouched && journal;           /* the writer writes only with a journal inside the volume */
        }
    }
    if (!r && (rd_le32(f->buf + 96) & INCOMPAT_RECOVER)) {
        uint32_t size = f->block_size;

        r = load_journal(f, f->buf);
        if (!r) {
            f->over.size = dev->size;
            f->over.read = over_read;
            f->over.ctx = f;
            f->meta = &f->over;
            r = wvd_src_read(f->meta, 1024, f->buf, 1024);      /* the superblock may be in the journal, too */
        }
        if (!r)
            r = parse_super(f, f->buf, writable);
        if (!r && f->block_size != size)
            r = WVD_ECORRUPT;
    }
    if (!r)
        *writable = *writable && untouched;
    if (!r && *writable && journal) {
        bool recorded = false;

        r = journal_error(f, journal, &recorded);
        *writable = !r && !recorded;                                                   /* nothing known: not written */
        if (r != WVD_ENOMEM && r != WVD_EIO)
            r = WVD_OK;                                                                /* and read as before */
    }
    if (!r)
        r = read_inode(f, ROOT_INO);
    if (r)
        return r;
    fill_node(f, ROOT_INO, root);
    f->journal_ino = journal;
    return root->dir ? WVD_OK : WVD_ECORRUPT;
}

static void ext4_unmount(void *fs)
{
    ext4 *f = fs;

    wvd_free(f->log);
    wvd_free(f->buf);
    wvd_free(f->groups);
    wvd_free(f->bitmap);
    wvd_fs_map_free(&f->journal_map);
    wvd_free(f);
}

/* One node of an extent tree: p has room for len bytes. next: the first logical block that may still come. */
static int walk_extents(ext4 *f, const uint8_t *p, uint32_t len, uint32_t depth, uint64_t *next, wvd_fs_map *map)
{
    uint32_t entries = rd_le16(p + 2), level = rd_le16(p + 6);
    uint8_t *child = NULL;
    int r = WVD_OK;

    if (rd_le16(p) != 0xF30A || entries * 12 + 12 > len || level != depth)
        return WVD_ECORRUPT;
    for (uint32_t i = 1; !r && i <= entries; i++) {
        const uint8_t *e = p + i * 12;
        uint64_t logical = rd_le32(e), block;

        if (logical < *next)
            r = WVD_ECORRUPT;
        else if (level) {
            /* The child holds what is from here to where the next entry starts: not asked for, not read. */
            uint64_t after = i < entries ? rd_le32(e + 12) : UINT32_MAX + 1ull;

            if (after > logical && !wvd_fs_map_wants(map, logical * f->block_size, (after - logical) * f->block_size)) {
                *next = logical;
                continue;
            }
            block = rd_le32(e + 4) | (uint64_t)rd_le16(e + 8) << 32;
            if (!child)
                child = wvd_alloc(f->block_size);
            r = child ? read_block(f, block, child) : WVD_ENOMEM;
            if (!r && f->csum) {
                uint32_t at = 12 + rd_le16(child + 4) * 12u;                            /* behind the room for entries */

                if (at + 4 > f->block_size || jcrc(f->inode_seed, child, at) != rd_le32(child + at))
                    r = WVD_ECORRUPT;
            }
            if (!r)
                r = walk_extents(f, child, f->block_size, level - 1, next, map);
        } else {
            uint32_t n = rd_le16(e + 4);
            bool unwritten = n > 32768;

            n -= unwritten ? 32768 : 0;
            block = rd_le32(e + 8) | (uint64_t)rd_le16(e + 6) << 32;
            if (!n || !block || !in_range(block, n, f->blocks))
                r = WVD_ECORRUPT;
            else {
                /* Only the part that is asked for: check_owner looks at every block that is in the map. */
                uint64_t first = logical, end = logical + n;

                if (map->to) {
                    first = WVD_MAX(first, map->from / f->block_size);
                    end = WVD_MIN(end, map->to / f->block_size + !!(map->to % f->block_size));
                }
                if (first < end)
                    r = wvd_fs_map_add(f->dev, map, first * f->block_size, (block + first - logical) * f->block_size,
                                       (end - first) * f->block_size, unwritten);
            }
            *next = logical + n;
        }
    }
    wvd_free(child);
    return r;
}

/* The block numbers of ext2: level 0 names data, others name blocks full of numbers. */
static int walk_blocks(ext4 *f, uint32_t block, uint32_t level, uint64_t *logical, uint64_t end, wvd_fs_map *map)
{
    uint64_t span = 1;
    uint8_t *b;
    int r;

    for (uint32_t i = 0; i < level; i++)
        span *= f->block_size / 4;
    if (*logical >= end)
        return WVD_OK;
    if (!block || !wvd_fs_map_wants(map, *logical * f->block_size, span * f->block_size)) {
        *logical += span;
        return WVD_OK;
    }
    if (!level) {
        if (block >= f->blocks)
            return WVD_ECORRUPT;
        return wvd_fs_map_add(f->dev, map, (*logical)++ * f->block_size, (uint64_t)block * f->block_size, f->block_size, false);
    }
    b = wvd_alloc(f->block_size);
    if (!b)
        return WVD_ENOMEM;
    r = read_block(f, block, b);
    for (uint32_t i = 0; !r && i < f->block_size / 4 && *logical < end; i++)
        r = walk_blocks(f, rd_le32(b + i * 4), level - 1, logical, end, map);
    wvd_free(b);
    return r;
}

/* Where each group has its bitmaps and its inodes. */
typedef struct group {
    uint64_t block_bitmap, inode_bitmap, inode_table;
    bool uninit;                        /* no block of the group is taken but by the file system itself */
    uint32_t bitmap_csum;               /* of the block bitmap, with metadata_csum */
} group;

/* CRC-16 with the polynomial 0x8005, reflected: what gdt_csum uses */
static uint16_t crc16(uint16_t crc, const uint8_t *p, size_t len)
{
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (uint16_t)((crc >> 1) ^ (crc & 1 ? 0xA001u : 0u));
    }
    return crc;
}

/* The checksum of the descriptor d of group i; its field is zeros afterwards. */
static bool group_ok(const ext4 *f, uint32_t i, uint8_t *d)
{
    uint16_t want = rd_le16(d + 30), got;
    uint8_t n[4];

    wr_le32(n, i);
    if (f->csum) {
        memset(d + 30, 0, 2);
        got = (uint16_t)jcrc(jcrc(f->seed, n, 4), d, f->desc_size);
    } else {
        got = crc16(crc16(crc16(0xFFFFu, f->uuid, 16), n, 4), d, 30);
        if (f->wide && f->desc_size > 32)
            got = crc16(got, d + 32, f->desc_size - 32);
    }
    return got == want;
}

static int read_groups(ext4 *f)
{
    group *g = wvd_alloc((size_t)f->group_count * sizeof(*g));
    uint8_t *d = wvd_alloc(1024);                                                       /* the largest descriptor */
    int r = WVD_OK;

    if (!f->bitmap)
        f->bitmap = wvd_alloc(f->block_size);
    if (!g || !d || !f->bitmap)
        r = WVD_ENOMEM;
    for (uint32_t i = 0; !r && i < f->group_count; i++) {
        memset(d, 0, 64);
        r = wvd_src_read(f->meta, f->desc + (uint64_t)i * f->desc_size, d, f->desc_size);
        if (r)
            break;
        g[i].block_bitmap = rd_le32(d) | (uint64_t)rd_le32(d + 32) << 32;
        g[i].inode_bitmap = rd_le32(d + 4) | (uint64_t)rd_le32(d + 36) << 32;
        g[i].inode_table = rd_le32(d + 8) | (uint64_t)rd_le32(d + 40) << 32;
        g[i].uninit = f->uninit && (rd_le16(d + 18) & 2);
        g[i].bitmap_csum = rd_le16(d + 24) | (f->desc_size >= 58 ? (uint32_t)rd_le16(d + 56) << 16 : 0);
        if (f->uninit && !group_ok(f, i, d))
            r = WVD_ECORRUPT;
    }
    wvd_free(d);
    if (r) {
        wvd_free(g);
        return r;
    }
    f->groups = g;
    f->mapped_group = UINT32_MAX;
    return WVD_OK;
}

static bool power_of(uint32_t value, uint32_t base)
{
    while (value > 1 && !(value % base))
        value /= base;
    return value == 1;
}

/* The groups that begin with the superblock and the descriptors: the rule of ext_group_has_super in the writer */
static bool has_super(const ext4 *f, uint32_t group)
{
    if (!group)
        return true;
    if (f->sparse2)
        return group == f->backup[0] || group == f->backup[1];
    if (group <= 1 || !f->sparse)
        return true;
    return (group & 1) && (power_of(group, 3) || power_of(group, 5) || power_of(group, 7));
}

/*
 * The blocks from at to end reach into the superblock, the descriptors or the blocks kept for more of them, or one of their
 * copies: the rule of ext_fixed_metadata_block in the writer. meta_bg is not read at all.
 */
static bool in_fixed(const ext4 *f, uint64_t at, uint64_t end)
{
    const uint64_t prefix = 1 + ((uint64_t)f->group_count * f->desc_size + f->block_size - 1) / f->block_size + f->reserved_gdt;

    for (uint64_t g = (at - f->first_data) / f->blocks_per_group; g < f->group_count; g++) {
        const uint64_t start = f->first_data + g * f->blocks_per_group;

        if (start >= end)
            break;
        if (has_super(f, (uint32_t)g) && at < start + prefix)
            return true;
    }
    return false;
}

/* Where the journal is: the blocks of no other file are there. */
static int find_journal(ext4 *f)
{
    wvd_fs_node node = { 0 };
    int r;

    if (!f->journal_ino || f->journal_map.count)
        return WVD_OK;
    r = read_inode(f, f->journal_ino);
    if (!r) {
        fill_node(f, f->journal_ino, &node);
        r = node.dir ? WVD_ECORRUPT : ext4_map(f, &node, &f->journal_map);
    }
    /* Not knowing where it is, nothing is known to be outside of it. */
    if (!r && !f->journal_map.count)
        r = WVD_ECORRUPT;
    return r;
}

static bool in_journal(const ext4 *f, const wvd_fs_extent *e)
{
    for (uint32_t i = 0; i < f->journal_map.count; i++) {
        const wvd_fs_extent *j = &f->journal_map.ext[i];

        if (e->physical < j->physical + j->length && j->physical < e->physical + e->length)
            return true;
    }
    return false;
}

/*
 * The blocks of a file are taken in the bitmaps of their groups, and none holds the superblock, the descriptors, a bitmap
 * or inodes. A damaged extent must not lead a write there, or to what the next new file gets.
 */
static int check_owner(ext4 *f, const wvd_fs_map *map)
{
    const uint64_t tables = ((uint64_t)f->inodes_per_group * f->inode_size + f->block_size - 1) / f->block_size;
    int r = f->groups ? WVD_OK : read_groups(f);

    if (!r)
        r = find_journal(f);
    for (uint32_t i = 0; !r && i < map->count; i++) {
        uint64_t at = map->ext[i].physical / f->block_size;
        uint64_t end = (map->ext[i].physical + map->ext[i].length + f->block_size - 1) / f->block_size;

        if (at < f->first_data || end > f->blocks || in_fixed(f, at, end) || in_journal(f, &map->ext[i]))
            return WVD_ECORRUPT;
        for (uint32_t k = 0; k < f->group_count; k++) {
            const group *g = &f->groups[k];

            if ((g->block_bitmap >= at && g->block_bitmap < end) || (g->inode_bitmap >= at && g->inode_bitmap < end) ||
                (g->inode_table < end && g->inode_table + tables > at))
                return WVD_ECORRUPT;
        }
        while (!r && at < end) {
            uint32_t k = (uint32_t)((at - f->first_data) / f->blocks_per_group);
            uint32_t bit = (uint32_t)((at - f->first_data) % f->blocks_per_group) >> f->cluster_shift;

            if (k != f->mapped_group) {
                f->mapped_group = UINT32_MAX;
                r = f->groups[k].uninit ? WVD_ECORRUPT : read_block(f, f->groups[k].block_bitmap, f->bitmap);
                if (!r && f->csum) {
                    uint32_t got = jcrc(f->seed, f->bitmap, f->clusters_per_group / 8);

                    if ((f->desc_size >= 58 ? got : got & 0xFFFF) != f->groups[k].bitmap_csum)
                        r = WVD_ECORRUPT;
                }
                if (r)
                    break;
                f->mapped_group = k;
            }
            if (!(f->bitmap[bit >> 3] >> (bit & 7) & 1))
                r = WVD_ECORRUPT;
            at++;
        }
    }
    return r;
}

static int ext4_map(void *fs, const wvd_fs_node *node, wvd_fs_map *map)
{
    ext4 *f = fs;
    uint32_t flags, type;
    uint8_t root[60];
    uint64_t next = 0;
    int r = read_inode(f, node->id);

    if (r)
        return r;
    flags = rd_le32(f->inode + 32);
    type = rd_le16(f->inode) & 0xF000;
    if ((type != 0x8000 && type != 0x4000) || (flags & (FL_INLINE | FL_ENCRYPT | FL_VERITY)))
        return WVD_EUNSUPP;
    memcpy(root, f->inode + 40, sizeof(root));
    map->size = node->size;
    if (flags & FL_EXTENTS) {
        uint32_t depth = rd_le16(root + 6);

        r = depth > 5 ? WVD_ECORRUPT : walk_extents(f, root, sizeof(root), depth, &next, map);
    }
    for (uint32_t i = 0; !r && !(flags & FL_EXTENTS) && i < 15; i++)
        r = walk_blocks(f, rd_le32(root + i * 4), i < 12 ? 0 : i - 11, &next, (node->size + f->block_size - 1) / f->block_size, map);
    /* Data in the journal, as with data=journal */
    for (uint32_t i = 0; !r && type == 0x8000 && f->logged && i < map->count; i++) {
        uint32_t k = find_logged(f, map->ext[i].physical / f->block_size);

        if (k < f->logged && f->log[k].block * f->block_size < map->ext[i].physical + map->ext[i].length)
            r = WVD_EUNSUPP;
    }
    if (!r && type == 0x8000 && map->write)                                            /* reading does no harm */
        r = check_owner(f, map);
    return r;
}

static uint8_t fold(uint8_t c)
{
    return c >= 'a' && c <= 'z' ? (uint8_t)(c - 32) : c;
}

static int ext4_lookup(void *fs, const wvd_fs_node *dir, const char *name, size_t len, wvd_fs_node *out)
{
    ext4 *f = fs;
    wvd_fs_map map = { 0 };
    uint32_t ino = 0;
    bool casefold;
    int r;

    if (len > 255)
        return WVD_ENOENT;
    r = dir->size > MAX_DIR_SIZE || dir->size % f->block_size ? WVD_ECORRUPT : ext4_map(f, dir, &map);
    casefold = rd_le32(f->inode + 32) & FL_CASEFOLD;
    for (uint64_t pos = 0; !r && !ino && pos < map.size; pos += f->block_size) {
        r = wvd_fs_map_read(f->meta, &map, pos, f->buf, f->block_size);
        for (uint32_t at = 0; !r && !ino && at + 8 <= f->block_size;) {
            const uint8_t *e = f->buf + at;
            uint32_t rec = rd_le16(e + 4), n = f->filetype ? e[6] : rd_le16(e + 6);
            bool equal = n == len;

            if (rec == 65535 || !rec)   /* a whole block of 64 KiB */
                rec = f->block_size == 65536 ? 65536 : 0;
            if (rec < 8 || rec % 4 || rec > f->block_size - at || n + 8 > rec) {
                r = WVD_ECORRUPT;
                break;
            }
            for (uint32_t i = 0; equal && i < n; i++)
                equal = casefold ? fold(e[8 + i]) == fold((uint8_t)name[i]) : e[8 + i] == (uint8_t)name[i];
            if (equal)
                ino = rd_le32(e);       /* 0: deleted */
            at += rec;
        }
    }
    wvd_fs_map_free(&map);
    if (!r && !ino)
        r = WVD_ENOENT;
    if (!r)
        r = read_inode(f, ino);
    if (!r)
        fill_node(f, ino, out);
    return r;
}

const wvd_fs_driver wvd_fs_ext4 = {
    .name = "ext4",
    .grows = true,
    .probe = ext4_probe,
    .mount = ext4_mount,
    .unmount = ext4_unmount,
    .lookup = ext4_lookup,
    .map = ext4_map,
};
