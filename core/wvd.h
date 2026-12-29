/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * winvdisks core: read and write disk images (raw, vhd, vhdx, qcow2) in a byte source.
 *
 * Portable C, no libc beyond mem*: the same files build into the kernel driver and the host tests.
 * Differencing images work in all formats that have them; the parents are never written.
 * An image and its parents are not locked here: the caller serializes calls on one opened image.
 * Calls may read from the source synchronously, so in the kernel they need PASSIVE_LEVEL.
 */
#ifndef WVD_H
#define WVD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WVD_OK          0
#define WVD_EIO        (-1)
#define WVD_EINVAL     (-2)   /* bad argument */
#define WVD_ENOMEM     (-3)
#define WVD_ECORRUPT   (-4)   /* the image breaks its format */
#define WVD_EUNSUPP    (-5)   /* valid, but uses a feature not implemented here */
#define WVD_ENOFMT     (-6)   /* no known format; raw is never guessed */
#define WVD_EAMBIG     (-7)   /* more than one format matches; the caller must name one */
#define WVD_ENOPARENT  (-8)   /* the parent image cannot be opened */
#define WVD_EROFS      (-9)   /* opened read only, or not safe to write */
#define WVD_ENOSPC     (-10)  /* a new block is needed and the file cannot grow */
#define WVD_ENOENT     (-11)  /* no such file in the file system */
#define WVD_EEXIST     (-12)  /* there is one by this name */
#define WVD_EBUSY      (-13)  /* it is in use */
#define WVD_EHOLE      (-14)  /* the image file has a hole, or space only reserved, that cannot be given blocks */
#define WVD_ETOOBIG    (-15)  /* the change is too large for the journal of the file system; the volume is not full */

const char *wvd_strerror(int err);

/*
 * Bytes of an image file. read must fill the whole buffer or fail, write must store all of it; neither is ever
 * asked past size, both at any offset. What was written before a flush survives a power cut, later writes may
 * arrive in any order or not at all.
 */
typedef struct wvd_source wvd_source;
struct wvd_source {
    int (*read)(wvd_source *src, uint64_t offset, void *buf, size_t len);
    int (*write)(wvd_source *src, uint64_t offset, const void *buf, size_t len);    /* NULL: read only */
    int (*flush)(wvd_source *src);      /* there when write is */
    /* Grow, with zeros, and set size. What is new must not show anything older after a power cut either. NULL: cannot */
    int (*resize)(wvd_source *src, uint64_t size);
    int (*shrink)(wvd_source *src, uint64_t size);  /* cut off what is behind size, and set it; NULL: cannot */
    /* A hint: nobody needs these bytes any more. Until they are written, reading them may give anything. NULL: cannot */
    int (*discard)(wvd_source *src, uint64_t offset, uint64_t len);
    void (*close)(wvd_source *src);     /* called for parents only; may be NULL */
    /*
     * Where the bytes at offset are in the source below: *len is made shorter to what is there in one piece, 0 for a hole.
     * NULL: there is none below.
     */
    int (*place)(wvd_source *src, uint64_t offset, uint64_t *len, wvd_source **below, uint64_t *below_offset);
    /*
     * What is behind end is not used: size becomes end, and later resize gives those bytes again, as zeros. Who calls this
     * does not mind that the file is longer than size, which lets it grow by more than it is asked to. May be NULL.
     */
    void (*unused)(wvd_source *src, uint64_t end);
    /*
     * Of a partition: only one at a time looks at its file system or changes it. *shared belongs to the file system layer,
     * and is the same for all sources of this partition. NULL: there is no other.
     */
    void (*lock)(wvd_source *src, bool take);
    void **shared;
    void *ctx;
    uint64_t size;
};

typedef struct wvd_image wvd_image;

