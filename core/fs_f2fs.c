/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * f2fs, as Android formats userdata. From auxos kernel/fs/f2fs (8d847bc58b, relicensed by its author), reduced to
 * finding the blocks of a file.
 *
 * Encrypted, compressed and verity files are refused: their blocks do not hold the bytes of the file.
 */
#include "wvd_int.h"
#include "wvd_fs.h"

#define MAGIC 0xF2F52010u
#define BLOCK 4096u
#define SEG_BLOCKS 512u
#define NAT_PER_BLOCK 455u
#define SIT_PER_BLOCK 55u
#define JOURNAL_SIZE 507u               /* behind the 512 summaries of 7 bytes, before the footer */
#define JOURNAL_AT 3584u
#define ADDRS 1018u                     /* block addresses or node ids in a node */
#define INODE_ADDRS 923u
#define INODE_ADDR 360u
#define INODE_NID 4052u
#define FOOTER 4072u
#define NEW_ADDR 0xFFFFFFFFu
#define COMPRESS_ADDR 0xFFFFFFFEu
#define MAX_PAYLOAD 1024u
#define MAX_DIR_SIZE (64u << 20)

#define CP_UMOUNT 0x1u
#define CP_ORPHAN 0x2u
#define CP_CRC_RECOVERY 0x40u
#define CP_NOCRC_RECOVERY 0x200u
#define NODE_FSYNC 0x2u                 /* in the flags of the footer of a node */
#define CP_COMPACT_SUM 0x4u
#define CP_FASTBOOT 0x20u
#define CP_LARGE_NAT_BITMAP 0x400u
#define CP_ERROR 0x8u
#define CP_FSCK 0x10u
#define CP_DISABLED 0x1000u
#define CP_DISABLED_QUICK 0x2000u
#define CP_RESIZEFS 0x4000u
/* With one of these, or with a flag that is not known, the writers of fs/ refuse the volume, too. */
#define CP_UNSOUND (CP_ERROR | CP_FSCK | CP_DISABLED | CP_DISABLED_QUICK | CP_RESIZEFS | ~0x7FFFu)
#define SIT_TYPE_NODE 3u                /* segment types 0 to 2 are of data, 3 to 5 of nodes */
#define SUMMARY 7u                      /* of a block: nid, version, offset in the node */
#define SUM_TYPE (BLOCK - 5)            /* in the footer of a summary block: 0 of data, 1 of nodes */
#define SUM_CACHE 256u
#define FEATURE_INODE_CHKSUM 0x20u

/* encrypt, extra_attr, prjquota, inode_chksum, flexible_inline_xattr, quota_ino, inode_crtime, lost_found, verity,
   sb_chksum, casefold, compression, ro */
#define FEATURE_KNOWN 0x7FF9u
/*
 * All but ro, which nobody may write to. The writer does not take compression either, so on such a volume nothing is recovered
 * and no file grows. But as long as nothing waits for a recovery, the blocks of a file that is not compressed can be written.
 */
#define FEATURE_WRITABLE 0x3FF9u
#define FEATURE_CASEFOLD 0x1000u
#define ENCODING_UTF8_12_1 1u           /* in the superblock */
#define ENCODING_STRICT 0x1u
#define FEATURE_FLEXIBLE_XATTR 0x40u
#define FEATURE_SB_CHKSUM 0x800u
#define FEATURE_EXTRA 0x8u

#define ADVISE_ENCRYPT 0x04u
#define ADVISE_VERITY 0x40u
#define INLINE_XATTR 0x01u
#define INLINE_DATA 0x02u
#define INLINE_DENTRY 0x04u
#define INLINE_EXTRA 0x20u
#define FL_COMPRESSED 0x4u
#define FL_CASEFOLD 0x40000000u

typedef struct f2fs {
    wvd_source *dev;
    uint32_t feature;
    uint16_t encoding, encoding_flags;  /* of names that ignore case */
    uint64_t blocks;
    uint32_t cp_block, payload;
    uint32_t sit, sit_blocks, sit_segs;
    uint32_t nat, nat_blocks, nat_segs, max_nid;
    uint32_t main, main_segs, ssa;
    uint8_t *cp;                       /* checkpoint with payload */
    uint32_t cp_flags, cp_start;
    const uint8_t *sit_bitmap, *nat_bitmap;
    uint8_t nat_journal[JOURNAL_SIZE], sit_journal[JOURNAL_SIZE];
    uint32_t segment;                   /* the one in valid, UINT32_MAX: none */
    uint8_t valid[64];
    uint32_t type;                      /* of that segment */
    /* To prove whose the blocks of a file are, see prove() */
    uint8_t uuid[16];
    uint32_t block;                     /* where read_node found the node */
    uint8_t version;                    /* of its nid */
    uint8_t *current;                   /* the summaries of the three current data segments */
    uint8_t *sums;                      /* SUM_CACHE summary blocks */
    uint32_t sum_at[SUM_CACHE];         /* and where each is from, 0: nothing */
    uint8_t inode[BLOCK];
    uint8_t node[3][BLOCK];             /* one of each level */
    uint8_t buf[BLOCK];                 /* SIT, NAT */
    uint8_t dir[BLOCK];
    uint8_t wanted[255], candidate[255];    /* two folded names: too much for the stack in the kernel */
    struct folder { uint32_t ino; uint64_t size; } *path;      /* the folders that names were looked up in */
    uint32_t depth, room;
} f2fs;

static int read_block(f2fs *f, uint64_t block, uint8_t *buf)
{
    return wvd_src_read(f->dev, block * BLOCK, buf, BLOCK);
}

