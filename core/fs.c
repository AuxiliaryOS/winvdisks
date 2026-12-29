/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The list of file systems, and files as lists of extents. */
#include "wvd_int.h"
#include "wvd_fs.h"
#include "wvd_volume.h"
#ifdef WVD_CHECK_REMAP
#include <stdio.h>
#endif

#define MAX_EXTENTS (4u << 20)
#define MAX_PATH_DEPTH 64u
#define SPARE (64ull << 20)             /* a file that grows gets this much more than it needs */

static const wvd_fs_driver *const drivers[] = { &wvd_fs_f2fs, &wvd_fs_ext4, &wvd_fs_ntfs, &wvd_fs_fat32 };

typedef struct fs_file {
    wvd_source src;
    wvd_source *dev;
    wvd_fs_map map;                     /* map.size: of the file, src.size may be less */
    const wvd_fs_driver *drv;
    uint64_t id;
    char *path;
    bool spare;                         /* the user of the file knows its own end */
    bool settled;                       /* a writer has nothing left to recover, which would move blocks of files */
    bool lost;                          /* where the file is now could not be found out */
    uint64_t stale;                     /* from src.size to here, there may be anything */
    struct fs_file *next;               /* of those that are open on this partition */
} fs_file;

static void lock(wvd_source *dev, bool take)
{
    if (dev->lock)
        dev->lock(dev, take);
}

/* ctx: the partition */
static bool is_open(void *ctx, uint64_t id)
{
    wvd_source *dev = ctx;

    for (fs_file *f = dev->shared ? *dev->shared : NULL; f; f = f->next)
        if (f->id == id)
            return true;
    return false;
}

int wvd_fs_map_add(wvd_source *dev, wvd_fs_map *map, uint64_t logical, uint64_t physical, uint64_t length, bool unwritten)
{
    wvd_fs_extent *last = map->count ? &map->ext[map->count - 1] : NULL;

    if (!length)
        return WVD_OK;
    if (!in_range(physical, length, dev->size) || !in_range(logical, length, INT64_MAX) ||
        (last && logical < last->logical + last->length))
        return WVD_ECORRUPT;
    if (last && last->unwritten == unwritten && logical == last->logical + last->length &&
        physical == last->physical + last->length) {
        last->length += length;
        return WVD_OK;
    }
    if (map->count == map->room) {
        uint32_t room = map->room ? map->room * 2 : 32;
        wvd_fs_extent *ext;

        if (room > MAX_EXTENTS)
            return WVD_EUNSUPP;
        ext = wvd_alloc((size_t)room * sizeof(*ext));
        if (!ext)
            return WVD_ENOMEM;
        if (map->count)
            memcpy(ext, map->ext, (size_t)map->count * sizeof(*ext));
        wvd_free(map->ext);
        map->ext = ext;
        map->room = room;
    }
    last = &map->ext[map->count++];
    last->logical = logical;
    last->physical = physical;
    last->length = length;
    last->unwritten = unwritten;
    return WVD_OK;
}

void wvd_fs_map_free(wvd_fs_map *map)
{
    wvd_free(map->ext);
    memset(map, 0, sizeof(*map));
}

/* The first extent that ends behind offset, or NULL. */
static const wvd_fs_extent *find_extent(const wvd_fs_map *map, uint64_t offset)
{
    uint32_t lo = 0, hi = map->count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (map->ext[mid].logical + map->ext[mid].length <= offset)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < map->count ? &map->ext[lo] : NULL;
}

int wvd_fs_map_read(wvd_source *dev, const wvd_fs_map *map, uint64_t offset, void *buf, size_t len)
{
    uint8_t *p = buf;

    if (!in_range(offset, len, map->size))
        return WVD_ECORRUPT;
    while (len) {
        const wvd_fs_extent *e = find_extent(map, offset);
        size_t n = len;
        int r = WVD_OK;

        if (!e || e->logical > offset) {
            if (e)
                n = (size_t)WVD_MIN((uint64_t)n, e->logical - offset);
            memset(p, 0, n);
        } else {
            n = (size_t)WVD_MIN((uint64_t)n, e->logical + e->length - offset);
            if (e->unwritten)
                memset(p, 0, n);
            else
                r = dev->read(dev, e->physical + (offset - e->logical), p, n);
        }
        if (r)
            return r;
        p += n;
        offset += n;
        len -= n;
    }
    return WVD_OK;
}

