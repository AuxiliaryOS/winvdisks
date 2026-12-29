/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ext4_l05 partition: the last logical block number belongs to no file. Looking it up and writing there are refused at
 * once, and a search for no blocks is refused, too. The volume holds a file /a.img and stays as it was.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "vol_ext4.c"
#include "wvd_volume.h"

void *wvd_alloc(size_t n) { return calloc(1, n); }
void wvd_free(void *p) { free(p); }
int wvd_on_large_stack(int (*fn)(void *arg), void *arg) { return fn(arg); }

static int fd;
static int rd(wvd_source *s, uint64_t o, void *b, size_t n) { (void)s; return pread(fd, b, n, o) == (ssize_t)n ? 0 : WVD_EIO; }
static int wr(wvd_source *s, uint64_t o, const void *b, size_t n) { (void)s; return pwrite(fd, b, n, o) == (ssize_t)n ? 0 : WVD_EIO; }
static int fl(wvd_source *s) { (void)s; return 0; }

static int failed;

static void refused(const char *what, int r, int want)
{
    if (r != want) {
        printf("%s: %d\n", what, r);
        failed = 1;
    }
}

int main(int argc, char **argv)
{
    wvd_source src = { 0 };
    wvd_volume *v = NULL;
    file *f = NULL;
    ext_node *node;
    ext_super *sb;
    uint64_t phys, start;
    uint32_t run, got;
    bool unwritten;
    vol *fs;

    if (argc != 2 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    src.size = (uint64_t)lseek(fd, 0, SEEK_END);
    src.read = rd;
    src.write = wr;
    src.flush = fl;
    if (wvd_volume_open(&src, "ext4", NULL, &v))
        return 2;
    fs = ((struct { const volume_ops *ops; void *fs; } *)v)->fs;
    if (walk(fs, "/a.img", &f, NULL))
        return 2;
    node = ext_file_node(f);
    sb = node->sb;
    refused("look up", ext_extent_find(node, UINT32_MAX, &phys, &unwritten, &run), EFBIG);
    refused("the block in front of it", ext_extent_find(node, UINT32_MAX - 1, &phys, &unwritten, &run), 0);
    refused("its room", run == 1 ? 0 : (int)run, 0);
    refused("fill", ext_extent_fill(node, (uint64_t)UINT32_MAX * sb->block_size, sb->block_size), EFBIG);
    refused("nothing", ext_alloc_run(sb, 0, 0, &start, &got), EINVAL);
    refused("close", done(fs, f, 0), 0);
    refused("close the volume", wvd_volume_close(v), WVD_OK);
    return failed;
}