static uint32_t crc32(uint32_t crc, const uint8_t *p, size_t len)
{
    static const uint32_t t[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
        0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C,
    };

    while (len--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ t[crc & 15];
        crc = (crc >> 4) ^ t[crc & 15];
    }
    return crc;
}

static bool bit_be(const uint8_t *map, uint32_t bit) { return map[bit / 8] & (0x80u >> (bit & 7)); }

static bool f2fs_probe(wvd_source *dev)
{
    uint8_t m[4];

    return (!wvd_src_read(dev, 1024, m, 4) && rd_le32(m) == MAGIC) ||
           (!wvd_src_read(dev, BLOCK + 1024, m, 4) && rd_le32(m) == MAGIC);
}

/* s: the 3 KiB of a superblock */
static int parse_super(f2fs *f, const uint8_t *s)
{
    uint32_t segs = rd_le32(s + 48), cp_segs = rd_le32(s + 52), ssa_segs = rd_le32(s + 64), ssa = rd_le32(s + 88);

    if (rd_le32(s) != MAGIC || rd_le32(s + 16) != 12 || rd_le32(s + 20) != 9)
        return WVD_ECORRUPT;
    f->feature = rd_le32(s + 2180);
    if ((f->feature & FEATURE_SB_CHKSUM) &&
        (rd_le32(s + 32) != 3068 || !WVD_SUM_OK(crc32(MAGIC, s, 3068) == rd_le32(s + 3068))))
        return WVD_ECORRUPT;
    if (f->feature & ~FEATURE_KNOWN)    /* zoned, device aliases, ... */
        return WVD_EUNSUPP;
    for (uint32_t i = 2201; i < 2745; i++)
        if (s[i])                       /* more than one device */
            return WVD_EUNSUPP;
    f->blocks = rd_le64(s + 36);
    f->cp_block = rd_le32(s + 76);
    f->payload = rd_le32(s + 1664);
    f->sit = rd_le32(s + 80);
    f->sit_segs = rd_le32(s + 56);
    f->nat = rd_le32(s + 84);
    f->nat_segs = rd_le32(s + 60);
    f->main = rd_le32(s + 92);
    f->ssa = ssa;
    f->main_segs = rd_le32(s + 68);
    f->sit_blocks = f->sit_segs / 2 * SEG_BLOCKS;
    f->nat_blocks = f->nat_segs / 2 * SEG_BLOCKS;
    if (cp_segs != 2 || !f->sit_segs || f->sit_segs % 2 || !f->nat_segs || f->nat_segs % 2 || !f->main_segs ||
        f->sit_segs > 1u << 20 || f->nat_segs > 1u << 20 || f->payload > MAX_PAYLOAD ||
        rd_le32(s + 72) != f->cp_block ||
        (uint64_t)f->cp_block + 2 * SEG_BLOCKS != f->sit || (uint64_t)f->sit + (uint64_t)f->sit_segs * SEG_BLOCKS != f->nat ||
        (uint64_t)f->nat + (uint64_t)f->nat_segs * SEG_BLOCKS != ssa || (uint64_t)ssa + (uint64_t)ssa_segs * SEG_BLOCKS != f->main ||
        (uint64_t)f->main + (uint64_t)f->main_segs * SEG_BLOCKS > (uint64_t)f->cp_block + (uint64_t)segs * SEG_BLOCKS ||
        (uint64_t)f->cp_block + (uint64_t)segs * SEG_BLOCKS > f->blocks || f->blocks > f->dev->size / BLOCK)
        return WVD_ECORRUPT;
    f->max_nid = f->nat_blocks * NAT_PER_BLOCK;
    memcpy(f->uuid, s + 108, sizeof(f->uuid));
    f->encoding = rd_le16(s + 2758);
    f->encoding_flags = rd_le16(s + 2760);
    return WVD_OK;
}

static bool cp_sum_ok(const uint8_t *b)
{
    uint32_t at = rd_le32(b + 164), crc;

    if (at < 192 || at > BLOCK - 4 || at % 4)
        return false;
    crc = crc32(MAGIC, b, at);
    if (at < BLOCK - 4)                 /* the checksum is in the middle */
        crc = crc32(crc, b + at + 4, BLOCK - at - 4);
    return WVD_SUM_OK(crc == rd_le32(b + at));
}

/* One of the two checkpoint packs: its first and last block must agree. Leaves the first one in f->buf. */
static int check_pack(f2fs *f, uint32_t start, uint64_t *version, bool *good)
{
    uint32_t total, sum;
    int r = read_block(f, start, f->buf);

    *good = false;
    if (r || !cp_sum_ok(f->buf))
        return r;
    *version = rd_le64(f->buf);
    total = rd_le32(f->buf + 136);
    sum = rd_le32(f->buf + 140);
    if (total <= 2 || total > SEG_BLOCKS || f->payload >= total - 2 || sum < f->payload + 1 || sum >= total - 1)
        return WVD_OK;
    r = read_block(f, start + total - 1, f->dir);
    *good = !r && cp_sum_ok(f->dir) && rd_le64(f->dir) == *version;
    return r;
}

