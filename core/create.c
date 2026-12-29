/* SPDX-License-Identifier: GPL-2.0-or-later */
/* New images without data in them. The fields are described in fmt_*.c, which reads them. */
#include "wvd_int.h"

#define MIB (1ull << 20)

/* A checksum of VHD */
static uint32_t ones_sum(const uint8_t *p, size_t len)
{
    uint32_t sum = 0;

    while (len--)
        sum += *p++;
    return ~sum;
}

/* The geometry that the VHD specification computes from the size */
static void vhd_geometry(uint64_t sectors, uint8_t *out)
{
    uint32_t n = (uint32_t)WVD_MIN(sectors, 65535ull * 16 * 255), heads, per_track, tracks;

    if (n >= 65535u * 16 * 63) {
        per_track = 255;
        heads = 16;
        tracks = n / per_track;
    } else {
        per_track = 17;
        tracks = n / per_track;
        heads = WVD_MAX((tracks + 1023) / 1024, 4u);
        if (tracks >= heads * 1024 || heads > 16) {
            per_track = 31;
            heads = 16;
            tracks = n / per_track;
        }
        if (tracks >= heads * 1024) {
            per_track = 63;
            heads = 16;
            tracks = n / per_track;
        }
    }
    wr_be16(out, (uint16_t)(tracks / heads));
    out[2] = (uint8_t)heads;
    out[3] = (uint8_t)per_track;
}

static int create_vhd(wvd_source *src, uint64_t size, uint8_t *buf)
{
    const uint32_t block = 2u << 20;
    uint32_t entries = (uint32_t)((size + block - 1) / block);
    uint64_t bat_end = 1536 + (((uint64_t)entries * 4 + 511) & ~511ull);
    uint8_t *f = buf, *h = buf + 512;
    int r;

    if (size > 0xff000000ull * 512)
        return WVD_EUNSUPP;
    memcpy(f, "conectix", 8);
    wr_be32(f + 8, 2);
    wr_be32(f + 12, 0x10000);
    wr_be64(f + 16, 512);
    memcpy(f + 28, "win ", 4);
    wr_be32(f + 32, 0xa0000);
    memcpy(f + 36, "Wi2k", 4);
    wr_be64(f + 40, size);
    wr_be64(f + 48, size);
    vhd_geometry(size / 512, f + 56);
    wr_be32(f + 60, 3);
    wvd_random(f + 68, 16);
    wr_be32(f + 64, ones_sum(f, 512));
    memcpy(h, "cxsparse", 8);
    memset(h + 8, 0xff, 8);
    wr_be64(h + 16, 1536);
    wr_be32(h + 24, 0x10000);
    wr_be32(h + 28, entries);
    wr_be32(h + 32, block);
    wr_be32(h + 36, ones_sum(h, 1024));
    r = wvd_src_grow(src, bat_end + 512);
    if (!r)
        r = wvd_src_write(src, 0, buf, 1536);
    if (!r)
        r = wvd_src_write(src, bat_end, f, 512);
    memset(buf, 0xff, 65536);
    for (uint64_t at = 1536; !r && at < bat_end; at += 65536)
        r = wvd_src_write(src, at, buf, (size_t)WVD_MIN(bat_end - at, 65536ull));
    return r;
}

static int create_qcow2(wvd_source *src, uint64_t size, uint8_t *buf)
{
    const uint32_t bits = 16, cluster = 1u << bits;
    uint32_t l1 = (uint32_t)((size - 1) >> (2 * bits - 3)) + 1;
    uint32_t used = 3 + (l1 * 8 + cluster - 1) / cluster;
    int r;

    if (size > (1ull << 50))
        return WVD_EUNSUPP;
    r = wvd_src_grow(src, (uint64_t)used << bits);      /* zeros: the L1 table */
    for (uint32_t i = 0; i < used; i++)
        wr_be16(buf + i * 2, 1);
    if (!r)
        r = wvd_src_write(src, 2ull * cluster, buf, cluster);
    memset(buf, 0, cluster);
    wr_be64(buf, 2ull * cluster);
    if (!r)
        r = wvd_src_write(src, cluster, buf, 512);
    memcpy(buf, "QFI\xfb", 4);
    wr_be32(buf + 4, 3);
    wr_be64(buf + 8, 0);
    wr_be32(buf + 20, bits);
    wr_be64(buf + 24, size);
    wr_be32(buf + 36, l1);
    wr_be64(buf + 40, 3ull * cluster);
    wr_be64(buf + 48, cluster);
    wr_be32(buf + 56, 1);
    wr_be32(buf + 96, 4);
    wr_be32(buf + 100, 104);
    return r ? r : wvd_src_write(src, 0, buf, 512);
}

int wvd_create(wvd_source *src, const char *format, uint64_t size, uint32_t sector_size)
{
    uint8_t *buf;
    int r;

    if (!src->write || !src->flush)
        return WVD_EROFS;
    if (!size || size > INT64_MAX - 4096 || (sector_size != 512 && sector_size != 4096) || size % sector_size || src->size)
        return WVD_EINVAL;
    if (sector_size != 512 && !wvd_ascii_equal(format, "vhdx"))
        return WVD_EUNSUPP;             /* they have no field for it */
    buf = wvd_alloc(65536);
    if (!buf)
        return WVD_ENOMEM;
    if (wvd_ascii_equal(format, "raw")) {
        /* By and by, so that others get a turn at the volume. */
        for (r = WVD_OK; !r && src->size < size;)
            r = wvd_src_grow(src, WVD_MIN(size, (src->size / (512 * MIB) + 1) * (512 * MIB)));
    } else if (wvd_ascii_equal(format, "vhd")) {
        r = create_vhd(src, size, buf);
    } else if (wvd_ascii_equal(format, "vhdx")) {
        r = wvd_vhdx_create(src, size, sector_size, NULL, NULL, buf);
    } else if (wvd_ascii_equal(format, "qcow2")) {
        r = create_qcow2(src, size, buf);
    } else {
        r = WVD_ENOFMT;
    }
    if (!r)
        r = src->flush(src);
    wvd_free(buf);
    return r;
}

int wvd_create_child(wvd_source *src, const wvd_image *parent, const char *path)
{
    wvd_info info;
    uint8_t *buf;
    int r;

    if (!src->write || !src->flush)
        return WVD_EROFS;
    wvd_get_info(parent, &info);
    if (info.depth >= WVD_MAX_DEPTH)    /* wvd_open would not take the child */
        return WVD_EUNSUPP;
    if (src->size || parent->fmt != &wvd_format_vhdx || !*path)
        return WVD_EINVAL;
    buf = wvd_alloc(65536);
    if (!buf)
        return WVD_ENOMEM;
    r = wvd_vhdx_create(src, parent->size, parent->sector_size, parent, path, buf);
    if (!r)
        r = src->flush(src);
    wvd_free(buf);
    return r;
}
