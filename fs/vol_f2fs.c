/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "volume.h"
#include "wvd_fs.h"
#include "f2/writer-private.h"
#include <kernel/fs/f2fs-namespace.h>
#include <kernel/time/timer.h>

enum { TYPE_FILE = 1, TYPE_FOLDER = 2 };     /* in a folder, on disk */

int f2fs_probe(optical_super *s);
void f2fs_destroy(optical_super *s);
int f2fs_ino_grow(optical_super *s, uint32_t ino, uint64_t size);
int f2fs_ino_size(optical_super *s, uint32_t ino, uint64_t *size);
int f2fs_ino_fill(optical_super *s, uint32_t ino, uint64_t offset, uint64_t length);
int f2fs_ino_reclaim_step(optical_super *s, uint32_t ino, unsigned nodes, bool *more);
int f2fs_ino_trimmable(optical_super *s, uint32_t ino, uint64_t *size);

typedef struct vol {
    optical_super sb;
    f2fs_ns_store store;
    f2fs_ns_store_ops ops;
} vol;

static const f2fs_ns_store_ops *bound(vol *v) { return f2fs_ns_store_bind(&v->store, &v->sb, &v->ops) ? NULL : &v->ops; }

/* The inode of path; with name set, that of its folder, and the last name */
static int walk(vol *v, const char *path, uint32_t *ino, const char **name, size_t *len, uint8_t *type)
{
    const char *part;
    size_t n = next_part(&path, &part);

    *ino = f2fs_volume_of(&v->sb)->root_ino;
    if (!n)
        return EINVAL;
    for (;;) {
        f2fs_ns_entry e;
        int r;

        if (n > 255)
            return ENAMETOOLONG;
        if (dots(part, n))
            return EINVAL;
        if (name && last_part(path)) {
            *name = part;
            *len = n;
            return 0;
        }
        r = f2fs_ns_lookup(bound(v), *ino, (const uint8_t *)part, n, &e);
        if (r)
            return r;
        *ino = e.ino;
        if (type)
            *type = e.type;
        n = next_part(&path, &part);
        if (!n)
            return 0;
        if (e.type != TYPE_FOLDER)
            return ENOTDIR;
    }
}

/*
 * What an opening does of the removals that a power cut left: at most so many steps, and none begun that, if it takes as
 * long as the one before it, would end too late. A boot waits for it; what is left stays on the orphan list, where Linux
 * takes it at its next mount, or a later opening goes on.
 */
#ifdef WVD_SMALL_STEPS
#define OPEN_STEPS 8u
#else
#define OPEN_STEPS 64u
#endif
#define OPEN_MS 2000u