static int load_checkpoint(f2fs *f)
{
    uint64_t v1 = 0, v2 = 0;
    uint32_t total, sum, sit_size, nat_size;
    bool ok1, ok2 = false;
    int r = check_pack(f, f->cp_block, &v1, &ok1);

    if (!r)
        r = check_pack(f, f->cp_block + SEG_BLOCKS, &v2, &ok2);
    if (r)
        return r;
    if (!ok1 && !ok2)
        return WVD_ECORRUPT;
    f->cp_start = f->cp_block + (!ok1 || (ok2 && (int64_t)(v2 - v1) > 0) ? SEG_BLOCKS : 0);
    f->cp = wvd_alloc((size_t)(f->payload + 1) * BLOCK);
    if (!f->cp)
        return WVD_ENOMEM;
    r = wvd_src_read(f->dev, (uint64_t)f->cp_start * BLOCK, f->cp, (size_t)(f->payload + 1) * BLOCK);
    if (r)
        return r;
    f->cp_flags = rd_le32(f->cp + 132);
    total = rd_le32(f->cp + 136);
    sum = rd_le32(f->cp + 140);
    sit_size = rd_le32(f->cp + 156);
    nat_size = rd_le32(f->cp + 160);
    if (sit_size != f->sit_blocks / 8 || nat_size != f->nat_blocks / 8)
        return WVD_ECORRUPT;
    if (f->cp_flags & CP_LARGE_NAT_BITMAP) {
        if (rd_le32(f->cp + 164) != 192 || (uint64_t)196 + nat_size + sit_size > (uint64_t)(f->payload + 1) * BLOCK)
            return WVD_ECORRUPT;
        f->nat_bitmap = f->cp + 196;
        f->sit_bitmap = f->nat_bitmap + nat_size;
    } else if (f->payload) {
        if (nat_size > BLOCK - 4 - 192 || sit_size > (uint64_t)f->payload * BLOCK)
            return WVD_ECORRUPT;
        f->nat_bitmap = f->cp + 192;
        f->sit_bitmap = f->cp + BLOCK;
    } else {
        if ((uint64_t)sit_size + nat_size > BLOCK - 4 - 192)
            return WVD_ECORRUPT;
        f->sit_bitmap = f->cp + 192;
        f->nat_bitmap = f->sit_bitmap + sit_size;
    }

    /* The latest changes of NAT and SIT are in the summary blocks of the checkpoint. */
    if (f->cp_flags & CP_COMPACT_SUM) {
        r = read_block(f, f->cp_start + sum, f->buf);
        memcpy(f->nat_journal, f->buf, JOURNAL_SIZE);
        memcpy(f->sit_journal, f->buf + JOURNAL_SIZE, JOURNAL_SIZE);
    } else {
        uint32_t back = f->cp_flags & (CP_UMOUNT | CP_FASTBOOT) ? 7 : 4;

        if (total < back + sum)
            return WVD_ECORRUPT;
        r = read_block(f, f->cp_start + total - back, f->buf);          /* hot data */
        memcpy(f->nat_journal, f->buf + JOURNAL_AT, JOURNAL_SIZE);
        if (!r)
            r = read_block(f, f->cp_start + total - back + 2, f->buf);  /* cold data */
        memcpy(f->sit_journal, f->buf + JOURNAL_AT, JOURNAL_SIZE);
    }
    if (!r && (rd_le16(f->nat_journal) > (JOURNAL_SIZE - 2) / 13 || rd_le16(f->sit_journal) > (JOURNAL_SIZE - 2) / 78))
        r = WVD_ECORRUPT;
    return r;
}

/* A nid or a segment that a journal has twice: there is no telling which entry holds, and nothing is written there. */
static bool journal_twice(const uint8_t *journal, size_t entry)
{
    for (unsigned i = 1; i < rd_le16(journal); i++)
        for (unsigned j = 0; j < i; j++)
            if (rd_le32(journal + 2 + i * entry) == rd_le32(journal + 2 + j * entry))
                return true;
    return false;
}

/*
 * Is this block in use, in a segment of its kind? A pointer to one that is not would be a mistake of ours or of the file
 * system.
 */
static int check_block(f2fs *f, uint32_t block, bool node)
{
    uint32_t segment, in;

    if (block < f->main || (block - f->main) / SEG_BLOCKS >= f->main_segs)
        return WVD_ECORRUPT;
    segment = (block - f->main) / SEG_BLOCKS;
    in = (block - f->main) % SEG_BLOCKS;
    if (segment != f->segment) {
        uint32_t index = segment / SIT_PER_BLOCK, n = rd_le16(f->sit_journal), i;
        int r;

        f->segment = UINT32_MAX;
        for (i = 0; i < n && rd_le32(f->sit_journal + 2 + i * 78) != segment; i++)
            ;
        if (i < n) {
            memcpy(f->valid, f->sit_journal + 2 + i * 78 + 6, 64);
            f->type = rd_le16(f->sit_journal + 2 + i * 78 + 4) >> 10;
        } else {
            if (index >= f->sit_blocks)
                return WVD_ECORRUPT;
            r = read_block(f, (uint64_t)f->sit + index + (bit_be(f->sit_bitmap, index) ? f->sit_blocks : 0), f->buf);
            if (r)
                return r;
            memcpy(f->valid, f->buf + segment % SIT_PER_BLOCK * 74 + 2, 64);
            f->type = rd_le16(f->buf + segment % SIT_PER_BLOCK * 74) >> 10;
        }
        f->segment = segment;
    }
    return bit_be(f->valid, in) && node == (f->type >= SIT_TYPE_NODE) ? WVD_OK : WVD_ECORRUPT;
}

