/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ext4_tree partition op path arg mode n: one call of the writer with a fault. op: write (one block of 'W' at byte arg),
 * twice (write, which is refused for want of room; then /fill is emptied and it is written again in the same session),
 * create, rm, replace (/y renamed over path), shrink (to arg bytes), open (the faults are in the mounting, which sees to orphans). mode: m, w, f: the n-th allocation, write or flush fails, and only that one; c: the
 * power goes after n writes, and of the 1 KiB pieces written since the last flush each is lost or not (SEED); a: the same,
 * right behind the call, if it said it was done.
 * Exit 9: n was never reached. The call's result is printed.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "vol_ext4.c"
#include "wvd_volume.h"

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
static struct { uint64_t at; char old[1024]; } undo[65536];
static unsigned undos;

static int rd(wvd_source *s, uint64_t o, void *b, size_t n) { (void)s; return pread(fd, b, n, o) == (ssize_t)n ? 0 : WVD_EIO; }
static int wr(wvd_source *s, uint64_t o, const void *b, size_t n)
{
    (void)s;
    if (fails('w'))
        return WVD_EIO;
    if ((mode == 'c' || mode == 'a') && left >= 0)
        for (size_t i = 0; i < n; i += 1024) {
            if (undos == 65536 || pread(fd, undo[undos].old, 1024, o + i) != 1024)
                abort();
            undo[undos++].at = o + i;
        }
    if (pwrite(fd, b, n, o) != (ssize_t)n)
        return WVD_EIO;
    if (mode == 'c' && left >= 0 && !left--) {
        while (undos--)
            if (rand() & 1 && pwrite(fd, undo[undos].old, 1024, undo[undos].at) != 1024)
                abort();
        _exit(0);
    }
    return 0;
}
/* The power goes: of what was written since the last flush, each piece is lost or not. */
static void stop(void)
{
    while (undos--)
        if (rand() & 1 && pwrite(fd, undo[undos].old, 1024, undo[undos].at) != 1024)
            abort();
    _exit(0);
}
static int fl(wvd_source *s)
{
    (void)s;
    if (fails('f'))
        return WVD_EIO;
    undos = 0;
    return 0;
}

int main(int argc, char **argv)
{
    static uint8_t data[4096];
    wvd_source src = { 0 };
    wvd_volume *v = NULL;
    const char *op, *path;
    unsigned long long arg;
    int r;

    if (argc != 7 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    op = argv[2];
    path = argv[3];
    arg = strtoull(argv[4], NULL, 0);
    srand(getenv("SEED") ? atoi(getenv("SEED")) * 100003 + atoi(argv[6]) : 1);
    src.size = (uint64_t)lseek(fd, 0, SEEK_END);
    src.read = rd;
    src.write = wr;
    src.flush = fl;
    if (!strcmp(op, "open")) {          /* the fault is in what mounting the volume does: see to orphans */
        mode = argv[5][0];
        left = atol(argv[6]);
        r = wvd_volume_open(&src, "ext4", NULL, &v);
        if (mode == 'a' && !r)
            stop();
        left = -1;
        mode = 0;
        printf("op: %d\n", r);
        if (!r)
            wvd_volume_close(v);
        return hit ? 0 : 9;
    }
    if (wvd_volume_open(&src, "ext4", NULL, &v))
        return 2;
    mode = argv[5][0];
    left = atol(argv[6]);
    if (!strcmp(op, "write") || !strcmp(op, "twice")) {
        vol *fs = ((struct { const volume_ops *ops; void *fs; } *)v)->fs;
        ext_super *sb = fs->fs.userdata;
        file *f = NULL;
        off_t at = (off_t)arg;
        size_t done_bytes = 0;

        memset(data, 'W', sizeof(data));
        r = walk(fs, path, &f, NULL);
        if (!r)
            r = ext_file_write(f, data, sb->block_size, &done_bytes, &at);
        r = on_disk(fs, done(fs, f, r));
        if (!strcmp(op, "twice")) {
            printf("first: %d\n", r);
            r = wvd_volume_shrink(v, "/fill", 0);
            at = (off_t)arg;
            f = NULL;
            if (!r)
                r = walk(fs, path, &f, NULL);
            if (!r)
                r = ext_file_write(f, data, sb->block_size, &done_bytes, &at);
            r = on_disk(fs, done(fs, f, r));
        }
    } else if (!strcmp(op, "create")) {
        r = wvd_volume_create(v, path, false);
    } else if (!strcmp(op, "grow")) {
        r = wvd_volume_grow(v, path, arg);
    } else if (!strcmp(op, "rm")) {
        r = wvd_volume_remove(v, path);
    } else if (!strcmp(op, "replace")) {    /* /y is renamed over path, which the volume's own rename does not do */
        vol *fs = ((struct { const volume_ops *ops; void *fs; } *)v)->fs;
        file *from = NULL, *dir = NULL;
        char name[256];

        r = walk(fs, "/y", &from, NULL);
        if (!r)
            r = walk(fs, path, &dir, name);
        if (!r)
            r = ext_rename_cb(from, dir, name, NULL, 0);
        r = done(fs, dir, r);
        r = on_disk(fs, done(fs, from, r));
    } else {
        r = wvd_volume_shrink(v, path, arg);
    }
    if (mode == 'a' && !r)
        stop();                         /* right behind a call that said it was done */
    left = -1;
    mode = 0;
    printf("op: %d\n", r);
    wvd_volume_close(v);
    return hit ? 0 : 9;
}