static uint64_t now_ms(void)
{
    struct timespec t;

    return kernel_clock_gettime(CLOCK_MONOTONIC, &t) ? 0 : (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/*
 * The orphans, or only the one that "only" names; a step frees SHRINK_STEP of a large file, or all of a small one. One that
 * fails stays an orphan, and the others are gone on with. The small ones first: what they give back may be the room that a
 * large one needs. Returns the first failure; EUCLEAN, whatever came before, when a write or a flush has failed and what
 * is on the disk is not known: then nothing more is written.
 */
static int reclaim(vol *v, uint32_t only, unsigned steps, uint64_t until)
{
    const uint64_t step = SHRINK_STEP(256);
    /* The direct nodes of that much data. */
    const unsigned nodes = (unsigned)(step / (F2FS_ADDRS_PER_BLOCK * (uint64_t)F2FS_BLOCK_SIZE));
    f2fs_volume *f = f2fs_volume_of(&v->sb);
    size_t at = 0;
    bool begun = false;
    int first = 0;

    uint64_t took = 0;      /* by the last step: the next one is taken to need as much */

    bool large = false;     /* first the pass over the small ones */

    f->freeing = true;
    while (steps && !f->write_poisoned && (!begun || now_ms() + took < until)) {
        if (at >= f->orphan_count) {
            if (large)
                break;
            large = true;
            at = 0;
            continue;
        }
        uint32_t ino = f->orphans[at];
        uint64_t size = 0;
        int r;

        if (only && ino != only) {
            at++;
            continue;
        }
        r = f2fs_ino_trimmable(&v->sb, ino, &size);
        if (!r && !large && size > step) {
            at++;
            continue;
        }
        bool more = true;

        v->sb.disk->own = ino;
        /* A large one goes from the end, whole nodes with their data; it stays an orphan until nothing is left. */
        while (!r && more && steps && (!begun || now_ms() + took < until)) {
            uint64_t from = now_ms();

            r = f2fs_ino_reclaim_step(&v->sb, ino, nodes, &more);
            took = now_ms() - from;
            begun = true;
            steps--;
        }
        v->sb.disk->own = 0;
        if (r) {
            log_warn("cannot free unlinked inode %u: %s", ino, strerror(r));
            if (!first)
                first = r;
        } else if (more) {
            break;              /* no more steps, or no more time */
        }
        if (at < f->orphan_count && f->orphans[at] == ino)      /* still there */
            at++;
    }
    f->freeing = false;
    return f->write_poisoned ? EUCLEAN : first;
}

/*
 * "No space" may be what is still to be freed: a step of that, and true when it gave something back. *error becomes
 * EUCLEAN when the step leaves the disk unknown.
 */
static bool more_room(vol *v, int *error)
{
    f2fs_volume *f = f2fs_volume_of(&v->sb);
    uint64_t valid = f->valid_block_count;
    size_t orphans = f->orphan_count;

    if (!orphans)
        return false;
    reclaim(v, 0, 1, UINT64_MAX);
    if (f->write_poisoned) {
        *error = EUCLEAN;
        return false;
    }
    return f->valid_block_count < valid || f->orphan_count < orphans;
}

static int vol_close(void *fs)
{
    vol *v = fs;

    optical_node_put(v->sb.root);
    f2fs_destroy(&v->sb);
    free(v);
    return 0;
}

static int vol_open(gendisk *disk, void **out)
{
    vol *v = zalloc(sizeof(*v));
    int r;

    if (!v)
        return ENOMEM;
    v->sb.disk = disk;
    v->sb.bytes = disk->src->size;
    v->sb.exclusive = true;
    v->sb.mount_options = "rw,inline_xattr,inline_data,inline_dentry";
    r = f2fs_probe(&v->sb) & 0xFFFF;
    if (r) {
        free(v);
        return r;
    }
    /*
     * Some of what a power cut left of a removal. A failure leaves the file an orphan and the volume as usable as before,
     * unless a write of this has failed.
     */
    r = reclaim(v, 0, OPEN_STEPS, now_ms() + OPEN_MS);
    if (f2fs_volume_of(&v->sb)->write_poisoned) {
        vol_close(v);
        return r;
    }
    *out = v;
    return 0;
}

static int vol_create(void *fs, const char *path, bool folder)
{
    vol *v = fs;
    f2fs_ns_inode made;
    const char *name;
    uint32_t dir;
    size_t len;
    int r = walk(v, path, &dir, &name, &len, NULL);

    while (!r) {
        r = f2fs_ns_create(bound(v), dir, (const uint8_t *)name, len, folder ? S_IFDIR | 0700 : S_IFREG | 0600,
                           folder ? F2FS_NS_CREATE_DIRECTORY : 0, &made);
        if (r != ENOSPC || !more_room(v, &r))
            break;
        r = 0;
    }
    return r;
}

static int vol_grow(void *fs, const char *path, uint64_t size)
{
    vol *v = fs;
    uint8_t type = TYPE_FOLDER;
    uint32_t ino;
    int r = walk(v, path, &ino, NULL, NULL, &type);

    if (!r && type != TYPE_FILE)
        r = EISDIR;
    if (!r)
        r = f2fs_ino_grow(&v->sb, ino, size);
    while (r == ENOSPC && more_room(v, &r))
        r = f2fs_ino_grow(&v->sb, ino, size);
    return r;
}

static int vol_fill(void *fs, const char *path, uint64_t offset, uint64_t length)
{
    vol *v = fs;
    uint8_t type = TYPE_FOLDER;
    uint64_t size = 0;
    uint32_t ino;
    int r = walk(v, path, &ino, NULL, NULL, &type);

    if (!r && type != TYPE_FILE)
        r = EISDIR;
    if (!r)
        r = f2fs_ino_size(&v->sb, ino, &size);
    if (!r && (offset > size || length > size - offset))
        r = EINVAL;
    if (!r)
        r = f2fs_ino_fill(&v->sb, ino, offset, length);
    while (r == ENOSPC && more_room(v, &r))
        r = f2fs_ino_fill(&v->sb, ino, offset, length);
    return r;
}

static int vol_shrink(void *fs, const char *path, uint64_t size)
{
    const uint64_t step = SHRINK_STEP(256);
    vol *v = fs;
    uint8_t type = TYPE_FOLDER;
    uint64_t now = 0;
    uint32_t ino;
    int r = walk(v, path, &ino, NULL, NULL, &type);

    if (!r && type != TYPE_FILE)
        r = EISDIR;
    if (!r)
        r = f2fs_ino_size(&v->sb, ino, &now);
    if (!r && size > now)
        r = EINVAL;
    v->sb.disk->own = ino;
    while (!r && now > size) {   /* from the end, so that no transaction gets very large */
        now = now - size > step ? now - step : size;
        f2fs_volume_of(&v->sb)->freeing = true;
        r = f2fs_ns_truncate(bound(v), ino, now);
        f2fs_volume_of(&v->sb)->freeing = false;
    }
    v->sb.disk->own = 0;
    return r;
}

static int vol_remove(void *fs, const char *path)
{
    vol *v = fs;
    f2fs_ns_entry e;
    const char *name;
    uint32_t dir;
    size_t len;
    int r = walk(v, path, &dir, &name, &len, NULL);

    if (!r)
        r = f2fs_ns_lookup(bound(v), dir, (const uint8_t *)name, len, &e);
    if (!r) {
        f2fs_volume_of(&v->sb)->freeing = true;
        r = f2fs_ns_unlink_expected(bound(v), dir, (const uint8_t *)name, len, e.ino, e.type == TYPE_FOLDER);
        f2fs_volume_of(&v->sb)->freeing = false;
    }
    return r ? r : reclaim(v, e.ino, UINT_MAX, UINT64_MAX);    /* what was asked for goes to its end */
}

static int vol_rename(void *fs, const char *from, const char *to)
{
    vol *v = fs;
    f2fs_ns_entry e, there;
    const char *name, *name2;
    uint32_t dir, dir2;
    size_t len, len2;
    int r = walk(v, from, &dir, &name, &len, NULL);

    if (!r)
        r = walk(v, to, &dir2, &name2, &len2, NULL);
    if (!r)
        r = f2fs_ns_lookup(bound(v), dir, (const uint8_t *)name, len, &e);
    if (r)
        return r;
    r = f2fs_ns_lookup(bound(v), dir2, (const uint8_t *)name2, len2, &there);
    if (r != ENOENT)
        return r ? r : EEXIST;
    return f2fs_ns_rename_expected_target(bound(v), dir, (const uint8_t *)name, len, e.ino, false, 0, dir2, (const uint8_t *)name2, len2);
}

/* For the light reader, so that both give the same answer for a name: see wvd_fs.h. */
int wvd_f2fs_fold(const uint8_t *name, size_t len, bool strict, uint8_t out[255], size_t *used)
{
    fs_unicode_map map;

    if (fs_unicode_map_init(&map, FS_UNICODE_VERSION_12_1) || f2fs_ns_casefold_name(&map, name, len, strict, out, used))
        return WVD_EUNSUPP;
    return WVD_OK;
}

const volume_ops volume_f2fs = { "f2fs", vol_open, vol_close, vol_create, vol_grow, vol_shrink, vol_remove, vol_rename, vol_fill };