/* Read node nid, which must belong to inode ino. */
static int read_node(f2fs *f, uint32_t nid, uint32_t ino, uint8_t *buf)
{
    uint32_t n = rd_le16(f->nat_journal), block, owner, i;
    int r;

    if (!nid || nid >= f->max_nid)
        return WVD_ECORRUPT;
    for (i = 0; i < n && rd_le32(f->nat_journal + 2 + i * 13) != nid; i++)
        ;
    if (i < n) {
        f->version = f->nat_journal[2 + i * 13 + 4];
        owner = rd_le32(f->nat_journal + 2 + i * 13 + 5);
        block = rd_le32(f->nat_journal + 2 + i * 13 + 9);
    } else {
        uint32_t index = nid / NAT_PER_BLOCK, at = nid % NAT_PER_BLOCK * 9;

        /* The two copies of a NAT segment lie next to each other. */
        r = read_block(f, (uint64_t)f->nat + (index / SEG_BLOCKS * 2 + bit_be(f->nat_bitmap, index)) * (uint64_t)SEG_BLOCKS +
                              index % SEG_BLOCKS, f->buf);
        if (r)
            return r;
        f->version = f->buf[at];
        owner = rd_le32(f->buf + at + 1);
        block = rd_le32(f->buf + at + 5);
    }
    f->block = block;
    if (owner != ino)
        return WVD_ECORRUPT;
    r = check_block(f, block, true);
    if (!r)
        r = read_block(f, block, buf);
    if (!r && (rd_le32(buf + FOOTER) != nid || rd_le32(buf + FOOTER + 4) != ino))
        r = WVD_ECORRUPT;
    return r;
}

/*
 * The orphans that the writer leaves on the list on purpose (vol_open of fs/vol_f2fs.c frees a large one in steps, and
 * only some at one opening): large files without a link. Writing into another file is as safe with them as without.
 */
#ifdef WVD_SMALL_STEPS
#define ORPHAN_LARGE (8ull << 20)
#else
#define ORPHAN_LARGE (256ull << 20)
#endif
static bool only_large_orphans(f2fs *f)
{
    uint32_t start = rd_le32(f->cp + 140), first = f->payload + 1;
    uint8_t *page, *inode;
    bool only;

    if (!(f->cp_flags & CP_ORPHAN))
        return start == first;
    if (start <= first || start - first > SEG_BLOCKS - 8)
        return false;
    page = wvd_alloc(2 * (size_t)BLOCK);
    if (!page)
        return false;
    inode = page + BLOCK;
    only = true;
    for (uint32_t p = 0; only && p < start - first; p++) {
        uint32_t count;

        only = !read_block(f, f->cp_start + first + p, page);
        count = only ? rd_le32(page + 4088) : 0;
        only = only && count <= 1020;
        for (uint32_t i = 0; only && i < count; i++) {
            uint32_t ino = rd_le32(page + 4 * i);

            only = !read_node(f, ino, ino, inode) && (rd_le16(inode) & 0xF000) == 0x8000 && !rd_le32(inode + 12) &&
                   !(inode[3] & INLINE_DATA) && !(rd_le32(inode + 80) & 4) &&
                   rd_le64(inode + 16) > ORPHAN_LARGE;
        }
    }
    wvd_free(page);
    return only;
}

/*
 * The summaries of the three current data segments, which are in the checkpoint and not yet in the summary area: one
 * block each, or packed behind the two journals, as f2fs_tx_load_logs of the writer reads them.
 */
static int load_current(f2fs *f)
{
    uint32_t page = f->cp_start + rd_le32(f->cp + 140), end = f->cp_start + rd_le32(f->cp + 136) - 1;
    uint32_t at = 2 * JOURNAL_SIZE;
    int r = WVD_OK;

    if (!(f->current = wvd_alloc(3 * BLOCK)))
        return WVD_ENOMEM;
    if (!(f->cp_flags & CP_COMPACT_SUM)) {
        for (uint32_t i = 0; !r && i < 3; i++)
            r = read_block(f, page + i, f->current + i * BLOCK);
        return r;
    }
    r = read_block(f, page, f->buf);
    for (uint32_t i = 0; !r && i < 3; i++) {
        /* A segment that was filled where it had gaps (SSR) has all of its entries, else up to the next free block. */
        uint32_t entries = f->cp[176 + i] ? SEG_BLOCKS : rd_le16(f->cp + 116 + 2 * i);

        for (uint32_t j = 0; !r && j < entries && j < SEG_BLOCKS; j++) {
            if (at + SUMMARY > SUM_TYPE) {
                at = 0;
                if (++page >= end)
                    return WVD_ECORRUPT;
                r = read_block(f, page, f->buf);
            }
            if (!r)
                memcpy(f->current + i * BLOCK + j * SUMMARY, f->buf + at, SUMMARY);
            at += SUMMARY;
        }
    }
    return r;
}

/* A summary block from the disk, kept: the blocks of a large file are in the same segment 512 at a time. */
static int summary_block(f2fs *f, uint32_t where, const uint8_t **out)
{
    uint32_t i = where % SUM_CACHE;
    uint8_t *b = f->sums + (size_t)i * BLOCK;

    if (f->sum_at[i] != where) {
        int r;

        f->sum_at[i] = 0;
        r = read_block(f, where, b);
        if (r)
            return r;
        f->sum_at[i] = where;
    }
    *out = b;
    return WVD_OK;
}

/*
 * The entry of the summary of block, which says whose it is: from the checkpoint for a current segment, else from the
 * summary area. *out NULL: the current node segments of a checkpoint without the mark of an unmount have their summaries
 * nowhere, and are taken from the footers of the nodes, which read_node compares.
 */
