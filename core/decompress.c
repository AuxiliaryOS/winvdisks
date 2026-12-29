/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compressed clusters, through zlib and zstd from external/. */
#include "wvd_int.h"
#include "zlib.h"
#include "zstd.h"

static voidpf z_alloc(voidpf opaque, uInt items, uInt size)
{
    (void)opaque;
    return wvd_alloc((size_t)items * size);
}

static void z_free(voidpf opaque, voidpf p)
{
    (void)opaque;
    wvd_free(p);
}

int wvd_inflate_raw(const void *in, size_t in_len, void *out, size_t out_len)
{
    z_stream z = { 0 };
    int r;

    z.zalloc = z_alloc;
    z.zfree = z_free;
    z.next_in = (Bytef *)in;
    z.avail_in = (uInt)in_len;
    z.next_out = out;
    z.avail_out = (uInt)out_len;
    /* QEMU packs with a 4 KiB window; the output buffer is the window, so the size costs nothing. */
    r = inflateInit2(&z, -15);
    if (r != Z_OK)
        return r == Z_MEM_ERROR ? WVD_ENOMEM : WVD_ECORRUPT;
    r = inflate(&z, Z_FINISH);
    inflateEnd(&z);
    if (r == Z_MEM_ERROR)
        return WVD_ENOMEM;
    /* A full output is what counts: the stream may end exactly there without saying so. */
    return !z.avail_out && (r == Z_STREAM_END || r == Z_BUF_ERROR || r == Z_OK) ? WVD_OK : WVD_ECORRUPT;
}

int wvd_zstd(const void *in, size_t in_len, void *out, size_t out_len)
{
    const uint8_t *src = in;
    uint8_t *dst = out;
    ZSTD_DCtx *ctx = ZSTD_createDCtx();
    int r = WVD_OK;

    if (!ctx)
        return WVD_ENOMEM;
    /* The end of the last frame is only known by walking it: the input is padded to a sector. */
    while (out_len) {
        size_t frame = ZSTD_findFrameCompressedSize(src, in_len), n;

        if (ZSTD_isError(frame)) {
            r = WVD_ECORRUPT;
            break;
        }
        n = ZSTD_decompressDCtx(ctx, dst, out_len, src, frame);
        if (ZSTD_isError(n) || !n) {
            r = WVD_ECORRUPT;
            break;
        }
        src += frame;
        in_len -= frame;
        dst += n;
        out_len -= n;
    }
    ZSTD_freeDCtx(ctx);
    return r;
}
