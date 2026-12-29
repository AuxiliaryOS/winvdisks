/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Making images smaller. What the guest discards is remembered in units of 64 KiB. Blocks of which nothing is needed any more are
 * taken out of the image, blocks from the end of the file move to where these were, and the file is cut off behind the last one.
 *
 * Power cuts: a place is written to only after the table that no longer names it is on the disk; a block that moves is named at its
 * new place only after the copy is on the disk; and the file is cut only where nothing is named. So there may be unused places in the
 * file, as in one where this stopped halfway, but every block is somewhere in full. The next run finds such places again.
 */
#include "wvd_int.h"

#define UNIT_BITS 16u
#define LEAF_BITS 16u                   /* units in a leaf: 4 GiB of the disk */
#define MAX_ITEMS (4u << 20)
#define COPY (1u << 20)
#define RELEASE 512u
#ifdef WVD_SMALL_STEPS                   /* for tests: many steps also in a small image, with writes between them */
#define STEP 16u
#else
#define STEP 65536u                     /* entries looked at, or places in the heap put right, in one step */
#endif

typedef struct item { uint64_t pos; uint32_t size, index; } item;

typedef struct wvd_compactor {
    uint8_t **leaf;                     /* a bit for each unit: discarded, and not written since */
    uint32_t leaves;
    uint64_t news;                      /* bytes that became so since the last run began */
    enum { IDLE, RELEASING, SCANNING, MOVING, ENDING } state;
    enum { COUNTING, COLLECTING, HEAPING, SORTING } phase;      /* SCANNING */
    uint64_t block;                     /* RELEASING: the next one */
    uint64_t at;                        /* SCANNING, ENDING: the next entry, or place in the heap */
    uint32_t found;                     /* SCANNING: blocks so far */
    /*
     * A write gives a block that had none a place at the end of the file, and nothing else in the table changes under a scan.
     * What begins at or behind `limit` came since it did, lies behind all that was there, and is left where it is.
     */
    uint64_t limit;
    uint64_t length, last;              /* the file's when a scan or an ending began; ENDING: the end of the last block seen */
    /*
     * Such a block is in the way of the cut, and more steps give more time for more of them: with steady writing the file would
     * never be cut and grow without end. Once it happened, the scans and endings of this compaction are done in one call each.
     */
    bool disturbed;
    bool grew;                          /* this run: blocks were added under it */
    item *items;                        /* by place */
    uint32_t count, high, low;          /* MOVING: items below high are to move; the one at low is behind the free place looked at */
    uint64_t end;                       /* what is used in front of that */
    uint32_t rounds;
    uint8_t *copy;
} compactor;

bool wvd_can_compact(const wvd_image *img)
{
    return img->writable && !img->fixed && img->src->shrink && img->src->resize && (img->fmt->compact || img->fmt->set_items) && img->block_size >= 1u << UNIT_BITS;
}

/* Whole units of [offset, offset + length), of which the image has blocks, or with yes false all that it touches */
void wvd_mark(wvd_image *img, uint64_t offset, uint64_t length, bool yes)
{
    compactor *c = img->compactor;
    uint64_t first = offset >> UNIT_BITS, end = (offset + length + (1u << UNIT_BITS) - 1) >> UNIT_BITS;

    if (yes) {
        first = (offset + (1u << UNIT_BITS) - 1) >> UNIT_BITS;
        end = offset + length == img->size ? end : (offset + length) >> UNIT_BITS;
    }
    if (!c)
        return;
    while (first < end) {
        uint32_t l = (uint32_t)(first >> LEAF_BITS), at = (uint32_t)(first & ((1u << LEAF_BITS) - 1));
        uint32_t n = (uint32_t)WVD_MIN(end - first, (uint64_t)(1u << LEAF_BITS) - at);

        first += n;
        if (!c->leaf[l] && (!yes || !(c->leaf[l] = wvd_alloc(1u << (LEAF_BITS - 3)))))
            continue;                   /* nothing there; or no memory: forget about it */
        for (; n; n--, at++) {
            uint8_t *b = &c->leaf[l][at >> 3], bit = (uint8_t)(1u << (at & 7));

            if (yes && !(*b & bit))
                c->news += 1u << UNIT_BITS;
            *b = (uint8_t)(yes ? *b | bit : *b & ~bit);
        }
    }
}