static int summary_of(f2fs *f, uint32_t block, bool node, const uint8_t **out)
{
    uint32_t segment = (block - f->main) / SEG_BLOCKS, at = (block - f->main) % SEG_BLOCKS * SUMMARY;
    const uint8_t *b = NULL;
    int r = WVD_OK;

    *out = NULL;
    if (!f->sums && !(f->sums = wvd_alloc((size_t)SUM_CACHE * BLOCK)))
        return WVD_ENOMEM;
    for (uint32_t i = 0; i < 3; i++) {
        if (segment != rd_le32(f->cp + (node ? 36 : 84) + 4 * i))
            continue;
        if (node) {
            if (!(f->cp_flags & (CP_UMOUNT | CP_FASTBOOT)))
                return WVD_OK;
            r = summary_block(f, f->cp_start + rd_le32(f->cp + 136) - 4 + i, &b);
        } else {
            if (!f->current)
                r = load_current(f);
            if (r)
                return r;
            b = f->current + i * BLOCK;
            if (f->cp_flags & CP_COMPACT_SUM) {     /* no footer of their own */
                *out = b + at;
                return WVD_OK;
            }
        }
        break;
    }
    if (!r && !b)
        r = summary_block(f, f->ssa + segment, &b);
    if (r)
        return r;
    if (b[SUM_TYPE] != (node ? 1 : 0))
        return WVD_ECORRUPT;
    *out = b + at;
    return WVD_OK;
}

/* The checksum of the inode in f->inode, as Linux f2fs_inode_chksum: over all of it, with zeros where it is kept */
static bool inode_sum_ok(const f2fs *f)
{
    static const uint8_t zero[4] = { 0 };
    uint32_t crc;

    /* Only an inode with extra attributes that reach that far has one. */
    if (!(f->feature & FEATURE_INODE_CHKSUM) || !(f->inode[3] & INLINE_EXTRA) || rd_le16(f->inode + INODE_ADDR) < 12)
        return true;
    crc = crc32(~0u, f->uuid, sizeof(f->uuid));
    crc = crc32(crc, f->inode + FOOTER + 4, 4);                 /* its number */
    crc = crc32(crc, f->inode + 68, 4);                         /* and generation */
    crc = crc32(crc, f->inode, INODE_ADDR + 8);
    crc = crc32(crc, zero, 4);
    crc = crc32(crc, f->inode + INODE_ADDR + 12, BLOCK - INODE_ADDR - 12);
    return WVD_SUM_OK(crc == rd_le32(f->inode + INODE_ADDR + 8));
}

/*
 * The node that read_node just put into buf: is it at the place in the tree of its file that noffset numbers, and does
 * the summary of its block name it?
 */
static int prove_node(f2fs *f, const uint8_t *buf, uint32_t nid, uint32_t noffset)
{
    const uint8_t *sum;
    int r;

    if (rd_le32(buf + FOOTER + 8) >> 3 != noffset)
        return WVD_ECORRUPT;
    r = summary_of(f, f->block, true, &sum);
    return r ? r : !sum || rd_le32(sum) == nid ? WVD_OK : WVD_ECORRUPT;
}

/*
 * Is block the one that the pointer number slot of the node nid owns? The reverse of the pointer, as the writer looks it up
 * before it moves a block (f2fs_tx_owner): what was written to a block that another one owns would damage that one.
 */
static int prove_data(f2fs *f, uint32_t block, uint32_t nid, uint8_t version, uint32_t slot)
{
    const uint8_t *sum;
    int r = summary_of(f, block, false, &sum);

    if (r)
        return r;
    return rd_le32(sum) == nid && sum[4] == version && rd_le16(sum + 5) == slot ? WVD_OK : WVD_ECORRUPT;
}

/*
 * Is there a file that was synced after the checkpoint? A mount recovers that from the chain of nodes that starts at the
 * next free block of the warm node log, as recover.c does: as long as the nodes are of the version of the checkpoint, and
 * only if one of them has the mark of a sync. A chain that goes around counts as something to recover.
 */
static int sync_pending(f2fs *f, bool *pending)
{
    uint32_t segment = rd_le32(f->cp + 40), offset = rd_le16(f->cp + 70), block, next, seen;
    uint64_t version = rd_le64(f->cp), mask = UINT64_MAX, end = f->main + (uint64_t)f->main_segs * SEG_BLOCKS;
    uint64_t steps = 0, power = 1, length = 0;

    *pending = false;
    if (segment >= f->main_segs || offset >= SEG_BLOCKS)
        return WVD_OK;
    if (f->cp_flags & CP_NOCRC_RECOVERY)
        mask = UINT32_MAX;
    else if (f->cp_flags & CP_CRC_RECOVERY)
        version |= (uint64_t)rd_le32(f->cp + rd_le32(f->cp + 164)) << 32;
    block = seen = f->main + segment * SEG_BLOCKS + offset;
    for (;;) {
        int r = read_block(f, block, f->buf);

        if (r)
            return r;
        if ((rd_le64(f->buf + FOOTER + 12) & mask) != (version & mask))
            return WVD_OK;
        if (rd_le32(f->buf + FOOTER + 8) & NODE_FSYNC)
            break;
        if (!rd_le32(f->buf + FOOTER) || rd_le32(f->buf + FOOTER) >= f->max_nid ||
            !rd_le32(f->buf + FOOTER + 4) || rd_le32(f->buf + FOOTER + 4) >= f->max_nid)
            break;                      /* the writer refuses such a chain */
        next = rd_le32(f->buf + FOOTER + 20);
        if (next < f->main || next >= end)
            return WVD_OK;
        if (next == seen || ++steps >= end - f->main)
            break;
        if (++length == power) {
            seen = next;
            power *= 2;
            length = 0;
        }
        block = next;
    }
    *pending = true;
    return WVD_OK;
}