typedef struct wvd_options {
    const char *format;                 /* "raw", "vhd", "vhdx", "qcow2"; NULL: detect */
    uint32_t max_depth;                 /* parents allowed; 0: the default, 16 */
    bool writable;                      /* WVD_EROFS when that is not safe; parents are never written */
    /*
     * Open the parent named by path (UTF-8, '/' separated, as stored in the child) for reading. The policy on which
     * paths are allowed belongs to the callback. NULL: images with a parent are refused.
     */
    int (*open_parent)(void *ctx, wvd_source *child, const char *path, wvd_source **out);
    void *ctx;
} wvd_options;

typedef struct wvd_info {
    const char *format;
    uint64_t size;                      /* of the virtual disk, bytes */
    uint32_t sector_size;
    uint32_t physical_sector_size;
    uint32_t block_size;                /* allocation unit, 0 when there is none */
    uint32_t depth;                     /* parents below this image */
    bool dirty;                         /* not closed cleanly; a VHDX log was replayed in memory */
    bool heavy;                         /* finding where data is may take many steps: a long chain, or a log that was not applied */
    bool writable;
} wvd_info;

typedef enum wvd_extent_type {
    WVD_EXT_ZERO,
    WVD_EXT_DATA,                       /* plain bytes at offset in source */
    WVD_EXT_INDIRECT,                   /* compressed or patched: only wvd_read can deliver it */
} wvd_extent_type;

typedef struct wvd_extent {
    wvd_extent_type type;
    uint64_t length;                    /* 1 .. the length asked for */
    wvd_source *source;                 /* DATA: the image file or one of its parents */
    uint64_t offset;
    wvd_image *image;                   /* INDIRECT: private */
} wvd_extent;

int wvd_open(wvd_source *src, const wvd_options *opts, wvd_image **out);
/* Flush first: closing marks a written image as clean, but has no way to report an error. */
void wvd_close(wvd_image *img);
void wvd_get_info(const wvd_image *img, wvd_info *info);
/* Where the bytes at offset come from, with parents resolved. A DATA extent lies inside its source. */
int wvd_map(wvd_image *img, uint64_t offset, uint64_t length, wvd_extent *ext);
int wvd_read(wvd_image *img, uint64_t offset, void *buf, size_t length);
/*
 * Where writing over the bytes at offset, at the source itself, does the same as wvd_write: WVD_EXT_DATA, or else
 * WVD_EXT_INDIRECT. Valid until the next wvd_write or wvd_flush, for which such writes have to be finished.
 */
int wvd_map_write(wvd_image *img, uint64_t offset, uint64_t length, wvd_extent *ext);
/* Whole sectors. Extents from wvd_map are void afterwards. */
int wvd_write(wvd_image *img, uint64_t offset, const void *buf, size_t length);
int wvd_flush(wvd_image *img);
/* wvd_flush, and leave the file as closing would. Writing may go on. For a disk that is in use until the machine stops. */
int wvd_settle(wvd_image *img);
/*
 * The guest does not need these bytes any more. What the image has for them stays its own at first, and is only given back to
 * what is below: so nothing of the image changes, and a power cut is of no matter. The same bytes may be written again at any time.
 */
int wvd_discard(wvd_image *img, uint64_t offset, uint64_t length);
/*
 * How much was discarded since the last wvd_compact that began; 0 also where an image cannot get smaller. wvd_compact makes the file
 * smaller, a piece of work at a time, while *more. Between two calls the image may be used in every way; at a call, all writes to
 * places from wvd_map_write have to be finished, and all places are void afterwards.
 */
uint64_t wvd_discarded(const wvd_image *img);
int wvd_compact(wvd_image *img, bool *more);

/*
 * Make a new image, without data, in an empty file that can grow: "raw", "vhd", "vhdx", "qcow2". Of these only raw takes all of
 * its space at once. sector_size: 512, or 4096 for vhdx. After a failure the file is of no use.
 */
int wvd_create(wvd_source *src, const char *format, uint64_t size, uint32_t sector_size);
/*
 * A new vhdx on top of parent, which is a vhdx, too, and must not change any more. path: how to find it from the folder of the
 * new image, UTF-8 and '/' separated.
 */
int wvd_create_child(wvd_source *src, const wvd_image *parent, const char *path);

#endif
