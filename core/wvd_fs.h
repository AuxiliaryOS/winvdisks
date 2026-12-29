/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * File system layer: find an image file inside a partition that Windows does not mount for us, because it is
 * the boot disk or an Android partition. The place of every byte of the file is looked up once, when it is
 * opened; afterwards the file is a list of extents, and gives itself as a wvd_source, so the image formats do
 * not care which file system is below them.
 *
 * Writing changes the data of extents that exist, and nothing else: no allocation, no metadata, no times. So it
 * cannot damage the file system and needs no journal. Making a file larger goes through wvd_volume.h, where the file
 * system has that; elsewhere a file that is to be written has to be allocated in full.
 *
 * Nobody but us may write to the partition while a file on it is open.
 */
#ifndef WVD_FS_H
#define WVD_FS_H

#include "wvd.h"

typedef struct wvd_fs_extent {
    uint64_t logical, physical, length;                 /* bytes */
    bool unwritten;                                     /* allocated, reads as zeros */
} wvd_fs_extent;

typedef struct wvd_fs_map {
    uint64_t size;                                      /* of the file */
    wvd_fs_extent *ext;                                 /* sorted; what is in none of them is a hole */
    uint32_t count, room;
    bool write;                                         /* set for one that is to be written: the driver proves the blocks are the file's own */
    /*
     * With to != 0, only the blocks in [from, to), in bytes, are asked for, and only they are proved: what is outside
     * may be left out. For a file that was mapped before and where only this range can have changed.
     */
    uint64_t from, to;
} wvd_fs_map;

/* Is any byte of [start, start + length) asked for? */
static inline bool wvd_fs_map_wants(const wvd_fs_map *map, uint64_t start, uint64_t length)
{
    return !map->to || (start < map->to && start + length > map->from);
}

typedef struct wvd_fs_node {
    uint64_t id;                                        /* whatever the file system needs to find it again */
    uint64_t size;
    bool dir;
} wvd_fs_node;

/*
 * To add a file system, implement this and list it in fs.c. A mount lasts only while a file is looked up. Calls
 * are serialized by the caller, at PASSIVE_LEVEL.
 */
typedef struct wvd_fs_driver {
    const char *name;                                   /* "fat32", "ext4", "f2fs", "ntfs" */
    bool grows;                                         /* wvd_volume_open knows it, which also recovers it */
    bool (*probe)(wvd_source *dev);
    /*
     * WVD_EUNSUPP when the state on disk is not the current one, as with a journal that has to be replayed.
     * *writable: the blocks of a file on disk are its own, and may be changed; also, there is nothing that a later mount
     * would still recover, so files stay where they are. unmount is called after a failure, too.
     */
    int (*mount)(wvd_source *dev, void **fs, wvd_fs_node *root, bool *writable);
    void (*unmount)(void *fs);
    /* name: UTF-8, len bytes. WVD_ENOENT when there is none. */
    int (*lookup)(void *fs, const wvd_fs_node *dir, const char *name, size_t len, wvd_fs_node *out);
    int (*map)(void *fs, const wvd_fs_node *node, wvd_fs_map *map);
} wvd_fs_driver;

extern const wvd_fs_driver wvd_fs_fat32, wvd_fs_ext4, wvd_fs_f2fs, wvd_fs_ntfs;

/*
 * Open the regular file path ('/' separated, symbolic links are not followed) on the partition dev. name NULL or
 * "": detect. writable: WVD_EROFS when that is not safe, WVD_EBUSY when the file is open already, or when the volume has
 * to be recovered first while a file on it is open to read. On success *out owns dev, and closing it closes dev; on failure
 * dev still belongs to the caller.
 */
int wvd_fs_open_file(wvd_source *dev, const char *name, const char *path, bool writable, wvd_source **out);
/*
 * Make a new image, see wvd_create, and the folders that it is in. It gets its name when it is complete. dev stays the
 * caller's.
 */
int wvd_fs_create_image(wvd_source *dev, const char *name, const char *path, const char *format, uint64_t size, uint32_t sector_size);
/*
 * A new image on top of another, see wvd_create_child. parent: relative to the folder of path. opts: for opening the parent, which
 * may have one itself.
 */
int wvd_fs_create_child(wvd_source *dev, const char *name, const char *path, const char *parent, const wvd_options *opts);
/* WVD_EBUSY: it is open */
int wvd_fs_remove_file(wvd_source *dev, const char *name, const char *path);

/* The path that src was opened by; NULL: it is no file of ours */
const char *wvd_fs_path(const wvd_source *src);

/* For the file systems: */
int wvd_fs_map_add(wvd_source *dev, wvd_fs_map *map, uint64_t logical, uint64_t physical, uint64_t length, bool unwritten);
void wvd_fs_map_free(wvd_fs_map *map);
int wvd_fs_map_read(wvd_source *dev, const wvd_fs_map *map, uint64_t offset, void *buf, size_t len);
/*
 * The form in which the writer of f2fs (fs/vol_f2fs.c) compares names in a folder that ignores case, with its tables for
 * UTF-8 12.1; strict as the superblock says. WVD_EUNSUPP when there is none, also in a build without the writers.
 */
int wvd_f2fs_fold(const uint8_t *name, size_t len, bool strict, uint8_t out[255], size_t *used);
/* UTF-8 to UTF-16; the number of units, 0: not valid or longer than max */
uint32_t wvd_fs_utf16(const char *name, size_t len, uint16_t *out, uint32_t max);
/* Equal but for the case of ASCII letters. b is little-endian on disk. */
bool wvd_fs_name_equal(const uint16_t *a, const uint8_t *b, uint32_t units);

#endif
