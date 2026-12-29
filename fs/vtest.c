/* SPDX-License-Identifier: GPL-2.0-or-later */
/* vtest IMAGE f2fs|ext4: as fsw and esw, but through wvd_volume.h. Commands: mkdir, create, rm PATH; mv FROM TO; grow PATH SIZE; shrink PATH SIZE; reopen. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "wvd_volume.h"

void *wvd_alloc(size_t n) { return calloc(1, n); }
void wvd_free(void *p) { free(p); }
static int fd;
static unsigned long long reads, writes, bytes, flushes;
static struct { uint64_t at; size_t n; char *old; } undo[1 << 20];
static unsigned undos, cut, seed;

static int rd(wvd_source *s, uint64_t o, void *b, size_t n) { (void)s; reads++; return pread(fd, b, n, o) == (ssize_t)n ? 0 : WVD_EIO; }
/* CUT=n: the power goes after n writes. Of each write since the last flush, any of its 4 KiB pieces may be lost. */
static int wr(wvd_source *s, uint64_t o, const void *b, size_t n)
{
    (void)s;
    writes++, bytes += n;
    if (cut)
        for (size_t i = 0; i < n; i += 4096) {
            if (undos == 1 << 20)
                abort();
            undo[undos].at = o + i;
            undo[undos].n = n - i < 4096 ? n - i : 4096;
            undo[undos].old = malloc(4096);
            if (pread(fd, undo[undos].old, undo[undos].n, o + i) != (ssize_t)undo[undos].n)
                abort();
            undos++;
        }
    if (pwrite(fd, b, n, o) != (ssize_t)n)
        return WVD_EIO;
    if (cut && !--cut) {
        srand(seed);
        for (unsigned i = undos; i--;)
            if (rand() & 1 && pwrite(fd, undo[i].old, undo[i].n, undo[i].at) < 0)
                abort();
        printf("CUT\n");
        fflush(stdout);
        _exit(9);
    }
    return 0;
}
static int fl(wvd_source *s)
{
    (void)s;
    flushes++;
    while (undos)
        free(undo[--undos].old);
    return 0;
}

int main(int argc, char **argv)
{
    wvd_source src = { .read = rd, .write = wr, .flush = fl };
    wvd_volume *v;
    char line[4096];
    int r, bad = 0;

    if (argc != 3 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    seed = cut = getenv("CUT") ? atoi(getenv("CUT")) : 0;
    src.size = lseek(fd, 0, SEEK_END);
    r = wvd_volume_open(&src, argv[2], NULL, &v);
    if (r) {
        printf("open: %d\n", r);
        return 1;
    }
    while (fgets(line, sizeof(line), stdin)) {
        char *c = strtok(line, " \n"), *a = strtok(NULL, " \n"), *b = strtok(NULL, " \n");

        if (!c)
            continue;
        if (!strcmp(c, "reopen")) {
            r = wvd_volume_close(v);
            if (!r)
                r = wvd_volume_open(&src, argv[2], NULL, &v);
            printf("done %d\n", r);
            if (r)
                return 1;
            continue;
        }
        r = !strcmp(c, "mkdir") || !strcmp(c, "create") ? wvd_volume_create(v, a, *c == 'm') : !strcmp(c, "rm") ? wvd_volume_remove(v, a)
          : !strcmp(c, "mv") ? wvd_volume_rename(v, a, b) : !strcmp(c, "grow") ? wvd_volume_grow(v, a, strtoull(b, NULL, 0)) : !strcmp(c, "shrink") ? wvd_volume_shrink(v, a, strtoull(b, NULL, 0)) : WVD_EINVAL;
        printf("done %d\n", r);
        bad |= r;
    }
    r = wvd_volume_close(v);
    if (r)
        printf("close: %d\n", r), bad = 1;
    printf("reads %llu writes %llu bytes %llu flushes %llu\n", reads, writes, bytes, flushes);
    return !!bad;
}