static int fs_file_read(wvd_source *src, uint64_t offset, void *buf, size_t len)
{
    fs_file *f = src->ctx;

    return f->lost ? WVD_EIO : wvd_fs_map_read(f->dev, &f->map, offset, buf, len);
}

/* Is every byte of the range in a block that the file has and has written? */
static bool in_place(const fs_file *f, uint64_t offset, size_t len)
{
    for (uint64_t at = offset; at < offset + len;) {
        const wvd_fs_extent *e = find_extent(&f->map, at);

        if (!e || e->logical > at || e->unwritten)
            return false;
        at = e->logical + e->length;
    }
    return true;
}

static int fill_holes(fs_file *f, uint64_t offset, size_t len);

static int fs_file_write(wvd_source *src, uint64_t offset, const void *buf, size_t len)
{
    fs_file *f = src->ctx;
    const uint8_t *p = buf;

    if (f->lost)
        return WVD_EIO;
    /* All of it or nothing. */
    if (!in_place(f, offset, len)) {
        int r = fill_holes(f, offset, len);

        if (r)
            return r;
    }
    while (len) {
        const wvd_fs_extent *e = find_extent(&f->map, offset);
        size_t n = (size_t)WVD_MIN((uint64_t)len, e->logical + e->length - offset);
        int r = f->dev->write(f->dev, e->physical + (offset - e->logical), p, n);

        if (r)
            return r;
        p += n;
        offset += n;
        len -= n;
    }
    return WVD_OK;
}

static int fs_file_place(wvd_source *src, uint64_t offset, uint64_t *len, wvd_source **below, uint64_t *below_offset)
{
    fs_file *f = src->ctx;
    const wvd_fs_extent *e = find_extent(&f->map, offset);

    if (f->lost)
        return WVD_EIO;
    if (!e || e->logical > offset || e->unwritten) {
        *len = 0;
        return WVD_OK;
    }
    *len = WVD_MIN(*len, e->logical + e->length - offset);
    *below = f->dev;
    *below_offset = e->physical + (offset - e->logical);
    return WVD_OK;
}

static int fs_file_discard(wvd_source *src, uint64_t offset, uint64_t len)
{
    fs_file *f = src->ctx;
    int r = f->lost ? WVD_EIO : WVD_OK;

    while (!r && len) {
        const wvd_fs_extent *e = find_extent(&f->map, offset);
        uint64_t n = len;

        if (!e)
            break;
        if (e->logical > offset) {
            n = WVD_MIN(n, e->logical - offset);
        } else {
            n = WVD_MIN(n, e->logical + e->length - offset);
            if (!e->unwritten)
                r = f->dev->discard(f->dev, e->physical + (offset - e->logical), n);
        }
        offset += n;
        len -= n;
    }
    return r;
}

static int fs_file_flush(wvd_source *src)
{
    fs_file *f = src->ctx;
    int r = f->dev->flush(f->dev);

    return r || !f->lost ? r : WVD_EIO;
}

static int find_file(const wvd_fs_driver *drv, void *fs, wvd_fs_node *node, const char *path)
{
    uint32_t depth = 0;

    while (*path == '/')
        path++;
    while (*path) {
        size_t len = 0;
        wvd_fs_node next = { 0 };
        int r;

        while (path[len] && path[len] != '/')
            len++;
        if (!node->dir || ++depth > MAX_PATH_DEPTH || len > 1020)
            return WVD_ENOENT;
        if ((len == 1 && path[0] == '.') || (len == 2 && path[0] == '.' && path[1] == '.'))
            return WVD_EINVAL;
        r = drv->lookup(fs, node, path, len, &next);
        if (r)
            return r;
        *node = next;
        path += len;
        while (*path == '/')
            path++;
    }
    return node->dir ? WVD_ENOENT : WVD_OK;
}

