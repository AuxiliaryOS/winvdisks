/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "volume.h"
#include "e4/ext4.h"

int ext_close_cb(file *fo);
int ext_remove_cb(file *fo);
int ext_rename_cb(file *fo, file *folder, const char *name, file *target, unsigned flags);
int ext_file_grow(file *fo, uint64_t size);
int ext_file_fill(file *fo, uint64_t offset, uint64_t length);

typedef struct vol {
    filesystem fs;
    file root;
    int closed;                         /* the first error of a last close: that is when a removed file goes */
} vol;

static vol *vol_of(file *f) { return container_of(f->fs, vol, fs); }

file *file_ref(file *f) { f->refcnt++; return f; }
/* A folder stays open as long as something in it. */
void file_unref(file *f)
{
    vol *v = vol_of(f);

    while (f != &v->root && !--f->refcnt) {
        file *up = f->parent;
        int r = ext_close_cb(f);

        if (r && !v->closed)
            v->closed = r;
        free(f);
        f = up;
    }
}
file *file_new_child(file *parent, const char *name, file_type type)
{
    file *f = calloc(1, sizeof(*f));

    if (!f)
        return NULL;
    f->refcnt = 1;
    f->fs = parent->fs;
    f->parent = file_ref(parent);
    f->type = type;
    strlcpy(f->name, name, sizeof(f->name));
    return f;
}

static int done(vol *v, file *f, int r)
{
    v->closed = 0;
    if (f && f != &v->root)
        file_unref(f);
    return r ? r : v->closed;
}

/* Open path; with name (256 bytes) set, its folder, and the last name */
static int walk(vol *v, const char *path, file **out, char *name)
{
    file *at = &v->root;
    char own[256];
    const char *part;
    size_t n = next_part(&path, &part);
    int r = n ? 0 : EINVAL;

    while (!r && n) {
        char *to = name && last_part(path) ? name : own;
        file *next = NULL;

        if (n > 255 || dots(part, n)) {
            r = n > 255 ? ENAMETOOLONG : EINVAL;
            break;
        }
        memcpy(to, part, n);
        to[n] = 0;
        if (to == name)
            break;
        r = ext_open_cb(at, &next, own, FILE_READ);
        if (!r) {
            done(v, at, 0);             /* next holds it */
            at = next;
        }
        n = next_part(&path, &part);
        if (!r && n && at->type != FILE_FOLDER)
            r = ENOTDIR;
    }
    if (r) {
        done(v, at, 0);
        return r;
    }
    *out = at;
    return 0;
}

static int vol_close(void *fs)
{
    vol *v = fs;
    int r = ext_super_umount(&v->fs);

    free(v);
    return r;
}

static int vol_open(gendisk *disk, void **out)
{
    static fs_driver drv = { "ext4" };
    vol *v = zalloc(sizeof(*v));
    int r;

    if (!v)
        return ENOMEM;
    strlcpy(v->fs.mount_options, "rw", sizeof(v->fs.mount_options));
    strlcpy(v->fs.name, "ext4", sizeof(v->fs.name));
    v->fs.drv = &drv;
    v->fs.source = disk;
    v->root.refcnt = 1;
    v->root.fs = &v->fs;
    v->root.type = FILE_FOLDER;
    r = ext_super_mount(&v->fs, &v->root);
    if (r) {
        free(v);
        return r;
    }
    if (((ext_super *)v->fs.userdata)->read_only) {
        log_warn("ext4 is not writable: %s", ((ext_super *)v->fs.userdata)->read_only_reason);
        vol_close(v);
        return EROFS;
    }
    *out = v;
    return 0;
}

/*
 * A call is on the disk when it returns, and so is what it had done before it failed. With a journal the commits see to
 * that. Without one, the last writes and those of closing the files may still be in the cache of the device.
 */
static int on_disk(vol *v, int r)
{
    ext_super *sb = v->fs.userdata;
    int flushed = sb->journal_active ? 0 : ext_flush_media(sb);

    return r ? r : flushed;
}

static int vol_create(void *fs, const char *path, bool folder)
{
    file_perm perm = { .mode = folder ? 0700 : 0600, .owned = true };
    file *dir = NULL, *made = NULL;
    vol *v = fs;
    char name[256];
    int r = walk(v, path, &dir, name);

    if (!r)
        r = ext_create_cb(dir, &made, name, FILE_CREATE | FILE_EXCL | FILE_WRITE | (folder ? FILE_DIR : 0), &perm);
    r = done(v, made, r);
    return on_disk(v, done(v, dir, r));
}

static int vol_grow(void *fs, const char *path, uint64_t size)
{
    file *f = NULL;
    vol *v = fs;
    int r = walk(v, path, &f, NULL);

    if (!r)
        r = f->type == FILE_NORMAL ? ext_file_grow(f, size) : EISDIR;
    return on_disk(v, done(v, f, r));
}

static int vol_fill(void *fs, const char *path, uint64_t offset, uint64_t length)
{
    file *f = NULL;
    vol *v = fs;
    int r = walk(v, path, &f, NULL);

    if (!r)
        r = f->type == FILE_NORMAL ? ext_file_fill(f, offset, length) : EISDIR;
    return on_disk(v, done(v, f, r));
}

static int vol_shrink(void *fs, const char *path, uint64_t size)
{
    const uint64_t step = SHRINK_STEP(1024);
    file *f = NULL;
    vol *v = fs;
    int r = walk(v, path, &f, NULL);

    if (!r && f->type != FILE_NORMAL)
        r = EISDIR;
    if (!r && size > ext_file_node(f)->size)
        r = EINVAL;
    while (!r && ext_file_node(f)->size > size) {
        uint64_t now = ext_file_node(f)->size;

        r = ext_file_truncate(f, now - size > step ? now - step : size);
    }
    return on_disk(v, done(v, f, r));
}

static int vol_remove(void *fs, const char *path)
{
    file *f = NULL;
    vol *v = fs;
    int r = walk(v, path, &f, NULL);

    if (!r)
        r = f == &v->root ? EINVAL : ext_remove_cb(f);
    return on_disk(v, done(v, f, r));
}

static int vol_rename(void *fs, const char *from, const char *to)
{
    file *f = NULL, *dir = NULL, *there = NULL;
    vol *v = fs;
    char name[256];
    int r = walk(v, from, &f, NULL);

    if (!r)
        r = walk(v, to, &dir, name);
    if (!r) {
        r = ext_open_cb(dir, &there, name, FILE_READ);
        r = done(v, there, r);
        r = r == ENOENT ? ext_rename_cb(f, dir, name, NULL, 0) : r ? r : EEXIST;
    }
    r = done(v, dir, r);
    return on_disk(v, done(v, f, r));
}

const volume_ops volume_ext4 = { "ext4", vol_open, vol_close, vol_create, vol_grow, vol_shrink, vol_remove, vol_rename, vol_fill };
