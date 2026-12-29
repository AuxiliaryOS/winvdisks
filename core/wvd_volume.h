/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Changing the files of an ext4 or f2fs volume that Windows does not mount, see fs/. Every call is on disk when it returns,
 * in full or not at all; growing by a lot goes in steps, after each of which the file is as large as it says.
 *
 * Files that are open in place (wvd_fs_open_file) stay where they are. The caller sees to it that nobody else changes the
 * volume at the same time, and that a file that is open is neither removed nor made larger by anyone but its owner.
 */
#ifndef WVD_VOLUME_H
#define WVD_VOLUME_H

#include "wvd.h"

typedef struct wvd_volume wvd_volume;

typedef struct wvd_volume_options {
    /* f2fs moves data to make room. Is the inode one that has to stay? NULL: none has to. */
    bool (*pinned)(void *ctx, uint64_t id);
    void *ctx;
} wvd_volume_options;

/* fs: "ext4" or "f2fs". Brings the volume up to date first, as the next mount would. dev stays the caller's. */
int wvd_volume_open(wvd_source *dev, const char *fs, const wvd_volume_options *opts, wvd_volume **out);
/* Frees v whatever it returns. */
int wvd_volume_close(wvd_volume *v);
/* Paths are '/' separated, from the root. An empty file, or a folder; WVD_EEXIST when the name is taken */
int wvd_volume_create(wvd_volume *v, const char *path, bool folder);
/* Make a file larger: with zeros, for which there are blocks. After WVD_ENOSPC it may have become larger than it was. */
int wvd_volume_grow(wvd_volume *v, const char *path, uint64_t size);
/*
 * Every block of [offset, offset + length), which lies within the file, gets a place and is written: holes and space only
 * reserved read as zeros before and after, what is written stays, and so does the length. WVD_EUNSUPP: not on this volume.
 */
int wvd_volume_fill(wvd_volume *v, const char *path, uint64_t offset, uint64_t length);
/* Cut a file off, also one that is pinned: its owner calls this. */
int wvd_volume_shrink(wvd_volume *v, const char *path, uint64_t size);
int wvd_volume_remove(wvd_volume *v, const char *path);
/* to must not exist */
int wvd_volume_rename(wvd_volume *v, const char *from, const char *to);

#endif