/* Fills in f->map, and what the node is. */
static int look_up(fs_file *f, const char *path, bool writable)
{
    wvd_fs_node node = { 0 };
    bool clean = false;
    void *fs = NULL;
    int r = f->drv->mount(f->dev, &fs, &node, &clean);

    if (!r && writable && (!clean || !f->dev->write || !f->dev->flush))
        r = WVD_EROFS;
    f->settled = !r && clean;          /* also when other files are open: this look is the newest */
    if (!r)
        r = find_file(f->drv, fs, &node, path);
    if (!r) {
        f->id = node.id;
        f->map.size = node.size;
        f->map.write = writable;
        r = f->drv->map(fs, &node, &f->map);
    }
    if (fs)
        f->drv->unmount(fs);
    return r;
}

/* Are there files open on the partition, and all of them settled? */
static bool all_settled(wvd_source *dev)
{
    const fs_file *f = dev->shared ? *dev->shared : NULL;
    bool all = f != NULL;

    for (; f; f = f->next)
        all = all && f->settled;
    return all;
}

static int volume_close(wvd_volume *v, int r)
{
    int closed = wvd_volume_close(v);

    return r ? r : closed;
}

static int volume_open(wvd_source *dev, const wvd_fs_driver *drv, wvd_volume **v)
{
    wvd_volume_options opts = { is_open, dev };
    int r = drv->grows ? WVD_OK : WVD_EUNSUPP;

    /*
     * If the last flush of an earlier change failed, what can be read now may not be on the disk. Places that it shows as free
     * may be in use in what a power cut leaves, so nothing is changed before it is there.
     */
    if (!r && dev->flush)
        r = dev->flush(dev);
    /*
     * After a power cut or a kexec, the writer first puts what the journal holds where it belongs, and recovers what was synced
     * after the last checkpoint. That may move the blocks of any file, so none may be open that was found before.
     */
    if (!r && dev->shared && *dev->shared && !all_settled(dev))
        r = WVD_EBUSY;
    return r ? r : wvd_volume_open(dev, drv->name, &opts, v);
}

static int zero(wvd_source *src, uint64_t offset, uint64_t end)
{
    const size_t unit = 1u << 20;
    uint8_t *zeros = offset < end ? wvd_alloc(unit) : NULL;
    int r = offset < end && !zeros ? WVD_ENOMEM : WVD_OK;

    while (!r && offset < end) {
        size_t n = (size_t)WVD_MIN(end - offset, (uint64_t)unit);

        r = src->write(src, offset, zeros, n);
        offset += n;
    }
    wvd_free(zeros);
    return r;
}

/* The extents of in that are in [from, to), added to out. */
static int take(wvd_source *dev, wvd_fs_map *out, const wvd_fs_map *in, uint64_t from, uint64_t to)
{
    int r = WVD_OK;

    for (uint32_t i = 0; !r && i < in->count; i++) {
        const wvd_fs_extent *e = &in->ext[i];
        uint64_t start = WVD_MAX(e->logical, from), end = WVD_MIN(e->logical + e->length, to);

        if (start < end)
            r = wvd_fs_map_add(dev, out, start, e->physical + (start - e->logical), end - start, e->unwritten);
    }
    return r;
}

/* Is every byte of the block of 4 KiB at offset in the same place, or in none, in both maps? */
static bool same_place(const wvd_fs_map *a, const wvd_fs_map *b, uint64_t offset)
{
    for (uint64_t at = offset; at < offset + 4096; at += 512) {
        const wvd_fs_extent *x = find_extent(a, at), *y = find_extent(b, at);
        bool in_x = x && x->logical <= at, in_y = y && y->logical <= at;

        if (in_x != in_y)
            return false;
        if (in_x && (x->unwritten != y->unwritten || x->physical + (at - x->logical) != y->physical + (at - y->logical)))
            return false;
    }
    return true;
}

/*
 * The map after a change of the writer that is known to be in [from, to) alone: a growth or a filling of holes, which give
 * blocks and move none. No block that the file had is moved while it is open: the cleaner of the writer leaves open files
 * where they are (is_open), and nothing else of ours moves data. So only that range is proved, with a block of 4 KiB
 * before and behind it, and these have to be where they were; the rest of the old map stays. The file has to have the size
 * expect now. false: not so, or too little to gain, or the file is not in the list that the cleaner looks at (a caller
 * without shared), and the whole file has to be proved.
 */