int wvd_mark_discarded(wvd_image *img, uint64_t offset, uint64_t length)
{
    if (!wvd_can_compact(img))
        return WVD_OK;
    if (!img->compactor) {
        compactor *c = wvd_alloc(sizeof(*c));

        if (!c)
            return WVD_OK;              /* it only stays as large as it is */
        c->leaves = (uint32_t)((img->size - 1) >> (UNIT_BITS + LEAF_BITS)) + 1;
        c->leaf = wvd_alloc(c->leaves * sizeof(*c->leaf));
        if (!c->leaf) {
            wvd_free(c);
            return WVD_OK;
        }
        img->compactor = c;
    }
    while (length) {
        uint64_t n = WVD_MIN(length, img->block_size - offset % img->block_size);
        bool there = false;
        int r = img->fmt->has_block(img, offset / img->block_size, &there);

        if (r)
            return r;
        if (there)
            wvd_mark(img, offset, n, true);
        offset += n;
        length -= n;
    }
    return WVD_OK;
}

/* Is all of this block discarded? */
bool wvd_block_unused(const wvd_image *img, uint64_t block)
{
    const compactor *c = img->compactor;
    uint64_t first = block * img->block_size >> UNIT_BITS, end = (WVD_MIN((block + 1) * img->block_size, img->size) + (1u << UNIT_BITS) - 1) >> UNIT_BITS;

    for (; c && first < end; first++) {
        const uint8_t *leaf = c->leaf[first >> LEAF_BITS];
        uint32_t at = (uint32_t)(first & ((1u << LEAF_BITS) - 1));

        if (!leaf || !(leaf[at >> 3] >> (at & 7) & 1))
            return false;
    }
    return c != NULL;
}

/* The first block from this one on that may be unused: skips what has no leaf */
uint64_t wvd_next_candidate(const wvd_image *img, uint64_t block)
{
    const compactor *c = img->compactor;
    uint64_t blocks = (img->size - 1) / img->block_size + 1;

    while (block < blocks) {
        uint64_t l = block * img->block_size >> (UNIT_BITS + LEAF_BITS);

        if (c->leaf[l])
            break;
        block = (((l + 1) << (UNIT_BITS + LEAF_BITS)) + img->block_size - 1) / img->block_size;
    }
    return WVD_MIN(block, blocks);
}

static void forget(compactor *c)
{
    wvd_free(c->items);
    wvd_free(c->copy);
    c->items = NULL;
    c->copy = NULL;
    c->state = IDLE;
}

void wvd_compact_free(wvd_image *img)
{
    compactor *c = img->compactor;

    if (!c)
        return;
    forget(c);
    for (uint32_t i = 0; i < c->leaves; i++)
        wvd_free(c->leaf[i]);
    wvd_free(c->leaf);
    wvd_free(c);
    img->compactor = NULL;
}

uint64_t wvd_discarded(const wvd_image *img)
{
    return img && img->compactor && !((compactor *)img->compactor)->state ? ((compactor *)img->compactor)->news : 0;
}

bool wvd_compacting(const wvd_image *img)
{
    return img->compactor && ((const compactor *)img->compactor)->state != IDLE;
}

static void begin_scan(const wvd_image *img, compactor *c)
{
    wvd_free(c->items);
    c->items = NULL;
    c->state = SCANNING;
    c->phase = COUNTING;
    c->at = 0;
    c->found = 0;
    /* A block that a write adds begins no earlier than the footer of a VHD, which is in the last 512 bytes. */
    c->length = img->src->size;
    c->limit = c->length - WVD_MIN(c->length, (uint64_t)512);
}

