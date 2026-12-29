/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * grow_close partition path n: a write to a new block of the image at path, which makes its file longer. The n-th flush while
 * the volume is being closed fails; 0: none does. Says what each attempt to grow the file returned, what the write did, and how
 * many flushes the close made.
 */
#define main wvdtest_main
#include "wvdtest.c"
#undef main
#include "wvd_volume.h"

const char *__asan_default_options(void) { return "detect_leaks=0"; }

static bool closing;
static int flushes, fail_flush;
static int (*real_flush)(wvd_source *src);

static int flush(wvd_source *src)
{
    if (closing && ++flushes == fail_flush)
        return WVD_EIO;
    return real_flush(src);
}

int __real_wvd_volume_close(wvd_volume *v);
int __real_wvd_volume_grow(wvd_volume *v, const char *path, uint64_t size);

int __wrap_wvd_volume_close(wvd_volume *v)
{
    int r;

    closing = true;
    r = __real_wvd_volume_close(v);
    closing = false;
    return r;
}

int __wrap_wvd_volume_grow(wvd_volume *v, const char *path, uint64_t size)
{
    int r = __real_wvd_volume_grow(v, path, size);

    printf("grow to %llu: %s\n", (unsigned long long)size, r ? wvd_strerror(r) : "ok");
    return r;
}

int main(int argc, char **argv)
{
    static uint8_t data[4096];
    const wvd_options opts = { .writable = true };
    wvd_source *part, *file;
    wvd_image *img;
    int r;

    CHECK(argc == 4);
    arg_writable = true;
    part = file_open(argv[1]);
    CHECK(part);
    real_flush = part->flush;
    part->flush = flush;
    CHECK(!wvd_fs_open_file(part, NULL, argv[2], true, &file));
    CHECK(!wvd_open(file, &opts, &img));
    memset(data, 0xA5, sizeof(data));
    flushes = 0;
    fail_flush = atoi(argv[3]);
    r = wvd_write(img, 500ull << 20, data, sizeof(data));
    printf("write: %s\nflushes of the close: %d\n", r ? wvd_strerror(r) : "ok", flushes);
    return 0;
}