/*
 * Would the writer of fs/ take this volume, apart from compression? It asks for more of the superblock and of the counts of the
 * checkpoint than is needed to read, see f2fs_probe_mode in fs/f2/super.c.
 */
static bool writer_takes(f2fs *f)
{
    const uint8_t *s = f->buf + 1024, *cp = f->cp;
    uint64_t user = rd_le64(cp + 8), main_blocks = (uint64_t)f->main_segs * SEG_BLOCKS;
    uint32_t encoding, encoding_flags;

    /* The two superblocks are the same. */
    if (read_block(f, 0, f->buf) || read_block(f, 1, f->dir) || memcmp(s, f->dir + 1024, BLOCK - 1024))
        return false;
    if (f->feature & ~FEATURE_WRITABLE)
        return false;
    encoding = rd_le16(s + 2758);
    encoding_flags = rd_le16(s + 2760);
    if (f->feature & FEATURE_CASEFOLD ? encoding != 1 || (encoding_flags & ~3u) : encoding || encoding_flags)
        return false;
    if (!rd_le32(s + 96) || rd_le32(s + 96) >= f->max_nid || !rd_le32(s + 24) || rd_le32(s + 28) != 1 ||
        (uint64_t)rd_le32(s + 44) * rd_le32(s + 24) != f->main_segs || f->blocks >= COMPRESS_ADDR ||
        f->main - rd_le32(s + 88) < f->main_segs)
        return false;
    for (int i = 0; i < 3; i++)
        if (rd_le32(s + 2745 + i * 4) >= f->max_nid)        /* quota files */
            return false;
    if (!user || user >= main_blocks || rd_le64(cp + 16) > user || rd_le32(cp + 32) > f->main_segs ||
        rd_le32(cp + 144) > f->max_nid || rd_le32(cp + 148) > rd_le32(cp + 144) ||
        user + (uint64_t)rd_le32(cp + 28) * SEG_BLOCKS != main_blocks)
        return false;
    return !(f->cp_flags & CP_UNSOUND);
}

static int f2fs_mount(wvd_source *dev, void **fs, wvd_fs_node *root, bool *writable)
{
    f2fs *f = *fs = wvd_alloc(sizeof(*f));
    int r, r2;

    if (!f)
        return WVD_ENOMEM;
    f->dev = dev;
    f->segment = UINT32_MAX;
    root->id = 0;
    for (int i = 0; i < 2; i++) {
        r = read_block(f, i, f->inode);
        r2 = r ? r : parse_super(f, f->inode + 1024);
        if (!r2) {
            root->id = rd_le32(f->inode + 1024 + 96);
            root->dir = true;
            break;
        }
        if (r2 != WVD_ECORRUPT || i)
            return r2;
    }
    r = load_checkpoint(f);
    if (r)
        return r;
    /*
     * Also without a clean unmount, as when another system was started from a running Android: the checkpoint is
     * consistent, and f2fs does not use a block of it for anything else before the next checkpoint, so what is written to
     * the blocks of a file goes to that file. If a file was changed and synced after the checkpoint, a mount recovers that
     * later version, and what was written to the old blocks is lost: wvd_fs_open_file has a writer do that first, and
     * such a volume is not writable for this reader.
     */
    /*
     * Writable only if the writer would take the volume, and would move and free nothing when it opens it: no orphans to
     * reclaim, no chain to recover, and not the checkpoint of a fast boot, which it writes anew. A checkpoint without the
     * mark of an unmount it writes anew, too, but that changes no block of a file, and a running Android never has the mark.
     */
    *writable = writer_takes(f) && !(f->cp_flags & CP_FASTBOOT) && !journal_twice(f->nat_journal, 13) &&
                !journal_twice(f->sit_journal, 78) && only_large_orphans(f);
    if (*writable) {
        bool pending;

        r = sync_pending(f, &pending);
        if (r)
            return r;
        *writable = !pending;
    }
    r = read_node(f, (uint32_t)root->id, (uint32_t)root->id, f->inode);
    if (r)
        return r;
    root->size = rd_le64(f->inode + 16);
    return (rd_le16(f->inode) & 0xF000) == 0x4000 ? WVD_OK : WVD_ECORRUPT;
}

static void f2fs_unmount(void *fs)
{
    f2fs *f = fs;

    wvd_free(f->path);
    wvd_free(f->current);
    wvd_free(f->sums);
    wvd_free(f->cp);
    wvd_free(f);
}

/* Words of the address area of f->inode that are taken by extra attributes, and at its end by attributes. */
static int inode_layout(const f2fs *f, uint32_t *extra, uint32_t *xattr)
{
    uint8_t flags = f->inode[3];

    *extra = *xattr = 0;
    if (flags & INLINE_EXTRA) {
        uint32_t bytes = rd_le16(f->inode + INODE_ADDR);

        if (!(f->feature & FEATURE_EXTRA) || bytes < 4 || bytes > 36 || bytes % 4)
            return WVD_ECORRUPT;
        *extra = bytes / 4;
    }
    if (f->feature & FEATURE_FLEXIBLE_XATTR) {
        if (*extra)
            *xattr = rd_le16(f->inode + INODE_ADDR + 2);
    } else if (flags & (INLINE_XATTR | INLINE_DENTRY)) {
        *xattr = 50;
    }
    return *extra + *xattr < INODE_ADDRS ? WVD_OK : WVD_ECORRUPT;
}