static bool find_range(fs_file *f, uint64_t from, uint64_t to, uint64_t expect)
{
    fs_file now = { .dev = f->dev, .drv = f->drv };
    wvd_fs_map merged = { .write = true };
    const uint64_t size = f->map.size;
    uint64_t a, b;
    bool good;

    if (!expect || f->lost || !f->map.write || from < (1u << 20) || from > size || to < from || expect < size ||
        !is_open(f->dev, f->id))
        return false;
    a = (from & ~4095ull) - 4096;
    b = to >= size ? UINT64_MAX : ((to + 4095) & ~4095ull) + 4096;
    now.map.from = a;
    now.map.to = b;
    good = !look_up(&now, f->path, true) && now.id == f->id && now.map.size == expect && same_place(&f->map, &now.map, a) &&
           (b >= size || same_place(&f->map, &now.map, b - 4096));
    merged.size = now.map.size;
    good = good && !take(f->dev, &merged, &f->map, 0, a) && !take(f->dev, &merged, &now.map, a, b) &&
           !take(f->dev, &merged, &f->map, b, UINT64_MAX);
#ifdef WVD_CHECK_REMAP
    if (good) {         /* test builds: the whole of it, proved, has to say the same */
        fs_file all = { .dev = f->dev, .drv = f->drv };

        bool same = !look_up(&all, f->path, true) && all.map.size == merged.size && all.map.count == merged.count;

        for (uint32_t i = 0; same && i < merged.count; i++) {
            const wvd_fs_extent *x = &all.map.ext[i], *y = &merged.ext[i];

            same = x->logical == y->logical && x->physical == y->physical && x->length == y->length && x->unwritten == y->unwritten;
        }
        if (!same) {
            fprintf(stderr, "REMAP differs from the full proof: %s\n", f->path);
            __builtin_trap();
        }
        wvd_fs_map_free(&all.map);
    }
#endif
    wvd_fs_map_free(&now.map);
    if (!good) {
        wvd_fs_map_free(&merged);
        return false;
    }
    wvd_fs_map_free(&f->map);
    f->map = merged;
    return true;
}

/*
 * Where the file is after the writer has changed its volume, which may have failed. The caller has the lock. expect: the
 * size that the file has now, when the first attempt was a success that gives blocks and moves none, and then [from, to) is
 * all that can have changed. 0 in every other case, also when a second attempt succeeded: all is looked at.
 */
static int find_again(fs_file *f, uint64_t from, uint64_t to, uint64_t expect)
{
    fs_file now = { .dev = f->dev, .drv = f->drv };

    if (find_range(f, from, to, expect)) {
        f->lost = false;
        return WVD_OK;
    }
    int found = look_up(&now, f->path, true);

    if (!found && now.id != f->id)
        found = WVD_EIO;
    if (found)
        wvd_fs_map_free(&now.map);
    wvd_fs_map_free(&f->map);
    f->map = now.map;
    f->lost = found != WVD_OK;
    return found;
}

#define FILL (1ull << 20)               /* holes are filled in pieces of this much: each time the volume is opened */

typedef struct filling { fs_file *f; uint64_t offset, length; } filling;

static int fill(void *arg)
{
    const filling *g = arg;
    fs_file *f = g->f;
    const uint64_t from = g->offset & ~(FILL - 1), end = g->offset + g->length;
    wvd_volume *v = NULL;
    int r;

    lock(f->dev, true);
    r = volume_open(f->dev, f->drv, &v);
    if (!r) {
        const uint64_t to = WVD_MIN((end + FILL - 1) & ~(FILL - 1), f->map.size);

        r = wvd_volume_fill(v, f->path, from, to - from);
        const bool at_once = !r;

        if (r == WVD_ENOSPC)            /* not for that much, perhaps for this */
            r = wvd_volume_fill(v, f->path, g->offset, g->length);
        r = volume_close(v, r);
        /* after an error, too: what was filled is in the file */
        int found = find_again(f, from, to, at_once && !r ? f->map.size : 0);

        r = r ? r : found;
    }
    lock(f->dev, false);
    return r;
}

