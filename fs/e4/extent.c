/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Extent trees of any depth, and allocation in runs. This takes the place of the part of auxos's block-map.c that knew only
 * the four extents in the inode, and one block at a time.
 *
 * The extents of a file in use are a sorted list in memory, each as it is on the disk. Changes are made to the list;
 * ext_tree_sync, called before the inode is written, makes the blocks of the tree from it, and writes those that changed.
 */
#include "ext4.h"

#define WRITTEN_MAX 32768u
#define UNWRITTEN_MAX 32767u
#define NO_CHANGE UINT32_MAX

typedef struct extent { uint32_t first, len; uint64_t phys; bool unwritten; } extent;
typedef struct level { uint64_t *block; uint32_t count, room; } level;

struct ext_map {
    extent *e;
    uint32_t count, room;
    uint32_t lo, hi;                    /* what changed since the tree was written; hi is UINT32_MAX when entries moved */
    bool gap;                           /* a leaf as Linux left it has room, */
    bool loose;                         /* and others follow: entries are not where ext_tree_sync puts them */
    level tree[EXT_MAX_EXTENT_DEPTH + 1];       /* its blocks: the leaves, then the levels above */
};

void ext_map_drop(ext_node *node)
{
    if (!node->map)
        return;
    for (int i = 0; i <= (int)EXT_MAX_EXTENT_DEPTH; i++)
        free(node->map->tree[i].block);
    free(node->map->e);
    free(node->map);
    node->map = NULL;
}

/* ---- runs of blocks ---- */

static uint64_t group_start(const ext_super *sb, uint32_t g) { return sb->first_data_block + (uint64_t)g * sb->blocks_per_group; }

static bool bit_get(const uint8_t *b, uint32_t i) { return b[i >> 3] >> (i & 7) & 1; }

/* Blocks freed by the transaction in progress still belong to their old owner if the power goes now. */
static void mark_busy(const ext_super *sb, uint8_t *bitmap, uint64_t start, uint32_t bits)
{
    for (uint32_t i = 0; i < sb->freed_count; i++) {
        uint64_t a = sb->freed[i].start, b = a + sb->freed[i].count;

        for (uint64_t k = a > start ? a : start; k < b && k < start + bits; k++)
            bitmap[(k - start) >> 3] |= (uint8_t)(1u << ((k - start) & 7));
    }
}

/* The first run of free blocks at or behind from that has want blocks, or else the longest. */
static uint32_t find_run(const uint8_t *b, uint32_t from, uint32_t bits, uint32_t want, uint32_t *len)
{
    uint32_t best = 0;

    *len = 0;
    for (uint32_t i = from; i < bits;) {
        uint32_t n = 0;

        if (!(i & 7) && b[i >> 3] == 0xFF) {
            i += 8;
            continue;
        }
        if (bit_get(b, i)) {
            i++;
            continue;
        }
        while (n < want && i + n < bits && !bit_get(b, i + n))
            n++;
        if (n > *len) {
            *len = n;
            best = i;
            if (n >= want)
                break;
        }
        i += n;
    }
    return best;
}

/*
 * None of the blocks holds what the file system keeps for itself. ext_data_block says so of one block; a run may have both
 * ends outside and such blocks in its middle: with flex_bg the bitmaps and inodes of a group may lie anywhere.
 */
static bool data_run(ext_super *sb, uint64_t start, uint64_t count)
{
    const uint64_t tables = ((uint64_t)sb->inodes_per_group * sb->inode_size + sb->block_size - 1) / sb->block_size;
    const uint64_t end = start + count;
    uint64_t block;

    if (!ext_data_block(sb, start) || !ext_data_block(sb, end - 1))
        return false;
    for (uint32_t g = 0; g < sb->group_count; g++) {
        const ext_group *x = &sb->groups[g];

        if ((x->block_bitmap >= start && x->block_bitmap < end) || (x->inode_bitmap >= start && x->inode_bitmap < end) ||
            (x->inode_table < end && x->inode_table + tables > start))
            return false;
    }
    for (size_t i = 0; i < sb->journal_range_count; i++)
        if (sb->journal_ranges[i].start < end && sb->journal_ranges[i].start + sb->journal_ranges[i].count > start)
            return false;
    /* The copies of the superblock and the descriptors are at the start of their groups. */
    block = start + sb->blocks_per_group - (start - sb->first_data_block) % sb->blocks_per_group;
    for (; block < end; block += sb->blocks_per_group)
        if (ext_fixed_metadata_block(sb, block))
            return false;
    return true;
}