/* owner: the node that the pointer is in, and which of its pointers it is */
typedef struct owner { uint32_t nid, slot; uint8_t version; } owner;

static int add_address(f2fs *f, uint32_t block, const owner *by, uint64_t *logical, wvd_fs_map *map)
{
    uint64_t at = (*logical)++;
    int r;

    if (!block || !wvd_fs_map_wants(map, at * BLOCK, BLOCK))
        return WVD_OK;
    if (block == NEW_ADDR || block == COMPRESS_ADDR)
        return block == COMPRESS_ADDR ? WVD_EUNSUPP : WVD_OK;   /* reserved, but without a place: a hole for us */
    r = check_block(f, block, false);
    if (!r && map->write)
        r = prove_data(f, block, by->nid, by->version, by->slot);
    return r ? r : wvd_fs_map_add(f->dev, map, at * BLOCK, (uint64_t)block * BLOCK, BLOCK, false);
}

/* How many nodes a tree of this level has, itself counted. */
static uint32_t tree_nodes(uint32_t level)
{
    return level ? 1 + ADDRS * tree_nodes(level - 1) : 1;
}

/*
 * Level 0 is a node of block addresses, 1 one of node ids, and so on. noffset: its number among the nodes of the file, in the
 * order of the tree, as its footer has it.
 */
static int walk_node(f2fs *f, uint32_t nid, uint32_t ino, uint32_t level, uint32_t noffset, uint64_t *logical, uint64_t end,
                     wvd_fs_map *map)
{
    uint8_t *b = f->node[level];
    owner by = { .nid = nid };
    int r = WVD_OK;

    if (*logical >= end)
        return WVD_OK;
    uint64_t span = ADDRS;

    for (uint32_t i = 0; i < level; i++)
        span *= ADDRS;
    if (!nid || !wvd_fs_map_wants(map, *logical * BLOCK, span * BLOCK)) {    /* none, or nothing of it asked for */
        *logical += span;
        return WVD_OK;
    }
    r = read_node(f, nid, ino, b);
    by.version = f->version;
    if (!r && map->write)
        r = prove_node(f, b, nid, noffset);
    for (uint32_t i = 0; !r && i < ADDRS && *logical < end; i++) {
        uint32_t v = rd_le32(b + i * 4);

        by.slot = i;
        r = level ? walk_node(f, v, ino, level - 1, noffset + 1 + i * tree_nodes(level - 1), logical, end, map)
                  : add_address(f, v, &by, logical, map);
    }
    return r;
}

/* The blocks of one file or folder; for one that is to be written, proved to be its own. */
static int map_node(void *fs, const wvd_fs_node *node, wvd_fs_map *map)
{
    static const uint8_t levels[5] = { 0, 0, 1, 1, 2 };
    /* the numbers of the five nodes that the inode points to: each tree has its own right behind the one before */
    static const uint32_t first[5] = { 1, 2, 3, 3 + (1 + ADDRS), 3 + 2 * (1 + ADDRS) };
    f2fs *f = fs;
    owner by = { .nid = (uint32_t)node->id };
    uint32_t ino = (uint32_t)node->id, extra = 0, xattr = 0, type;
    uint64_t logical = 0, end = node->size / BLOCK + !!(node->size % BLOCK);
    int r = read_node(f, ino, ino, f->inode);

    if (!r)
        r = inode_layout(f, &extra, &xattr);
    if (r)
        return r;
    by.version = f->version;
    if (map->write) {
        r = inode_sum_ok(f) ? prove_node(f, f->inode, ino, 0) : WVD_ECORRUPT;
        if (r)
            return r;
    }
    type = rd_le16(f->inode) & 0xF000;
    if ((type != 0x8000 && type != 0x4000) || (f->inode[2] & (ADVISE_ENCRYPT | ADVISE_VERITY)) ||
        (f->inode[3] & (INLINE_DATA | INLINE_DENTRY)) || (rd_le32(f->inode + 80) & FL_COMPRESSED))
        return node->size ? WVD_EUNSUPP : WVD_OK;      /* an empty file has no blocks */
    map->size = node->size;
    for (uint32_t i = 0; !r && i < INODE_ADDRS - extra - xattr && logical < end; i++) {
        by.slot = i;
        r = add_address(f, rd_le32(f->inode + INODE_ADDR + (extra + i) * 4), &by, &logical, map);
    }
    for (uint32_t i = 0; !r && i < 5; i++)
        r = walk_node(f, rd_le32(f->inode + INODE_NID + i * 4), ino, levels[i], first[i], &logical, end, map);
    return !r && logical < end ? WVD_ECORRUPT : r;
}

/*
 * What is written goes by the names on the way to the file, too: with a block of a folder that is another one's, the name
 * may lead to the wrong file. So the folders are proved like the file itself.
 */
static int f2fs_map(void *fs, const wvd_fs_node *node, wvd_fs_map *map)
{
    f2fs *f = fs;
    int r = WVD_OK;

    for (uint32_t i = 0; !r && map->write && i < f->depth; i++) {
        wvd_fs_node folder = { .id = f->path[i].ino, .size = f->path[i].size, .dir = true };
        wvd_fs_map blocks = { .write = true };

        r = map_node(f, &folder, &blocks);
        wvd_fs_map_free(&blocks);
        if (r == WVD_EUNSUPP)           /* its names are in the inode: that is proved */
            r = WVD_OK;
    }
    return r ? r : map_node(f, node, map);
}