/* A write into holes or reserved space: the writer of the volume gives the file blocks there first. */
static int fill_holes(fs_file *f, uint64_t offset, size_t len)
{
    filling g = { f, offset, len };
    int r;

    if (offset > f->map.size || len > f->map.size - offset)
        return WVD_ENOSPC;              /* behind the end: the file has to grow first */
    if (!f->drv->grows)
        return WVD_EHOLE;
    r = wvd_on_large_stack(fill, &g);
    if (r == WVD_EUNSUPP || r == WVD_EROFS)     /* no writer for this volume or this file */
        return WVD_EHOLE;
    return r ? r : in_place(f, offset, len) ? WVD_OK : WVD_EHOLE;
}

typedef struct growth { fs_file *f; uint64_t size; bool shrink; } growth;

/* The file on its volume, and where it is now */
static int grow(void *arg)
{
    fs_file *f = ((growth *)arg)->f;
    uint64_t size = ((growth *)arg)->size;
    bool shrink = ((growth *)arg)->shrink;
    uint64_t want = f->spare && !shrink ? (size + SPARE + (1u << 20) - 1) & ~((1ull << 20) - 1) : size;
    wvd_volume *v = NULL;
    int r, found;

    lock(f->dev, true);
    r = volume_open(f->dev, f->drv, &v);
    if (r) {
        lock(f->dev, false);
        return r;
    }
    r = shrink ? wvd_volume_shrink(v, f->path, size) : wvd_volume_grow(v, f->path, want);
    const bool at_once = !r && !shrink;

    if (r == WVD_ENOSPC && !shrink && want > size)     /* not for that much, perhaps for this */
        r = wvd_volume_grow(v, f->path, size);
    if (r == WVD_EINVAL)                /* the first attempt went past size before the space was gone */
        r = WVD_OK;
    r = volume_close(v, r);             /* after that, or a failure to close would be taken for it or hidden by it */
    /* After an error, too: this goes in steps, and what the first ones gave back may be another file's soon. */
    /* A growth that succeeded at once: only what is behind the old end is new. */
    found = find_again(f, f->map.size & ~((1ull << 20) - 1), UINT64_MAX, at_once && !r ? want : 0);
    lock(f->dev, false);
    if (found)
        return r ? r : found;
    f->src.size = WVD_MIN(f->src.size, f->map.size);
    f->stale = WVD_MIN(f->stale, f->map.size);
    if (!r && shrink && f->map.size != size)
        r = WVD_EIO;
    return r ? r : f->map.size < size ? WVD_ENOSPC : WVD_OK;
}

static int fs_file_resize(wvd_source *src, uint64_t size)
{
    fs_file *f = src->ctx;
    growth g = { f, size, false };
    int r = f->lost ? WVD_EIO : WVD_OK; /* until it is opened again: what was written meanwhile did not get there */

    if (!r && size > f->map.size)
        r = wvd_on_large_stack(grow, &g);
    if (!r && src->size < WVD_MIN(size, f->stale)) {
        r = zero(src, src->size, WVD_MIN(size, f->stale));
        if (!r)
            r = f->dev->flush(f->dev);  /* new space is zeros after a power cut, too */
    }
    if (!r)
        src->size = size;
    return r;
}

static int fs_file_shrink(wvd_source *src, uint64_t size)
{
    fs_file *f = src->ctx;
    growth g = { f, size, true };
    int r = f->lost ? WVD_EIO : WVD_OK;

    /*
     * The end is not discarded: before, it would be gone if the file does not get shorter after all, and with it the footer of
     * a VHD; after, its blocks may have something else in them already. The next trim of the volume tells the storage.
     */
    if (!r && size < f->map.size)
        r = wvd_on_large_stack(grow, &g);
    if (!r) {
        src->size = size;
        f->stale = WVD_MIN(f->stale, size);
    }
    return r;
}

static void fs_file_unused(wvd_source *src, uint64_t end)
{
    fs_file *f = src->ctx;

    f->spare = true;
    if (end < src->size) {
        f->stale = WVD_MAX(f->stale, src->size);
        src->size = end;
    }
}

/* From here on, others may have the file. The caller has the lock. */
static void unlist(fs_file *f)
{
    for (fs_file **p = (fs_file **)f->dev->shared; p && *p; p = &(*p)->next)
        if (*p == f) {
            *p = f->next;
            break;
        }
}

/* Leaves the partition open. */
static void fs_file_free(fs_file *f)
{
    lock(f->dev, true);
    unlist(f);
    lock(f->dev, false);
    wvd_fs_map_free(&f->map);
    wvd_free(f->path);
    wvd_free(f);
}

