/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Raw images: the file is the disk. Never detected, the user has to name the format. */
#include "wvd_int.h"

static int raw_open(wvd_image *img)
{
    if (!img->src->size || img->src->size > INT64_MAX - 511)
        return WVD_ECORRUPT;
    img->size = (img->src->size + 511) & ~(uint64_t)511;
    /* The rest of the last sector could not be stored. */
    return img->writable && img->size != img->src->size ? WVD_EROFS : WVD_OK;
}

static void raw_close(wvd_image *img)
{
    (void)img;
}

static int raw_map(wvd_image *img, uint64_t offset, wvd_map_result *m)
{
    (void)img;
    m->type = WVD_MAP_DATA;
    m->offset = offset;
    return WVD_OK;
}

static int raw_write(wvd_image *img, uint64_t offset, const void *buf, size_t *len)
{
    return wvd_src_write(img->src, offset, buf, *len);
}

const wvd_format wvd_format_raw = {
    .name = "raw",
    .open = raw_open,
    .close = raw_close,
    .map = raw_map,
    .in_place = raw_map,
    .write = raw_write,
};