/* Take up to want blocks in one piece, at goal if they are free. */
int ext_alloc_run(ext_super *sb, uint64_t goal, uint32_t want, uint64_t *start, uint32_t *got)
{
    uint32_t home = goal >= sb->first_data_block && goal < sb->blocks_count ? (uint32_t)((goal - sb->first_data_block) / sb->blocks_per_group) : 0;
    uint8_t *raw = malloc(sb->block_size), *busy = malloc(sb->block_size);
    int r = raw && busy ? ENOSPC : ENOMEM;

    if (!want && r == ENOSPC)
        r = EINVAL;                     /* a search for nothing would not end */
    /* First a group that has all of it in one piece, then the best there is. */
    for (int pass = 0; r == ENOSPC && pass < 2; pass++)
        for (uint32_t n = 0; r == ENOSPC && n < sb->group_count; n++) {
            uint32_t g = (home + n) % sb->group_count, bits, at = 0, len = 0, from;
            uint64_t first = group_start(sb, g);

            if (!sb->groups[g].free_blocks || (!pass && sb->groups[g].free_blocks < want))
                continue;
            if (sb->groups[g].flags & EXT_BG_BLOCK_UNINIT) {
                int e = ext_group_init_block_bitmap(sb, g);

                if (e) {
                    r = e;
                    break;
                }
            }
            bits = (uint32_t)MIN((uint64_t)sb->blocks_per_group, sb->blocks_count - first);
            r = ext_block_read(sb, sb->groups[g].block_bitmap, raw);
            if (!r)
                r = ext_group_verify_bitmap(sb, g, true, raw);
            if (r)
                break;
            r = ENOSPC;
            memcpy(busy, raw, sb->block_size);
            mark_busy(sb, busy, first, bits);
            from = n || goal < first ? 0 : (uint32_t)(goal - first);
            at = find_run(busy, from, bits, want, &len);
            if (from && len < want) {
                uint32_t l2, a2 = find_run(busy, 0, bits, want, &l2);

                /* What follows the goal is worth more than a longer piece elsewhere. */
                if (l2 > len && !(len && at == from)) {
                    at = a2;
                    len = l2;
                }
            }
            if (!len || (!pass && len < want && !(goal && first + at == goal)))
                continue;
            if (ext_fixed_metadata_block(sb, first + at) || !data_run(sb, first + at, len)) {
                r = EUCLEAN;
                break;
            }
            for (uint32_t i = 0; i < len; i++)
                raw[(at + i) >> 3] |= (uint8_t)(1u << ((at + i) & 7));
            r = ext_bitmap_store(sb, sb->groups[g].block_bitmap, raw);
            if (r)
                break;
            sb->groups[g].block_bitmap_dirty = true;
            sb->groups[g].free_blocks -= len;
            sb->free_blocks -= len;
            r = ext_group_sync(sb, g);
            if (!r)
                r = ext_super_sync(sb, false);
            /* Without a journal: that the blocks are taken is on the disk before anything can point at them. */
            if (!r && !sb->journal_active)
                r = ext_flush_media(sb);
            *start = first + at;
            *got = len;
        }
    free(raw);
    free(busy);
    return r;
}

static int keep_freed(ext_super *sb, uint64_t start, uint32_t count)
{
    /* A classic map gives back one block at a time. */
    if (sb->freed_count) {
        ext_block_range *last = &sb->freed[sb->freed_count - 1];

        if (last->start + last->count == start && (uint64_t)last->count + count <= sb->blocks_per_group) {
            last->count += count;
            return 0;
        }
    }
    if (sb->freed_count == sb->freed_room) {
        uint32_t room = sb->freed_room ? sb->freed_room * 2 : 64;
        ext_block_range *p = realloc(sb->freed, room * sizeof(*p));

        if (!p)
            return ENOMEM;
        sb->freed = p;
        sb->freed_room = room;
    }
    sb->freed[sb->freed_count++] = (ext_block_range){ start, count };
    return 0;
}

static int release_run(ext_super *sb, uint64_t start, uint64_t count)
{
    uint8_t *raw;
    int r = 0;

    raw = malloc(sb->block_size);
    if (!raw)
        return ENOMEM;
    while (!r && count) {
        uint32_t g = (uint32_t)((start - sb->first_data_block) / sb->blocks_per_group), at = (uint32_t)(start - group_start(sb, g));
        uint32_t n = (uint32_t)MIN(count, (uint64_t)(sb->blocks_per_group - at));

        if (!data_run(sb, start, n))
            r = EUCLEAN;
        if (!r)
            r = ext_block_read(sb, sb->groups[g].block_bitmap, raw);
        if (!r)
            r = ext_group_verify_bitmap(sb, g, true, raw);
        for (uint32_t i = 0; !r && i < n; i++) {
            if (!bit_get(raw, at + i))
                r = EUCLEAN;
            raw[(at + i) >> 3] &= (uint8_t)~(1u << ((at + i) & 7));
        }
        if (!r)
            r = ext_bitmap_store(sb, sb->groups[g].block_bitmap, raw);
        if (r)
            break;
        sb->groups[g].block_bitmap_dirty = true;
        sb->groups[g].free_blocks += n;
        sb->free_blocks += n;
        r = ext_group_sync(sb, g);
        if (!r && sb->journal_active && sb->txn_depth)
            r = keep_freed(sb, start, n);
        start += n;
        count -= n;
    }
    free(raw);
    return r ? r : ext_super_sync(sb, false);
}