static void fs_file_close(wvd_source *src)
{
    fs_file *f = src->ctx;
    wvd_source *dev = f->dev;

    fs_file_free(f);
    if (dev->close)
        dev->close(dev);
}

static int find_driver(wvd_source *dev, const char *name, const wvd_fs_driver **out)
{
    for (size_t i = 0; i < WVD_ARRAY_SIZE(drivers); i++)
        if (name && *name ? wvd_ascii_equal(drivers[i]->name, name) : drivers[i]->probe(dev)) {
            *out = drivers[i];
            return WVD_OK;
        }
    return WVD_EUNSUPP;
}

/* Only what opening the volume does */
static int settle(void *arg)
{
    const fs_file *f = arg;
    wvd_volume *v = NULL;
    int r = volume_open(f->dev, f->drv, &v);

    return r ? r : volume_close(v, WVD_OK);
}

/* path with one '/' between the names and none at the end, so that ".." of a parent's path takes away one name each */
static char *tidy(const char *path)
{
    char *out = wvd_alloc(strlen(path) + 1), *p = out;

    if (!out)
        return NULL;
    for (; *path; path++)
        if (*path != '/' || (path[1] && path[1] != '/'))
            *p++ = *path;
    *p = 0;
    return out;
}

/* The caller has the lock. */
static int open_file(wvd_source *dev, const char *name, const char *path, bool writable, wvd_source **out)
{
    fs_file *f = wvd_alloc(sizeof(*f));
    int r;

    if (!f)
        return WVD_ENOMEM;
    f->dev = dev;
    r = find_driver(dev, name, &f->drv);
    f->settled = all_settled(dev);
    const bool before = f->settled;     /* by those who opened it earlier */
    if (!r && writable && f->drv->grows && dev->write && dev->flush && !f->settled) {
        r = wvd_on_large_stack(settle, f);
        f->settled = !r;
        if (r == WVD_EROFS)             /* no writer takes this volume: look_up says if it can do without */
            r = WVD_OK;
    }
    if (!r)
        r = look_up(f, path, writable);
    /* Settled when the others were opened, but a change of ours that failed since may have left something to recover. */
    if (r == WVD_EROFS && writable && before && f->drv->grows && dev->write && dev->flush) {
        int again = wvd_on_large_stack(settle, f);

        if (!again) {
            wvd_fs_map_free(&f->map);
            r = look_up(f, path, writable);
        } else if (again != WVD_EROFS) {
            r = again;                  /* why it cannot be recovered, and not that it would have to be */
        }
    }
    for (fs_file *o = !r && dev->shared ? *dev->shared : NULL; o; o = o->next)
        if (o->id == f->id && (writable || o->src.write))
            r = WVD_EBUSY;              /* one writer, who has the file for itself */
    if (!r) {
        f->path = tidy(path);
        if (!f->path)
            r = WVD_ENOMEM;
    }
    f->src.write = writable ? fs_file_write : NULL;     /* others look at it as soon as f is in the list */
    if (!r && dev->shared) {
        f->next = *dev->shared;
        *dev->shared = f;
    }
    if (r) {
        wvd_fs_map_free(&f->map);
        wvd_free(f->path);
        wvd_free(f);
        return r;
    }
    f->src.size = f->map.size;
    f->src.read = fs_file_read;
    if (writable) {
        f->src.flush = fs_file_flush;
        if (dev->discard)
            f->src.discard = fs_file_discard;
        if (f->drv->grows) {
            f->src.resize = fs_file_resize;
            f->src.shrink = fs_file_shrink;
            f->src.unused = fs_file_unused;
        }
    }
    f->src.close = fs_file_close;
    f->src.place = fs_file_place;
    f->src.ctx = f;
    *out = &f->src;
    return WVD_OK;
}

int wvd_fs_open_file(wvd_source *dev, const char *name, const char *path, bool writable, wvd_source **out)
{
    int r;

    lock(dev, true);
    r = open_file(dev, name, path, writable, out);
    lock(dev, false);
    return r;
}

