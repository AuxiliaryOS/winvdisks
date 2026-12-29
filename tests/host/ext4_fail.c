/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ext4_fail partition op from to mode n reopen: one call of the writer, with its n-th allocation (mode m), write (w) or
 * flush (f) failing, and only that one. Then, on the same volume, opened again if reopen is 1: a new file /B is made and
 * written, one more name is put into /d and into /e, and what from and to name is removed. op: create, mkdir, mv, rm.
 * Exit 9: n was never reached.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "vol_ext4.c"
#include "wvd_volume.h"
#include "wvd_fs.h"

/* Failing allocations: the objects are linked with --wrap. */
static long left = -1;
static char mode;
static int hit;

static int fails(char kind)
{
    if (mode != kind || left < 0 || left--)
        return 0;
    hit = 1;
    return 1;
}

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n) { return fails('m') ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t m) { return fails('m') ? NULL : __real_calloc(n, m); }
void *__wrap_realloc(void *p, size_t n) { return fails('m') ? NULL : __real_realloc(p, n); }
const char *__asan_default_options(void) { return "detect_leaks=0"; }

void *wvd_alloc(size_t n) { return calloc(1, n); }
void wvd_free(void *p) { free(p); }
int wvd_on_large_stack(int (*fn)(void *arg), void *arg) { return fn(arg); }
bool wvd_ignore_checksums;
void wvd_random(void *buf, size_t len) { memset(buf, 0x5A, len); }

static int fd;
static int rd(wvd_source *s, uint64_t o, void *b, size_t n) { (void)s; return pread(fd, b, n, o) == (ssize_t)n ? 0 : WVD_EIO; }
static long written_before;             /* writes of the call in front of the failure */
static int wr(wvd_source *s, uint64_t o, const void *b, size_t n)
{
    (void)s;
    if (left >= 0 && !hit)
        written_before++;
    return fails('w') || pwrite(fd, b, n, o) != (ssize_t)n ? WVD_EIO : 0;
}
static int fl(wvd_source *s) { (void)s; return fails('f') ? WVD_EIO : 0; }

int main(int argc, char **argv)
{
    static uint8_t pattern[8192];
    wvd_source src = { 0 }, *direct;
    wvd_volume *v = NULL;
    const char *op, *from, *to;
    int r, reopen;

    if (argc != 8 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    op = argv[2];
    from = argv[3];
    to = argv[4];
    reopen = atoi(argv[7]);
    src.size = (uint64_t)lseek(fd, 0, SEEK_END);
    src.read = rd;
    src.write = wr;
    src.flush = fl;
    if (wvd_volume_open(&src, "ext4", NULL, &v))
        return 2;
    mode = argv[5][0];
    left = atol(argv[6]);
    r = !strcmp(op, "create") ? wvd_volume_create(v, from, false) : !strcmp(op, "mkdir") ? wvd_volume_create(v, from, true)
        : !strcmp(op, "mv") ? wvd_volume_rename(v, from, to) : wvd_volume_remove(v, from);
    left = -1;
    printf("op: %s\n", wvd_strerror(r));
    if (!hit) {
        wvd_volume_close(v);
        return 9;
    }
    printf("written before: %ld\n", written_before);
    if (reopen) {
        wvd_volume_close(v);
        r = wvd_volume_open(&src, "ext4", NULL, &v);
        if (r) {
            printf("not opened again: %s\n", wvd_strerror(r));
            return 0;
        }
    }
    memset(pattern, 'B', sizeof(pattern));
    r = wvd_volume_create(v, "/B", false);
    if (!r)
        r = wvd_volume_grow(v, "/B", sizeof(pattern));
    if (r == WVD_EUNSUPP) {             /* a file with a classic map does not grow: it is written as it gets longer */
        vol *fs = ((struct { const volume_ops *ops; void *fs; } *)v)->fs;
        file *f = NULL;
        off_t at = 0;
        size_t n = 0;
        int e = walk(fs, "/B", &f, NULL);

        if (!e)
            e = ext_file_write(f, pattern, sizeof(pattern), &n, &at);
        r = on_disk(fs, done(fs, f, e)) ? WVD_EIO : WVD_OK;
    }
    printf("B: %s\n", wvd_strerror(r));
    if (r) {
        wvd_volume_close(v);
        return 0;
    }
    wvd_volume_close(v);
    memset(pattern, 'B', sizeof(pattern));
    r = wvd_fs_open_file(&src, "ext4", "/B", true, &direct);
    if (!r)
        r = direct->write(direct, 0, pattern, sizeof(pattern));
    printf("B written: %s\n", wvd_strerror(r));
    if (r)
        return 0;
    r = wvd_volume_open(&src, "ext4", NULL, &v);
    if (r) {
        printf("after B, not opened again: %s\n", wvd_strerror(r));
        return 0;
    }
    /* A directory that the failed call gave a block, but no size for it, takes that block now and writes all of it. */
    for (const char *dir = "de"; *dir; dir++) {
        char name[240];

        snprintf(name, sizeof(name), "/%c/%0230d", *dir, 0);
        printf("more in %c: %s\n", *dir, wvd_strerror(wvd_volume_create(v, name, false)));
    }
    printf("remove: %s", wvd_strerror(wvd_volume_remove(v, from)));
    if (strcmp(to, "-"))
        printf(", %s", wvd_strerror(wvd_volume_remove(v, to)));
    printf("\n");
    wvd_volume_close(v);
    return 0;
}