int ext_free_run(ext_super *sb, uint64_t start, uint64_t count)
{
    int r = 0;

    if (sb->read_only)
        return EROFS;
    if (start < sb->first_data_block || start >= sb->blocks_count || count > sb->blocks_count - start)
        return EUCLEAN;
    if (!sb->journal_active) {
        /* The pointers have to be gone first: in a transaction, ext_free_pending does that at its end. */
        if (sb->txn_depth) {
            while (!r && count) {
                uint32_t n = (uint32_t)MIN(count, (uint64_t)sb->blocks_per_group);

                r = keep_freed(sb, start, n);
                start += n;
                count -= n;
            }
            return r;
        }
        r = ext_flush_media(sb);
    }
    return r ? r : release_run(sb, start, count);
}

/* Without a journal: what the transaction freed is given back, now that nothing on the disk refers to it. */
int ext_free_pending(ext_super *sb)
{
    uint32_t n = sb->freed_count;
    int r = n ? ext_flush_media(sb) : 0;

    for (uint32_t i = 0; !r && i < n; i++)
        r = release_run(sb, sb->freed[i].start, sb->freed[i].count);
    sb->freed_count = 0;
    return r;
}

/* Without a journal, writes reach the disk in any order: what is written after this comes after what was written before. */
int ext_order(ext_super *sb)
{
    return sb->journal_active ? 0 : ext_flush_media(sb);
}

/* ---- the list ---- */

static int room_for(struct ext_map *m, uint32_t more)
{
    uint32_t room = m->room ? m->room : 16;
    extent *e;

    if (m->count + more <= m->room)
        return 0;
    while (room < m->count + more)
        room *= 2;
    e = realloc(m->e, room * sizeof(*e));
    if (!e)
        return ENOMEM;
    m->e = e;
    m->room = room;
    return 0;
}

static void changed(struct ext_map *m, uint32_t at, bool moved)
{
    if (m->lo == NO_CHANGE) {
        m->lo = at;
        m->hi = moved ? UINT32_MAX : at;
        return;
    }
    if (at < m->lo)
        m->lo = at;
    if (moved)
        m->hi = UINT32_MAX;
    else if (at > m->hi)
        m->hi = at;
}

