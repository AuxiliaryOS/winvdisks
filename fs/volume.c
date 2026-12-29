/* SPDX-License-Identifier: GPL-2.0-or-later */
/* core/wvd_volume.h on the writers of auxos */
#include "volume.h"
#include "wvd_volume.h"

struct wvd_volume {
    const volume_ops *ops;
    void *fs;
    gendisk disk;
    request_queue queue;
};

static int result(int r)
{
    switch (r) {
    case 0: return WVD_OK;
    case ENOMEM: return WVD_ENOMEM;
    case ENOSPC: return WVD_ENOSPC;
    case E2BIG: return WVD_ETOOBIG;             /* a transaction or the journal, not the volume */
    case ENOENT:
    case ENOTDIR: return WVD_ENOENT;
    case EEXIST:
    case ENOTEMPTY: return WVD_EEXIST;
    case EROFS:
    case ETXTBSY:
    case EPERM:
    case EACCES: return WVD_EROFS;
    case EINVAL:
    case EISDIR:
    case ENAMETOOLONG:
    case EFBIG: return WVD_EINVAL;
    case ENOTSUP:
#if EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP:
#endif
    case ENOKEY: return WVD_EUNSUPP;
    case EUCLEAN: return WVD_ECORRUPT;
    default: return WVD_EIO;
    }
}

/* Opening and closing look no path up: what they do not find, the volume lacks. */
static int volume_result(int r) { r = result(r); return r == WVD_ENOENT ? WVD_ECORRUPT : r; }

static int flush(gendisk *d) { return blk_flush(d); }

int wvd_volume_open(wvd_source *dev, const char *fs, const wvd_volume_options *opts, wvd_volume **out)
{
    static const volume_ops *const all[] = { &volume_f2fs, &volume_ext4 };
    static const struct block_ops ops = { flush };
    wvd_volume *v;
    int r;

    if (!dev->write || !dev->flush)
        return WVD_EROFS;
    if (!(v = zalloc(sizeof(*v))))
        return WVD_ENOMEM;
    for (unsigned i = 0; i < ARRAY_SIZE(all); i++)
        if (!strcmp(all[i]->name, fs))
            v->ops = all[i];
    v->disk.src = dev;
    v->disk.ops = &ops;
    v->disk.queue = &v->queue;
    v->disk.capacity = dev->size / 512;
    v->disk.logical_block_size = 512;
    strcpy(v->disk.name, "disk");
    if (opts) {
        v->disk.pinned = opts->pinned;
        v->disk.pinned_ctx = opts->ctx;
    }
    r = v->ops ? v->ops->open(&v->disk, &v->fs) : ENOTSUP;
    if (r) {
        free(v->disk.zeros);
        free(v);
        return volume_result(r);
    }
    *out = v;
    return WVD_OK;
}

int wvd_volume_close(wvd_volume *v)
{
    int r = v->ops->close(v->fs);

    free(v->disk.zeros);
    free(v);
    return volume_result(r);
}

int wvd_volume_create(wvd_volume *v, const char *path, bool folder) { return result(v->ops->create(v->fs, path, folder)); }
int wvd_volume_grow(wvd_volume *v, const char *path, uint64_t size) { return result(v->ops->grow(v->fs, path, size)); }
int wvd_volume_fill(wvd_volume *v, const char *path, uint64_t offset, uint64_t length)
{
    return v->ops->fill ? result(v->ops->fill(v->fs, path, offset, length)) : WVD_EUNSUPP;
}
int wvd_volume_shrink(wvd_volume *v, const char *path, uint64_t size) { return result(v->ops->shrink(v->fs, path, size)); }
int wvd_volume_remove(wvd_volume *v, const char *path) { return result(v->ops->remove(v->fs, path)); }
int wvd_volume_rename(wvd_volume *v, const char *from, const char *to) { return result(v->ops->rename(v->fs, from, to)); }
