/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ext4_replay partition pattern n: three files open for writing. The writes of the partition fail from the n-th on while b
 * grows. Then c grows, so the writer opens the volume again with a still open, and a gets the pattern. Exit 9: n was never
 * reached.
 */
#define main wvdtest_main
#include "wvdtest.c"
#undef main

/* The files stay open to the end. */
const char *__asan_default_options(void) { return "detect_leaks=0"; }

static long left = -1;
static bool hit;
static int (*real_write)(wvd_source *, uint64_t, const void *, size_t);
static int (*real_flush)(wvd_source *);

static int failing_write(wvd_source *s, uint64_t o, const void *b, size_t n)
{
    if (!left) {
        hit = true;
        return WVD_EIO;
    }
    if (left > 0)
        left--;
    return real_write(s, o, b, n);
}

static int failing_flush(wvd_source *s)
{
    if (!left) {
        hit = true;
        return WVD_EIO;
    }
    return real_flush(s);
}

int main(int argc, char **argv)
{
    static uint8_t pattern[3000000];
    void *open = NULL;
    wvd_source *part, *a, *b, *c;
    FILE *in;
    int first, second, third;

    CHECK(argc == 4);
    in = fopen(argv[2], "rb");
    CHECK(in && fread(pattern, 1, sizeof(pattern), in) == sizeof(pattern));
    arg_writable = true;
    part = file_open(argv[1]);
    CHECK(part);
    part->shared = &open;
    real_write = part->write;
    real_flush = part->flush;
    part->write = failing_write;
    part->flush = failing_flush;
    CHECK(!wvd_fs_open_file(part, NULL, "/a.img", true, &a));
    CHECK(!wvd_fs_open_file(part, NULL, "/b.img", true, &b));
    CHECK(!wvd_fs_open_file(part, NULL, "/c.img", true, &c));
    left = atol(argv[3]);
    first = b->resize(b, 12000000);
    left = -1;
    if (!hit)
        return 9;
    second = c->resize(c, 8000000);
    third = a->write(a, 0, pattern, sizeof(pattern));
    if (!third)
        third = a->flush(a);
    printf("b: %s, c: %s, a: %s\n", wvd_strerror(first), wvd_strerror(second), wvd_strerror(third));
    return third != 0;
}