/* The first extent that ends behind logical */
static uint32_t find(const struct ext_map *m, uint32_t logical)
{
    uint32_t lo = 0, hi = m->count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if ((uint64_t)m->e[mid].first + m->e[mid].len <= logical)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static int load_node(ext_node *node, struct ext_map *m, const uint8_t *raw, size_t bytes, unsigned depth, uint64_t *next)
{
    ext_super *sb = node->sb;
    uint16_t entries, d;
    uint8_t *child = NULL;
    int r = ext_extent_header(raw, bytes, depth, &entries, &d);

    if (!r && !depth)
        r = room_for(m, entries);
    if (!r && !depth) {
        m->loose |= m->gap;
        m->gap = entries != (bytes - 12) / 12;
    }
    if (!r && depth && !(child = malloc(sb->block_size)))
        r = ENOMEM;
    for (uint32_t i = 0; !r && i < entries; i++) {
        const uint8_t *p = raw + 12 + i * 12;

        if (depth) {
            uint64_t block = ext_get_le32(p + 4) | (uint64_t)ext_get_le16(p + 8) << 32;
            level *l = &m->tree[depth - 1];

            if (!ext_data_block(sb, block)) {
                r = EUCLEAN;
                break;
            }
            if (l->count == l->room) {
                uint32_t room = l->room ? l->room * 2 : 8;
                uint64_t *b = realloc(l->block, room * sizeof(*b));

                if (!b) {
                    r = ENOMEM;
                    break;
                }
                l->block = b;
                l->room = room;
            }
            l->block[l->count++] = block;
            r = ext_block_read(sb, block, child);
            if (!r)
                r = ext_extent_csum_verify(node, child);
            if (!r)
                r = load_node(node, m, child, sb->block_size, depth - 1, next);
        } else {
            extent *e = &m->e[m->count];
            uint32_t len = ext_get_le16(p + 4);

            e->first = ext_get_le32(p);
            e->unwritten = len > WRITTEN_MAX;
            e->len = e->unwritten ? len - WRITTEN_MAX : len;
            e->phys = ext_get_le32(p + 8) | (uint64_t)ext_get_le16(p + 6) << 32;
            if (!e->len || e->first < *next || e->phys >= sb->blocks_count || e->len > sb->blocks_count - e->phys ||
                (node != sb->journal && !data_run(sb, e->phys, e->len))) {
                r = EUCLEAN;
                break;
            }
            *next = (uint64_t)e->first + e->len;
            m->count++;
        }
    }
    free(child);
    return r;
}

static int load(ext_node *node)
{
    uint8_t root[60];
    uint64_t next = 0;
    int r;

    if (node->map)
        return 0;
    node->map = calloc(1, sizeof(*node->map));
    if (!node->map)
        return ENOMEM;
    node->map->lo = NO_CHANGE;
    ext_extent_root_load(node, root);
    if (ext_get_le16(root + 6) > EXT_MAX_EXTENT_DEPTH)
        r = EUCLEAN;
    else
        r = load_node(node, node->map, root, sizeof(root), ext_get_le16(root + 6), &next);
    if (r)
        ext_map_drop(node);
    return r;
}

/* Nothing is mapped in the range yet. */
static int insert(struct ext_map *m, uint32_t logical, uint64_t phys, uint32_t len, bool unwritten)
{
    const uint32_t max = unwritten ? UNWRITTEN_MAX : WRITTEN_MAX;
    uint32_t i = find(m, logical);

    if (i) {
        extent *p = &m->e[i - 1];

        if (p->unwritten == unwritten && p->first + p->len == logical && p->phys + p->len == phys && p->len < max) {
            uint32_t n = MIN(len, max - p->len);

            p->len += n;
            changed(m, i - 1, false);
            logical += n;
            phys += n;
            len -= n;
        }
    }
    if (len && i < m->count) {
        extent *q = &m->e[i];

        if (q->unwritten == unwritten && logical + len == q->first && phys + len == q->phys && q->len + len <= max) {
            q->first = logical;
            q->phys = phys;
            q->len += len;
            changed(m, i, false);
            return 0;
        }
    }
    while (len) {
        uint32_t n = MIN(len, max);
        int r = room_for(m, 1);

        if (r)
            return r;
        memmove(&m->e[i + 1], &m->e[i], (m->count - i) * sizeof(extent));
        m->e[i] = (extent){ logical, n, phys, unwritten };
        m->count++;
        changed(m, i, true);
        i++;
        logical += n;
        phys += n;
        len -= n;
    }
    return 0;
}

/* Take the range out of the list. The blocks stay as they are. */
static int cut_out(struct ext_map *m, uint32_t first, uint64_t end)
{
    int r = room_for(m, 1);

    for (uint32_t i = r ? 0 : find(m, first); !r && i < m->count && m->e[i].first < end;) {
        extent *e = &m->e[i];
        uint64_t stop = (uint64_t)e->first + e->len;

        if (e->first < first && stop > end) {
            memmove(e + 2, e + 1, (m->count - i - 1) * sizeof(extent));
            m->count++;
            e[1] = (extent){ (uint32_t)end, (uint32_t)(stop - end), e->phys + (end - e->first), e->unwritten };
            e->len = first - e->first;
            changed(m, i, true);
            break;
        }
        if (e->first < first) {
            e->len = first - e->first;
            changed(m, i++, false);
        } else if (stop > end) {
            e->phys += end - e->first;
            e->len = (uint32_t)(stop - end);
            e->first = (uint32_t)end;
            changed(m, i++, false);
        } else {
            memmove(e, e + 1, (m->count - i - 1) * sizeof(extent));
            m->count--;
            changed(m, i, true);
        }
    }
    return r;
}

/* ---- the tree ---- */

static void put_header(uint8_t *raw, uint32_t entries, uint32_t max, uint32_t depth)
{
    ext_put_le16(raw, EXT_EXT_MAGIC);
    ext_put_le16(raw + 2, (uint16_t)entries);
    ext_put_le16(raw + 4, (uint16_t)max);
    ext_put_le16(raw + 6, (uint16_t)depth);
    ext_put_le32(raw + 8, 0);
}

static void put_extents(uint8_t *raw, const struct ext_map *m, uint32_t from, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        const extent *e = &m->e[from + i];
        uint8_t *p = raw + 12 + i * 12;

        ext_put_le32(p, e->first);
        ext_put_le16(p + 4, (uint16_t)(e->unwritten ? e->len + WRITTEN_MAX : e->len));
        ext_put_le16(p + 6, (uint16_t)(e->phys >> 32));
        ext_put_le32(p + 8, (uint32_t)e->phys);
    }
}

/* Entries of depth d for the n blocks from on of the level below. Each of those has span extents below it. */
static void put_index(uint8_t *raw, const struct ext_map *m, const level *below, uint32_t from, uint32_t n, uint64_t span)
{
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *p = raw + 12 + i * 12;

        ext_put_le32(p, m->e[(from + i) * span].first);
        ext_put_le32(p + 4, (uint32_t)below->block[from + i]);
        ext_put_le16(p + 8, (uint16_t)(below->block[from + i] >> 32));
        ext_put_le16(p + 10, 0);
    }
}

static int resize_level(ext_node *node, level *l, uint32_t want, uint64_t goal)
{
    int r = 0;

    while (!r && l->count > want) {
        r = ext_free_run(node->sb, l->block[l->count - 1], 1);
        if (!r) {
            l->count--;
            ext_node_del_sector(node);
        }
    }
    if (!r && want > l->room) {
        uint32_t room = MAX(want, l->room * 2);
        uint64_t *b = realloc(l->block, room * sizeof(*b));

        if (!b)
            return ENOMEM;
        l->block = b;
        l->room = room;
    }
    while (!r && l->count < want) {
        uint32_t got;

        r = ext_alloc_run(node->sb, goal, 1, &l->block[l->count], &got);
        if (!r) {
            l->count++;
            node->sectors += node->sb->block_size / 512;
        }
    }
    return r;
}