static int release(wvd_image *img, compactor *c)
{
    uint64_t *index = wvd_alloc(RELEASE * sizeof(*index)), blocks = (img->size - 1) / img->block_size + 1;
    uint32_t n = 0;
    int r = index ? WVD_OK : WVD_ENOMEM;

    for (uint32_t looked = 0; !r && n < RELEASE && looked < 65536; looked++) {
        bool there = false;

        c->block = wvd_next_candidate(img, c->block);
        if (c->block == blocks) {
            begin_scan(img, c);
            break;
        }
        if (wvd_block_unused(img, c->block)) {
            r = img->fmt->has_block(img, c->block, &there);
            if (there)
                index[n++] = img->fmt->item_of(img, c->block);
            wvd_mark(img, c->block * img->block_size, WVD_MIN((uint64_t)img->block_size, img->size - c->block * img->block_size), false);
        }
        c->block++;
    }
    if (!r && n)
        r = img->fmt->set_items(img, index, NULL, n);
    wvd_free(index);
    return r;
}

static void sift(item *a, uint32_t at, uint32_t n)
{
    item x = a[at];

    for (uint32_t child; (child = 2 * at + 1) < n; at = child) {
        child += child + 1 < n && a[child + 1].pos > a[child].pos;
        if (a[child].pos <= x.pos)
            break;
        a[at] = a[child];
    }
    a[at] = x;
}

/* A step of making the list of the blocks by their places: count, collect, make a heap of them, take it apart. */
static int scan(wvd_image *img, compactor *c)
{
    if (c->phase == COUNTING || c->phase == COLLECTING) {
        const uint64_t all = img->fmt->item_count(img);

        for (uint32_t k = 0; k < STEP && c->at < all; k++, c->at++) {
            uint64_t pos = 0;
            uint32_t size = 0;
            int r = img->fmt->item(img, c->at, &pos, &size);

            if (r)
                return r;
            if (!pos || pos >= c->limit)
                continue;
            if (c->phase == COLLECTING)
                c->items[c->found] = (item){ pos, size, (uint32_t)c->at };
            c->found++;
        }
        if (c->at < all)
            return WVD_OK;
        if (c->phase == COUNTING) {
            if (c->found > MAX_ITEMS)
                return WVD_EUNSUPP;
            c->items = wvd_alloc((c->found ? c->found : 1) * sizeof(*c->items));
            if (!c->items)
                return WVD_ENOMEM;
            c->phase = COLLECTING;
            c->at = 0;
            c->found = 0;
        } else {
            c->count = c->found;
            c->phase = HEAPING;
            c->at = c->count / 2;
        }
        return WVD_OK;
    }
    if (c->phase == HEAPING) {
        for (uint32_t k = 0; k < STEP && c->at; k++)
            sift(c->items, (uint32_t)--c->at, c->count);
        if (!c->at) {
            c->phase = SORTING;
            c->at = c->count;
        }
        return WVD_OK;
    }
    for (uint32_t k = 0; k < STEP && c->at > 1; k++) {
        const uint32_t i = (uint32_t)--c->at;
        item x = c->items[0];

        c->items[0] = c->items[i];
        c->items[i] = x;
        sift(c->items, 0, i);
    }
    if (c->at > 1)
        return WVD_OK;
    c->high = c->count;
    c->low = 0;
    c->end = img->fmt->item_floor(img);
    c->state = MOVING;
    return WVD_OK;
}

