/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * shrink_fail partition path offset length write: the range of the image at path is discarded and the image made smaller, which
 * cuts its file. write: 1, the first write to the partition while the file is being made shorter fails; 0, none does. Says
 * what making the file shorter returned, how many discards reached the partition meanwhile, and what compaction returned.
 */
#define main wvdtest_main
#include "wvdtest.c"
#undef main

const char *__asan_default_options(void) { return "detect_leaks=0"; }

static bool shortening, discarding, fail_write, footer_discarded;
static int discards;
static uint64_t footer_at;              /* where on the partition the last 512 bytes of the file are */
static uint64_t footer_from;            /* and where in the file */
static int end_read;                    /* "open": 1, the end of the file reads as zeros; 2, it cannot be read */
static int (*real_read)(wvd_source *src, uint64_t offset, void *buf, size_t len);
static int (*real_write)(wvd_source *src, uint64_t offset, const void *buf, size_t len);
static int (*real_discard)(wvd_source *src, uint64_t offset, uint64_t len);
static int (*real_shrink)(wvd_source *src, uint64_t size);

static int part_write(wvd_source *src, uint64_t offset, const void *buf, size_t len)
{
    if (shortening && !discarding && fail_write) {       /* a discard here is done by writing, and its failure is ignored */
        fail_write = false;
        return WVD_EIO;
    }
    return real_write(src, offset, buf, len);
}

/* As the driver on Windows does it: only the blocks of 4 KiB that lie within the range as a whole. */
static int part_discard(wvd_source *src, uint64_t offset, uint64_t len)
{
    const uint64_t from = (offset + 4095) & ~4095ull, to = (offset + len) & ~4095ull;
    int r = WVD_OK;

    discards += shortening;
    if (from >= to)
        return WVD_OK;
    footer_discarded |= shortening && from <= footer_at && footer_at + 512 <= to;
    if (shortening)
        printf("discard %llu..%llu, footer at %llu\n", (unsigned long long)from, (unsigned long long)to, (unsigned long long)footer_at);
    discarding = true;
    r = real_discard(src, from, to - from);
    discarding = false;
    return r;
}

static int end_of_file(wvd_source *src, uint64_t offset, void *buf, size_t len)
{
    int r;

    if (offset + len <= footer_from)
        return real_read(src, offset, buf, len);
    if (end_read == 2)
        return WVD_EIO;
    r = real_read(src, offset, buf, len);
    if (!r && offset >= footer_from)
        memset(buf, 0, len);
    return r;
}

/* shrink_fail open image kind: how the image opens when the footer at its end is not valid (1) or cannot be read (2). */
static int open_damaged(const char *path, int kind)
{
    static uint8_t data[512];
    wvd_source *file = file_open(path);
    wvd_image *img;
    int r;

    CHECK(file);
    footer_from = file->size - 512;
    end_read = kind;
    real_read = file->read;
    file->read = end_of_file;
    r = wvd_open(file, &(const wvd_options){ .format = "vhd" }, &img);   /* told the format: no probe to hide the error */
    if (!r)
        r = wvd_read(img, 0, data, sizeof(data));
    printf("open: %s\n", r ? wvd_strerror(r) : "ok");
    return 0;
}

static int file_shorten(wvd_source *src, uint64_t size)
{
    int r;

    shortening = true;
    r = real_shrink(src, size);
    shortening = false;
    printf("shorten to %llu: %s\n", (unsigned long long)size, r ? wvd_strerror(r) : "ok");
    return r;
}

int main(int argc, char **argv)
{
    const wvd_options opts = { .writable = true };
    wvd_source *part, *file;
    wvd_image *img;
    bool more = true;
    int r;

    if (argc == 4 && !strcmp(argv[1], "open"))
        return open_damaged(argv[2], atoi(argv[3]));
    CHECK(argc == 6);
    arg_writable = true;
    part = file_open(argv[1]);
    CHECK(part);
    real_write = part->write;
    real_discard = part->discard;
    part->write = part_write;
    part->discard = part_discard;
    CHECK(!wvd_fs_open_file(part, NULL, argv[2], true, &file));
    {
        uint64_t n = 512;
        wvd_source *below;

        CHECK(!file->place(file, file->size - 512, &n, &below, &footer_at) && below == part && n == 512);
    }
    real_shrink = file->shrink;
    file->shrink = file_shorten;
    CHECK(!wvd_open(file, &opts, &img));
    CHECK(!wvd_discard(img, strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0)));
    fail_write = atoi(argv[5]);
    for (r = WVD_OK; !r && more;)
        r = wvd_compact(img, &more);
    printf("discards while shortening: %d\nthe footer at the end among them: %s\ncompact: %s\n", discards,
           footer_discarded ? "yes" : "no", r ? wvd_strerror(r) : "ok");
    return 0;                           /* without closing the image: as the failure left it */
}