/*
 * May a tree be written over itself, so that it is whole after any one of the writes? No block may be added, every leaf
 * has to start where it did, so that no index changes but at its end, and at most one leaf may differ: no entry goes from
 * one block to another. Where leaves go, the one that differs is the last that stays, and it only loses its end. Each block
 * of the levels above keeps what it points at, but for the last, which may lose entries at its end: the blocks up there are
 * filled anew from the count, which need not be how the tree on the disk shares them out.
 */
static int in_place(ext_node *node, uint32_t depth, const uint32_t *want, bool *safe)
{
    ext_super *sb = node->sb;
    const struct ext_map *m = node->map;
    const uint32_t max = (sb->block_size - 12) / 12;
    uint8_t *now, *old;
    uint32_t differ = 0;
    int r = 0;

    *safe = false;
    for (uint32_t d = 0; d < depth; d++)
        if (want[d] > m->tree[d].count)
            return 0;
    now = malloc(sb->block_size);
    old = malloc(sb->block_size);
    if (!now || !old)
        r = ENOMEM;
    *safe = !r;
    for (uint32_t i = 0; !r && *safe && depth && i < want[0]; i++) {
        const uint32_t n = MIN(max, m->count - i * max);
        const uint8_t *a = now + 12, *b = old + 12;
        uint32_t was, len, had;

        memset(now, 0, sb->block_size);
        put_extents(now, m, i * max, n);
        r = ext_block_read(sb, m->tree[0].block[i], old);
        if (r)
            break;
        was = ext_get_le16(old + 2);
        if (n == was && !memcmp(a, b, (size_t)n * 12))
            continue;
        if (differ++ || ext_get_le32(a) != ext_get_le32(b))
            *safe = false;
        else if (want[0] < m->tree[0].count) {
            /* All but the last as they were, and that one in the same place and no longer. */
            a += (size_t)(n - 1) * 12;
            b += (size_t)(n - 1) * 12;
            len = ext_get_le16(a + 4);
            had = n <= was ? ext_get_le16(b + 4) : 0;
            *safe = i == want[0] - 1 && n <= was && !memcmp(now + 12, old + 12, (size_t)(n - 1) * 12) && !memcmp(a, b, 4) &&
                    !memcmp(a + 6, b + 6, 6) && len <= had && (len > WRITTEN_MAX) == (had > WRITTEN_MAX);
        }
    }
    for (uint64_t d = 1, span = max; !r && *safe && d < depth; d++, span *= max)
        for (uint32_t i = 0; !r && *safe && i < want[d]; i++) {
            const uint32_t n = MIN(max, want[d - 1] - i * max);
            uint32_t was;

            memset(now, 0, sb->block_size);
            put_index(now, m, &m->tree[d - 1], i * max, n, span);
            r = ext_block_read(sb, m->tree[d].block[i], old);
            if (r)
                break;
            was = ext_get_le16(old + 2);
            if (n > was || (n < was && i != want[d] - 1))
                *safe = false;
            for (uint32_t k = 0; *safe && k < n; k++)
                *safe = !memcmp(now + 12 + k * 12, old + 12 + k * 12, 10);     /* where it starts, and in which block */
        }
    free(now);
    free(old);
    return r;
}

/* Leaf i of the tree. */
static int write_leaf(ext_node *node, uint32_t i, uint8_t *raw)
{
    ext_super *sb = node->sb;
    const struct ext_map *m = node->map;
    const uint32_t max = (sb->block_size - 12) / 12;
    const uint32_t n = MIN(max, m->count - i * max);

    memset(raw, 0, sb->block_size);
    put_header(raw, n, max, 0);
    put_extents(raw, m, i * max, n);
    ext_extent_csum_set(node, raw);
    return ext_block_write(sb, m->tree[0].block[i], raw);
}

/* The blocks of level d of the tree, at least 1, from block `from` on: each names blocks of the level below. */
static int write_index(ext_node *node, uint32_t d, uint32_t from, const uint32_t *want, uint8_t *raw)
{
    ext_super *sb = node->sb;
    const struct ext_map *m = node->map;
    const uint32_t max = (sb->block_size - 12) / 12;
    uint64_t span = 1;
    int r = 0;

    for (uint32_t k = 0; k < d; k++)
        span *= max;
    for (uint32_t i = from; !r && i < want[d]; i++) {
        uint32_t n = MIN(max, want[d - 1] - i * max);

        memset(raw, 0, sb->block_size);
        put_header(raw, n, max, d);
        put_index(raw, m, &m->tree[d - 1], i * max, n, span);
        ext_extent_csum_set(node, raw);
        r = ext_block_write(sb, m->tree[d].block[i], raw);
    }
    return r;
}