static uint8_t fold(uint8_t c)
{
    return c >= 'a' && c <= 'z' ? (uint8_t)(c - 32) : c;
}

/*
 * The name that is looked for. In a folder that ignores case, folded is its folded form, as the writer makes it; folded_length
 * 0 where there is none, and then only the case of ASCII letters is ignored.
 */
typedef struct wanted {
    const char *name;
    size_t len, folded_length;
    bool casefold, strict;
    const uint8_t *folded;              /* of name, when folded_length */
    uint8_t *candidate;                 /* room to fold a name of the folder into */
} wanted;

static bool same_name(const wanted *w, const uint8_t *name, uint32_t n)
{
    if (n == w->len && !memcmp(name, w->name, n))
        return true;
    if (w->folded_length && n <= 255) {
        size_t length = 0;

        if (!wvd_f2fs_fold(name, n, w->strict, w->candidate, &length))
            return length == w->folded_length && !memcmp(w->candidate, w->folded, length);
    }
    if (n != w->len)
        return false;
    for (uint32_t k = 0; k < n; k++) {
        uint8_t c = name[k], d = (uint8_t)w->name[k];

        if (w->casefold ? fold(c) != fold(d) : c != d)
            return false;
    }
    return true;
}

/* b: bitmap, dentries of 11 bytes, names in slots of 8 bytes. ino stays 0 when the name is not there. */
static int scan_dentries(const uint8_t *b, uint32_t dentries, uint32_t names, uint32_t count, const wanted *w, uint32_t *ino)
{
    for (uint32_t i = 0; i < count;) {
        const uint8_t *e = b + dentries + i * 11;
        uint32_t n = rd_le16(e + 8), slots = (n + 7) / 8;

        if (!(b[i / 8] >> (i % 8) & 1) || !n) {
            i++;
            continue;
        }
        if (slots > count - i)
            return WVD_ECORRUPT;
        if (same_name(w, b + names + i * 8, n)) {
            *ino = rd_le32(e + 4);
            return *ino ? WVD_OK : WVD_ECORRUPT;
        }
        i += slots;
    }
    return WVD_OK;
}

static int f2fs_lookup(void *fs, const wvd_fs_node *dir, const char *name, size_t len, wvd_fs_node *out)
{
    f2fs *f = fs;
    uint32_t nid = (uint32_t)dir->id, extra = 0, xattr = 0, ino = 0;
    wanted w = { .name = name, .len = len };
    int r;

    if (len > 255 || dir->size > MAX_DIR_SIZE)
        return len > 255 ? WVD_ENOENT : WVD_ECORRUPT;
    r = read_node(f, nid, nid, f->inode);
    if (!r)
        r = inode_layout(f, &extra, &xattr);
    if (r)
        return r;
    if (f->inode[2] & ADVISE_ENCRYPT)   /* the names, too */
        return WVD_EUNSUPP;
    if (f->depth == f->room) {
        struct folder *more = wvd_alloc((size_t)(f->room + 16) * sizeof(*more));

        if (!more)
            return WVD_ENOMEM;
        if (f->depth)
            memcpy(more, f->path, (size_t)f->depth * sizeof(*more));
        wvd_free(f->path);
        f->path = more;
        f->room += 16;
    }
    f->path[f->depth++] = (struct folder){ nid, dir->size };
    w.casefold = rd_le32(f->inode + 80) & FL_CASEFOLD;
    w.strict = f->encoding_flags & ENCODING_STRICT;
    w.folded = f->wanted;
    w.candidate = f->candidate;
    if (w.casefold && (f->feature & FEATURE_CASEFOLD) && f->encoding == ENCODING_UTF8_12_1 &&
        wvd_f2fs_fold((const uint8_t *)name, len, w.strict, f->wanted, &w.folded_length))
        w.folded_length = 0;
    if (f->inode[3] & INLINE_DENTRY) {
        uint32_t room = (INODE_ADDRS - extra - xattr - 1) * 4, count = room * 8 / (19 * 8 + 1), names = room - count * 8;

        r = scan_dentries(f->inode + INODE_ADDR + (extra + 1) * 4, names - count * 11, names, count, &w, &ino);
    } else {
        wvd_fs_map map = { 0 };

        r = dir->size % BLOCK ? WVD_ECORRUPT : f2fs_map(f, dir, &map);
        for (uint32_t i = 0; !r && !ino && i < map.count; i++) {        /* a hash table with holes */
            for (uint64_t at = 0; !r && !ino && at < map.ext[i].length; at += BLOCK) {
                r = wvd_src_read(f->dev, map.ext[i].physical + at, f->dir, BLOCK);
                if (!r)
                    r = scan_dentries(f->dir, 30, 30 + 214 * 11, 214, &w, &ino);
            }
        }
        wvd_fs_map_free(&map);
    }
    if (!r && !ino)
        r = WVD_ENOENT;
    if (!r)
        r = read_node(f, ino, ino, f->inode);
    if (!r) {
        out->id = ino;
        out->dir = (rd_le16(f->inode) & 0xF000) == 0x4000;
        out->size = rd_le64(f->inode + 16);
    }
    return r;
}

const wvd_fs_driver wvd_fs_f2fs = {
    .name = "f2fs",
    .grows = true,
    .probe = f2fs_probe,
    .mount = f2fs_mount,
    .unmount = f2fs_unmount,
    .lookup = f2fs_lookup,
    .map = f2fs_map,
};
