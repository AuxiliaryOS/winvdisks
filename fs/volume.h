/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What volume.c needs from the file systems. Errors are those of errno.h. */
#ifndef WVD_FS_VOLUME_H
#define WVD_FS_VOLUME_H
#include "shim.h"

typedef struct volume_ops {
    const char *name;
    int (*open)(gendisk *disk, void **fs);
    int (*close)(void *fs);
    int (*create)(void *fs, const char *path, bool folder);
    int (*grow)(void *fs, const char *path, uint64_t size);
    int (*shrink)(void *fs, const char *path, uint64_t size);
    int (*remove)(void *fs, const char *path);
    int (*rename)(void *fs, const char *from, const char *to);
    int (*fill)(void *fs, const char *path, uint64_t offset, uint64_t length);      /* NULL: cannot */
} volume_ops;

extern const volume_ops volume_f2fs, volume_ext4;

/* The next part of a path: its length, and *path behind it; 0: there is none */
static inline size_t next_part(const char **path, const char **part)
{
    while (**path == '/')
        ++*path;
    *part = *path;
    while (**path && **path != '/')
        ++*path;
    return (size_t)(*path - *part);
}

static inline bool last_part(const char *path)
{
    while (*path == '/')
        path++;
    return !*path;
}

static inline bool dots(const char *part, size_t len) { return part[0] == '.' && (len == 1 || (len == 2 && part[1] == '.')); }
/* A file gets shorter in steps, from its end, so that no transaction gets very large. Small ones in the host test: it has small files. */
#ifdef WVD_SMALL_STEPS
#define SHRINK_STEP(mib) (8ull << 20)
#else
#define SHRINK_STEP(mib) ((uint64_t)(mib) << 20)
#endif

#endif