/* The root of a tree of that depth, into the inode that is in memory. */
static void store_root(ext_node *node, uint32_t depth, const uint32_t *want)
{
    const struct ext_map *m = node->map;
    const uint32_t max = (node->sb->block_size - 12) / 12;
    uint8_t root[60] = { 0 };
    uint64_t span = 1;

    for (uint32_t k = 0; k < depth; k++)
        span *= max;
    put_header(root, depth ? want[depth - 1] : m->count, 4, depth);
    if (depth)
        put_index(root, m, &m->tree[depth - 1], 0, want[depth - 1], span);
    else
        put_extents(root, m, 0, m->count);
    ext_extent_root_store(node, root);
}

/*
 * A shorter tree that differs from the one on the disk only in the last block of each level: those are written to free blocks,
 * one for each level, and the new length and the root that names them go into the inode in one write. Every state in between
 * is the old file or the new one; at most some blocks stay taken. Up to that write, a failure leaves the old tree in use and
 * the new blocks free.
 */
static int copy_path(ext_node *node, uint32_t depth, const uint32_t *want, uint8_t *raw)
{
    ext_super *sb = node->sb;
    struct ext_map *m = node->map;
    uint64_t old[EXT_MAX_EXTENT_DEPTH + 1];
    uint32_t taken = 0, from;
    int r = 0;

    while (!r && taken < depth) {
        uint64_t *at = &m->tree[taken].block[want[taken] - 1], fresh;
        uint32_t got;

        r = ext_alloc_run(sb, *at, 1, &fresh, &got);
        if (!r) {
            old[taken++] = *at;
            *at = fresh;
        }
    }
    if (!r)
        r = write_leaf(node, want[0] - 1, raw);
    for (uint32_t d = 1; !r && d < depth; d++)
        r = write_index(node, d, want[d] - 1, want, raw);
    if (!r)
        r = ext_flush_media(sb);
    if (r) {
        while (taken) {
            uint64_t *at = &m->tree[--taken].block[want[taken] - 1];

            (void)release_run(sb, *at, 1);
            *at = old[taken];
        }
        return r;
    }
    store_root(node, depth, want);
    from = m->lo;
    m->lo = NO_CHANGE;                  /* the inode alone */
    r = ext_inode_sync(node);
    m->lo = from;                       /* after a failure the disk may have either tree: nothing is given back */
    if (!r)
        r = ext_flush_media(sb);
    for (uint32_t d = 0; !r && d < depth; d++)
        r = ext_free_run(sb, old[d], 1);
    return r;
}

int ext_tree_sync(ext_node *node)
{
    ext_super *sb = node->sb;
    struct ext_map *m = node->map;
    const uint32_t max = (sb->block_size - 12) / 12;
    uint32_t want[EXT_MAX_EXTENT_DEPTH + 1] = { 0 }, depth = 0, lo, hi;
    uint8_t *raw;
    bool over = false;                  /* the blocks of the tree are written over themselves, without a journal */
    int r = 0;

    if (!m || m->lo == NO_CHANGE)
        return 0;
    for (uint32_t n = m->count; n > 4; depth++) {
        if (depth == EXT_MAX_EXTENT_DEPTH)
            return EFBIG;
        n = (n + max - 1) / max;
        want[depth] = n;
    }
    lo = m->loose ? 0 : m->lo;
    hi = m->loose ? UINT32_MAX : m->hi;
    /*
     * Without a journal a tree is not changed in place: a new one is built, and the inode names it or the old one. With
     * no room for that, in place will do only where no entry goes from one block to another; otherwise nothing is written.
     */
    if (!sb->journal_active && sb->txn_depth) {
        uint64_t need = 0;

        for (uint32_t d = 0; d < depth; d++)
            need += want[d];
        if (need <= sb->free_blocks) {
            for (uint32_t d = 0; !r && d <= EXT_MAX_EXTENT_DEPTH; d++)
                r = resize_level(node, &m->tree[d], 0, 0);
            lo = 0;
            hi = UINT32_MAX;
        } else {
            bool safe;

            r = in_place(node, depth, want, &safe);
            if (r)
                return r;
            if (!safe) {
                sb->tree_refused = true;    /* the list has what the disk will not get */
                return ENOSPC;
            }
            /*
             * A file that gets shorter is not changed where it is: a repair after a stop in between could give it its old
             * length with a part of it missing. With no free block for each level, nothing is changed.
             */
            if (sb->shortening && depth > sb->free_blocks) {
                sb->tree_refused = true;
                return ENOSPC;
            }
            over = true;
        }
    }
    for (uint32_t d = 0; !r && d <= EXT_MAX_EXTENT_DEPTH; d++) {
        if (d < depth && want[d] > m->tree[d].count)
            hi = UINT32_MAX;
        r = resize_level(node, &m->tree[d], want[d], m->count ? m->e[0].phys : 0);
    }
    raw = r ? NULL : malloc(sb->block_size);
    if (!raw)
        return r ? r : ENOMEM;
    /*
     * A file that gets shorter on a volume without room for a second tree, but with a free block for each level: only the
     * path to the new end is made anew. The blocks kept for root count as free, as they do for ext_alloc_run.
     */
    if (over && sb->shortening && depth) {
        r = copy_path(node, depth, want, raw);
        free(raw);
        if (!r) {
            m->lo = NO_CHANGE;
            m->loose = false;
        }
        return r;
    }
    for (uint32_t i = depth ? lo / max : 0; !r && depth && i < want[0] && (hi == UINT32_MAX || i <= hi / max); i++)
        r = write_leaf(node, i, raw);
    for (uint32_t d = 1; !r && d < depth; d++)
        r = write_index(node, d, 0, want, raw);
    free(raw);
    if (!r && !sb->journal_active)
        r = ext_flush_media(sb);        /* blocks, bitmaps and what is new before the inode that names them */
    if (r)
        return r;
    store_root(node, depth, want);
    m->lo = NO_CHANGE;
    m->loose = false;
    return 0;
}

