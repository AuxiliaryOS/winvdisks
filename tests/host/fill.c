/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * fill partition path offset length mode n: one write into the file in place, and the flush behind it, with a fault. mode:
 * m, k, w, f: the n-th allocation of the writer, of the core, write or flush fails, and only that one; c: the power goes after n writes, and of the 1 KiB
 * pieces written since the last flush each is lost or not (SEED); n: no fault. What the bytes written are says where each goes. Says what the write
 * returned. Exit 9: n was never reached. What is written depends on the place of each byte, see fill.sh.
 */
#include <stdlib.h>
void *__real_calloc(size_t n, size_t m);
#define main wvdtest_main
#define calloc __real_calloc            /* the test's own allocator fails by its own count, mode k */
#include "wvdtest.c"
#undef calloc
#undef main

const char *__asan_default_options(void) { return "detect_leaks=0"; }

static long left = -1;
static char mode;
static int hit;
static long seen[128];                  /* how many of each kind the write met: the places a fault can be */

static int fails(char kind)
{
    seen[(int)kind]++;
    if (mode != kind || left < 0 || left--)
        return 0;
    hit = 1;
    return 1;
}

void *__real_malloc(size_t n);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n) { return fails('m') ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t m) { return fails('m') ? NULL : __real_calloc(n, m); }
void *__wrap_realloc(void *p, size_t n) { return fails('m') ? NULL : __real_realloc(p, n); }

static int (*real_write)(wvd_source *src, uint64_t offset, const void *buf, size_t len);
static int (*real_flush)(wvd_source *src);
static struct { uint64_t at; uint8_t old[1024]; } undo[65536];
static unsigned undos;

static int part_write(wvd_source *src, uint64_t offset, const void *buf, size_t len)
{
    int r;

    if (fails('w'))
        return WVD_EIO;
    if (mode == 'c' && left >= 0)
        for (size_t i = 0; i < len; i += 1024) {
            CHECK(undos < 65536 && !src->read(src, offset + i, undo[undos].old, 1024));
            undo[undos++].at = offset + i;
        }
    r = real_write(src, offset, buf, len);
    if (!r && mode == 'c' && left >= 0 && !left--) {
        while (undos--)
            if (rand() & 1)
                CHECK(!real_write(src, undo[undos].at, undo[undos].old, 1024));
        CHECK(!real_flush(src));
        _exit(0);
    }
    return r;
}

static int part_flush(wvd_source *src)
{
    if (fails('f'))
        return WVD_EIO;
    undos = 0;
    return real_flush(src);
}

int main(int argc, char **argv)
{
    static uint8_t data[1 << 20], back[1 << 20], beside[65536], after[65536];
    static void *open;
    wvd_source *part, *file, *other;
    uint64_t place = 0, place_after = 0, n;
    wvd_source *below;
    uint64_t offset;
    size_t len;
    int r;

    CHECK(argc == 7);
    arg_writable = true;
    part = file_open(argv[1]);
    CHECK(part);
    real_write = part->write;
    real_flush = part->flush;
    part->write = part_write;
    part->flush = part_flush;
    offset = strtoull(argv[3], NULL, 0);
    len = (size_t)strtoull(argv[4], NULL, 0);
    CHECK(len <= sizeof(data));
    srand(getenv("SEED") ? atoi(getenv("SEED")) * 100003 + atoi(argv[6]) : 1);
    part->shared = &open;
    /* Another file of the volume is open meanwhile, as another disk would be: it stays where it is. */
    CHECK(!wvd_fs_open_file(part, NULL, "/j", true, &other));
    CHECK(!other->read(other, 0, beside, sizeof(beside)));
    n = sizeof(beside);
    CHECK(!other->place(other, 0, &n, &below, &place));
    CHECK(!wvd_fs_open_file(part, NULL, argv[2], true, &file));
    /* Every byte has its top bit, which no byte of the old file has, and each word of four says where it is. */
    for (size_t i = 0; i < len; i++)
        data[i] = (uint8_t)(0x80 | ((((offset + i) & ~3ull) >> (7 * ((offset + i) & 3))) & 0x7F));
    mode = argv[5][0];
    left = atol(argv[6]);
    allocs = 0;
    fail_at = mode == 'k' ? left : -1;
    memset(seen, 0, sizeof(seen));
    r = file->write(file, offset, data, len);
    if (!r)
        r = file->flush(file);
    /* Without a fault: the places there are, for fill.sh to choose from. A cut is behind a write that was done. */
    if (mode == 'n')
        printf("points: m=%ld k=%ld w=%ld f=%ld c=%ld\n", seen['m'], (long)allocs, seen['w'], seen['f'], seen['w']);
    hit |= mode == 'k' && allocs > fail_at;
    fail_at = -1;
    left = -1;
    mode = 0;
    printf("write: %s\n", r ? wvd_strerror(r) : "ok");
    n = sizeof(beside);
    CHECK(!other->place(other, 0, &n, &below, &place_after) && !other->read(other, 0, after, sizeof(after)));
    printf("beside: %s\n", place == place_after && !memcmp(beside, after, sizeof(after)) ? "as it was" : "MOVED");
    if (!r)
        printf("read back: %s\n", !file->read(file, offset, back, len) && !memcmp(back, data, len) ? "ok" : "WRONG");
    fflush(NULL);
    return hit || argv[5][0] == 'n' ? 0 : 9;
}