/* An empty file, and the folders that it is in */
static int make_file(wvd_volume *v, const char *path)
{
    size_t len = strlen(path) + 1;
    char *folder = wvd_alloc(len);
    int r = folder ? WVD_OK : WVD_ENOMEM;

    for (size_t i = 1; !r && i < len; i++)
        if (path[i] == '/' && path[i - 1] != '/') {
            memcpy(folder, path, i);
            r = wvd_volume_create(v, folder, true);
            if (r == WVD_EEXIST)
                r = WVD_OK;
        }
    wvd_free(folder);
    return r ? r : wvd_volume_create(v, path, false);
}

static int remove_file(wvd_source *dev, const wvd_fs_driver *drv, const char *path)
{
    fs_file f = { .dev = dev, .drv = drv };
    int r = look_up(&f, path, false);
    wvd_volume *v = NULL;

    wvd_fs_map_free(&f.map);
    if ((!r || r == WVD_ENOENT) && !f.settled) {
        r = settle(&f);                 /* that may change what the name means: look again */
        if (!r)
            r = look_up(&f, path, true);
        wvd_fs_map_free(&f.map);
    }
    if (!r && is_open(dev, f.id))
        r = WVD_EBUSY;
    if (!r)
        r = volume_open(dev, drv, &v);
    return r ? r : volume_close(v, wvd_volume_remove(v, path));
}

typedef struct new_image {
    wvd_source *dev;
    const char *name, *path, *format;
    uint64_t size;
    uint32_t sector_size;
    const char *parent;                 /* or NULL */
    const wvd_options *opts;
} new_image;

static int fill_child(const new_image *n, wvd_source *file)
{
    size_t dir = strlen(n->path), len = strlen(n->parent);
    const char *up = n->parent;
    wvd_image *img = NULL;
    wvd_source *src;
    char *full;
    int r;

    while (dir && n->path[dir - 1] != '/')
        dir--;
    for (;; up += 3) {
        while (!strncmp(up, "./", 2))
            up += 2;
        if (strncmp(up, "../", 3))
            break;
        if (!dir || (dir == 1 && *n->path == '/'))
            return WVD_ENOPARENT;
        for (dir--; dir && n->path[dir - 1] != '/'; dir--)
            ;
    }
    /* What the driver does not follow later: see parent_folder in drivers/winvdisks/source.c */
    if (!*up || *up == '/' || strchr(up, '\\') || strchr(up, ':'))
        return WVD_ENOPARENT;
    full = wvd_alloc(dir + len + 1);
    if (!full)
        return WVD_ENOMEM;
    memcpy(full, n->path, dir);
    memcpy(full + dir, up, strlen(up) + 1);
    r = wvd_fs_open_file(n->dev, n->name, full, false, &src);
    wvd_free(full);
    if (r)
        return r == WVD_ENOENT ? WVD_ENOPARENT : r;
    r = wvd_open(src, n->opts, &img);
    if (!r) {
        wvd_info info;

        wvd_get_info(img, &info);
        /* The child has one parent more, and must open with the same options. */
        r = n->opts && n->opts->max_depth && info.depth >= n->opts->max_depth ? WVD_EUNSUPP : wvd_create_child(file, img, n->parent);
        wvd_close(img);
    }
    fs_file_free(src->ctx);
    return r;
}