/* ---- for the rest of ext4 ---- */

int ext_extent_find(ext_node *node, uint32_t logical, uint64_t *phys, bool *unwritten, uint32_t *run)
{
    int r = load(node);
    uint32_t i;

    if (r)
        return r;
    if (logical == UINT32_MAX)          /* no file has this block, and nothing behind it could be counted */
        return EFBIG;
    i = find(node->map, logical);
    if (i < node->map->count && node->map->e[i].first <= logical) {
        const extent *e = &node->map->e[i];

        *phys = e->phys + (logical - e->first);
        *unwritten = e->unwritten;
        *run = e->first + e->len - logical;
    } else {
        *phys = 0;
        *unwritten = false;
        *run = i < node->map->count ? node->map->e[i].first - logical : UINT32_MAX - logical;
    }
    return 0;
}

/* Where the blocks of logical would best be: behind those in front of it. */
static uint64_t goal_for(const ext_node *node, uint32_t logical)
{
    uint32_t i = find(node->map, logical);

    if (i)
        return node->map->e[i - 1].phys + (logical - node->map->e[i - 1].first);
    return group_start(node->sb, (node->ino - 1) / node->sb->inodes_per_group);
}

int ext_extent_new(ext_node *node, uint32_t logical, uint32_t want, bool unwritten, uint64_t *phys, uint32_t *got)
{
    int r = load(node);

    if (!r)
        r = ext_alloc_run(node->sb, goal_for(node, logical), want, phys, got);
    if (r)
        return r;
    node->sectors += (uint64_t)*got * (node->sb->block_size / 512);
    if (node->map_blocks < (uint64_t)logical + *got)
        node->map_blocks = (uint64_t)logical + *got;
    return insert(node->map, logical, *phys, *got, unwritten);
}

int ext_extent_written(ext_node *node, uint32_t logical, uint64_t phys, uint32_t len)
{
    int r = load(node);

    if (!r)
        r = cut_out(node->map, logical, (uint64_t)logical + len);
    return r ? r : insert(node->map, logical, phys, len, false);
}

/* Give back everything from first on. */
int ext_extent_drop(ext_node *node, uint64_t first)
{
    extent *gone = NULL;
    uint32_t n = 0;
    struct ext_map *m;
    int r = load(node);

    if (r)
        return r;
    m = node->map;
    if (first <= UINT32_MAX) {
        uint32_t i = find(m, (uint32_t)first);

        n = m->count - i;
        gone = n ? malloc(n * sizeof(*gone)) : NULL;
        if (n && !gone)
            return ENOMEM;
        for (uint32_t k = 0; k < n; k++) {
            gone[k] = m->e[i + k];
            if (gone[k].first < first) {
                gone[k].phys += first - gone[k].first;
                gone[k].len -= (uint32_t)(first - gone[k].first);
            }
        }
        r = cut_out(m, (uint32_t)first, UINT64_MAX);
    }
    if (!r && node->map_blocks > first)
        node->map_blocks = first;
    for (uint32_t k = 0; !r && k < n; k++) {
        r = ext_free_run(node->sb, gone[k].phys, gone[k].len);
        node->sectors -= MIN(node->sectors, (uint64_t)gone[k].len * (node->sb->block_size / 512));
    }
    free(gone);
    return r ? r : ext_inode_sync(node);
}

/* How many blocks a new tree of the file takes, with more entries than it has now. */
int ext_tree_blocks(ext_node *node, uint32_t more, uint64_t *blocks)
{
    const uint32_t max = (node->sb->block_size - 12) / 12;
    int r = load(node);

    *blocks = 0;
    if (r)
        return r;
    for (uint64_t n = (uint64_t)node->map->count + more; n > 4;) {
        n = (n + max - 1) / max;
        *blocks += n;
    }
    return 0;
}