/* A step of looking for the end of the last block, and then the end. */
static int finish(wvd_image *img, compactor *c, bool *done)
{
    const uint64_t all = img->fmt->item_count(img);

    for (uint32_t k = 0; k < STEP && c->at < all; k++, c->at++) {
        uint64_t pos = 0;
        uint32_t size = 0;
        int r = img->fmt->item(img, c->at, &pos, &size);

        if (r)
            return r;
        if (pos)
            c->last = WVD_MAX(c->last, pos + size);
    }
    if (c->at < all)
        return WVD_OK;
    /* The file grew meanwhile: a block may have come behind the entries already seen. Look once more, in one call. */
    if (img->src->size != c->length) {
        c->disturbed = c->grew = true;
        c->at = 0;
        c->last = c->end;
        c->length = img->src->size;
        return WVD_OK;
    }
    /* Blocks that came while others moved are at the end: another round, for places for them. */
    if (c->last != c->end && c->rounds++ < 3) {
        c->disturbed = true;
        begin_scan(img, c);
        return WVD_OK;
    }
    *done = true;
    const int r = img->fmt->cut(img, c->last);

    /*
     * New blocks may be in the way still, with free places in front of them: these are as good as given up just now, and so the
     * next run begins when the disk is quiet. A run that met no new block adds nothing, and there is no run after it.
     */
    if (!r && c->grew && c->last > c->end)
        c->news += c->last - c->end;
    return r;
}

/* A step of a scan or of the ending; once disturbed, all of it: up to the moves, or to the end. */
static int walk(wvd_image *img, compactor *c, bool *done)
{
    int r;

    do {
        if (c->state == ENDING) {
            r = finish(img, c, done);
        } else {
            r = scan(img, c);
            if (!r && c->state == MOVING && !c->disturbed && img->src->size != c->length) {
                c->disturbed = c->grew = true;  /* the list does not have the new blocks: make it again */
                begin_scan(img, c);
            }
        }
    } while (!r && !*done && c->disturbed && c->state != MOVING);
    return r;
}

/* One block from the end to the first free place, or the end */
static int move(wvd_image *img, compactor *c)
{
    uint64_t at, index;
    const item *x;
    int r = WVD_OK;

    while (c->high > c->low) {
        x = &c->items[c->high - 1];
        at = img->fmt->item_place(img, c->end, x->size);
        if (at + x->size <= c->items[c->low].pos) {
            if (!c->copy && !(c->copy = wvd_alloc(COPY)))
                return WVD_ENOMEM;
            for (uint32_t k = 0; !r && k < x->size; k += COPY) {
                uint32_t n = WVD_MIN(COPY, x->size - k);

                r = wvd_src_read(img->src, x->pos + k, c->copy, n);
                if (!r)
                    r = wvd_src_write(img->src, at + k, c->copy, n);
            }
            index = x->index;
            if (!r)
                r = img->fmt->set_items(img, &index, &at, 1);
            if (!r) {
                c->end = at + x->size;
                c->high--;
            }
            return r;
        }
        c->end = WVD_MAX(c->end, c->items[c->low].pos + c->items[c->low].size);
        c->low++;
    }
    /* Blocks that came while we were busy are at the end, and stay there until the next time, unless there are places for them. */
    c->state = ENDING;
    c->at = 0;
    c->last = c->end;
    c->grew |= img->src->size != c->length;     /* since the scan began */
    c->length = img->src->size;
    return r;
}

int wvd_compact(wvd_image *img, bool *more)
{
    compactor *c = img ? img->compactor : NULL;
    bool done = false;
    int r;

    *more = false;
    if (!c || !wvd_can_compact(img))
        return WVD_OK;
    if (img->failed)
        return img->failed;
    if (img->fmt->compact) {
        if (!c->state) {
            c->news = 0;
            c->state = RELEASING;
        }
        r = img->fmt->compact(img, &done);
    } else {
        r = img->fmt->flush ? img->fmt->flush(img) : WVD_OK;
        if (r)
            return r;
        switch (c->state) {
        case IDLE:
            c->news = 0;
            c->block = 0;
            c->rounds = 0;
            c->disturbed = c->grew = false;
            c->state = RELEASING;
            /* fall through */
        case RELEASING:
            r = release(img, c);
            break;
        case MOVING:
            r = move(img, c);
            /* With nothing left to move, the ending begins at once: no write comes between for a table of one step. */
            if (!r && c->state == ENDING)
                r = walk(img, c, &done);
            break;
        default:
            r = walk(img, c, &done);
        }
    }
    if (r || done)
        forget(c);
    *more = !r && !done;
    return r;
}