static int create_image(void *arg)
{
    new_image own = *(const new_image *)arg, *n = &own;
    wvd_source *dev = n->dev;
    static const char suffix[] = ".wvd-new00";
    fs_file there = { .dev = dev };
    size_t len = strlen(n->path);
    wvd_source *file = NULL;
    wvd_volume *v = NULL;
    char *tmp, *path;
    int r;

    if (!len || n->path[len - 1] == '/')
        return WVD_EINVAL;
    path = tidy(n->path);
    if (!path)
        return WVD_ENOMEM;
    n->path = path;
    len = strlen(path);
    tmp = wvd_alloc(len + sizeof(suffix));
    if (!tmp) {
        wvd_free(path);
        return WVD_ENOMEM;
    }
    memcpy(tmp, path, len);
    memcpy(tmp + len, suffix, sizeof(suffix));
    lock(dev, true);
    r = find_driver(dev, n->name, &there.drv);
    if (!r) {
        r = look_up(&there, path, false);     /* a name that is taken: nothing is written */
        wvd_fs_map_free(&there.map);
        if (r == WVD_ENOENT && !there.settled) {
            r = settle(&there);         /* that may bring a file of this name */
            if (!r)
                r = look_up(&there, path, true);
            wvd_fs_map_free(&there.map);
        }
        r = r == WVD_ENOENT ? WVD_OK : r ? r : WVD_EEXIST;
    }
    if (!r)
        r = volume_open(dev, there.drv, &v);
    if (!r) {                           /* a file with that name is not ours to remove: take the next */
        r = WVD_EEXIST;
        for (int i = 0; r == WVD_EEXIST && i < 100; i++) {
            tmp[len + sizeof(suffix) - 3] = (char)('0' + i / 10);
            tmp[len + sizeof(suffix) - 2] = (char)('0' + i % 10);
            r = make_file(v, tmp);
        }
        r = volume_close(v, r);
    }
    /* It is open until it has its name or is gone, and open files are not removed: so nobody puts another one in its place. */
    if (!r) {
        r = open_file(dev, there.drv->name, tmp, true, &file);
        if (r)                          /* still ours, as the lock was never given up */
            (void)remove_file(dev, there.drv, tmp);
    }
    lock(dev, false);
    if (file) {
        r = n->parent ? fill_child(n, file) : wvd_create(file, n->format, n->size, n->sector_size);
        lock(dev, true);
        unlist(file->ctx);
        if (!r) {
            r = volume_open(dev, there.drv, &v);
            if (!r)
                r = volume_close(v, wvd_volume_rename(v, tmp, path));
        }
        if (r)
            (void)remove_file(dev, there.drv, tmp);
        lock(dev, false);
        fs_file_free(file->ctx);
    }
    wvd_free(path);
    wvd_free(tmp);
    return r;
}

int wvd_fs_create_image(wvd_source *dev, const char *name, const char *path, const char *format, uint64_t size, uint32_t sector_size)
{
    new_image n = { dev, name, path, format, size, sector_size, NULL, NULL };

    return wvd_on_large_stack(create_image, &n);
}

int wvd_fs_create_child(wvd_source *dev, const char *name, const char *path, const char *parent, const wvd_options *opts)
{
    new_image n = { .dev = dev, .name = name, .path = path, .parent = parent, .opts = opts };

    return wvd_on_large_stack(create_image, &n);
}

static int remove_named(void *arg)
{
    const new_image *n = arg;
    const wvd_fs_driver *drv;
    int r;

    lock(n->dev, true);
    r = find_driver(n->dev, n->name, &drv);
    if (!r)
        r = remove_file(n->dev, drv, n->path);
    lock(n->dev, false);
    return r;
}

int wvd_fs_remove_file(wvd_source *dev, const char *name, const char *path)
{
    new_image n = { .dev = dev, .name = name, .path = path };

    return wvd_on_large_stack(remove_named, &n);
}

const char *wvd_fs_path(const wvd_source *src)
{
    return src->read == fs_file_read ? ((const fs_file *)src->ctx)->path : NULL;
}

uint32_t wvd_fs_utf16(const char *name, size_t len, uint16_t *out, uint32_t max)
{
    const uint8_t *p = (const uint8_t *)name, *end = p + len;
    uint32_t n = 0;

    while (p < end) {
        uint32_t c = *p++, more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 9;
        uint32_t least = more == 1 ? 0x80 : more == 2 ? 0x800 : more == 3 ? 0x10000 : 0;

        if (more > (size_t)(end - p))
            return 0;
        if (more)
            c &= 0x3Fu >> more;
        for (; more; more--, p++) {
            if ((*p & 0xC0) != 0x80)
                return 0;
            c = c << 6 | (*p & 0x3F);
        }
        if (c < least || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000) || n + (c >= 0x10000) >= max)
            return 0;
        if (c >= 0x10000) {
            out[n++] = (uint16_t)(0xD7C0 + (c >> 10));
            c = 0xDC00 | (c & 0x3FF);
        }
        out[n++] = (uint16_t)c;
    }
    return n;
}

static uint16_t fold(uint16_t c)
{
    return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32) : c;
}

bool wvd_fs_name_equal(const uint16_t *a, const uint8_t *b, uint32_t units)
{
    for (uint32_t i = 0; i < units; i++)
        if (fold(a[i]) != fold(rd_le16(b + i * 2)))
            return false;
    return true;
}