/* For ext_txn_preflight: blocks to allocate, and at most how many blocks of metadata that changes */
int ext_extent_preflight(ext_node *node, uint64_t first, uint64_t count, uint64_t *allocated, uint64_t *metadata)
{
    uint64_t left = count, at = first, holes = 0;
    int r = 0;

    while (!r && left) {
        uint64_t phys, n;
        bool unwritten;
        uint32_t run;

        r = ext_extent_find(node, (uint32_t)at, &phys, &unwritten, &run);
        if (r)
            break;
        n = MIN(left, (uint64_t)run);
        if (!n)
            break;
        if (!phys)
            holes += n;
        at += n;
        left -= n;
    }
    *allocated = holes;
    *metadata = 8 + (r ? 0 : (node->map->count + 2 * MIN(holes, 64u)) / ((node->sb->block_size - 12) / 12)) +
                2 * MIN(holes, (uint64_t)MIN(node->sb->group_count, 64u));
    return r;
}

/* Write to a file whose mapping is an extent tree, in pieces as large as they are on the disk. */
int ext_extent_write(ext_node *node, uint64_t offset, const uint8_t *data, size_t len)
{
    ext_super *sb = node->sb;
    const uint32_t bs = sb->block_size;
    uint8_t *edge = NULL;
    int r = 0;

    while (!r && len) {
        uint32_t logical = (uint32_t)(offset / bs), in = (uint32_t)(offset % bs), run, blocks;
        uint64_t phys;
        bool unwritten, fresh;
        size_t n;

        blocks = (uint32_t)MIN(((uint64_t)in + len + bs - 1) / bs, 32768ull);
        r = ext_extent_find(node, logical, &phys, &unwritten, &run);
        if (r)
            break;
        fresh = !phys;
        blocks = MIN(blocks, run);
        if (fresh) {
            r = ext_extent_new(node, logical, blocks, false, &phys, &blocks);
            if (r)
                break;
        }
        n = MIN(len, (size_t)blocks * bs - in);
        if ((fresh || unwritten) && (in || (in + n) % bs)) {
            /* What is not written to reads as zeros: the first or the last block, one at a time. */
            if (!edge && !(edge = malloc(bs))) {
                r = ENOMEM;
                break;
            }
            if (in) {
                n = MIN(n, (size_t)(bs - in));
                memset(edge, 0, bs);
                memcpy(edge + in, data, n);
                r = ext_raw_write(sb, phys * bs, edge, bs);
                if (!r && fresh && blocks > 1) {
                    /* The blocks behind it are in this call, too, and written next. */
                    size_t more = MIN(len - n, (size_t)(blocks - 1) * bs), whole = more / bs * bs;

                    if (whole)
                        r = ext_raw_write(sb, (phys + 1) * bs, data + n, whole);
                    if (!r && more > whole) {
                        memset(edge, 0, bs);
                        memcpy(edge, data + n + whole, more - whole);
                        r = ext_raw_write(sb, phys * bs + bs + whole, edge, bs);
                    }
                    n += more;
                }
            } else {
                size_t whole = n / bs * bs;

                if (whole)
                    r = ext_raw_write(sb, phys * bs, data, whole);
                memset(edge, 0, bs);
                memcpy(edge, data + whole, n - whole);
                if (!r)
                    r = ext_raw_write(sb, phys * bs + whole, edge, bs);
            }
        } else
            r = ext_raw_write(sb, phys * bs + in, data, n);
        if (!r && unwritten)
            r = ext_extent_written(node, logical, phys, (uint32_t)((in + n + bs - 1) / bs));
        data += n;
        offset += n;
        len -= n;
    }
    free(edge);
    return r;
}

/* As ext_extent_write, with zeros */
int ext_extent_fill(ext_node *node, uint64_t offset, uint64_t len)
{
    ext_super *sb = node->sb;
    const uint32_t bs = sb->block_size;
    int r = 0;

    while (!r && len) {
        uint32_t logical = (uint32_t)(offset / bs), in = (uint32_t)(offset % bs), run, blocks;
        uint64_t phys, n;
        bool unwritten;

        blocks = (uint32_t)MIN((in + len + bs - 1) / bs, 32768ull);
        r = ext_extent_find(node, logical, &phys, &unwritten, &run);
        if (r)
            break;
        blocks = MIN(blocks, run);
        if (!phys)
            r = ext_extent_new(node, logical, blocks, false, &phys, &blocks);
        else if (in && !unwritten) {
            /* The block that the file ends in: only what is behind the end */
            uint8_t *zeros = zalloc(bs);

            r = zeros ? ext_raw_write(sb, phys * bs + in, zeros, bs - in) : ENOMEM;
            free(zeros);
            n = MIN(len, (uint64_t)bs - in);
            offset += n;
            len -= n;
            continue;
        }
        if (!r)
            r = blk_zero(sb->disk, (sector_t)phys * (bs / 512), (uint64_t)blocks * bs);
        if (!r && unwritten)
            r = ext_extent_written(node, logical, phys, blocks);
        n = MIN(len, (uint64_t)blocks * bs - in);
        offset += n;
        len -= n;
    }
    return r;
}
