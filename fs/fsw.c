/* SPDX-License-Identifier: GPL-2.0-or-later */
/* fsw IMAGE COMMAND...: change an f2fs, for tests. Commands are read from the standard input, one a line. */
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include "f2/writer-private.h"
#include <kernel/fs/f2fs-namespace.h>
int f2fs_probe(optical_super *s);
void f2fs_destroy(optical_super *s);
int f2fs_ino_write(optical_super *s, uint32_t ino, uint64_t at, const void *p, size_t n);
int f2fs_ino_reclaim(optical_super *s, uint32_t ino);


static int fd;
static int rd(wvd_source *s, uint64_t o, void *b, size_t n) { (void)s; return pread(fd, b, n, o) == (ssize_t)n ? 0 : WVD_EIO; }
/* CUT=n: the power goes after n writes. Of the writes since the last flush, each is lost or not. */
static struct { uint64_t at; size_t n; char *old; } undo[65536];
static unsigned undos, cut, seed = 1;
static int wr(wvd_source *s, uint64_t o, const void *b, size_t n)
{
    (void)s;
    if (cut) {
        if (undos == 65536)
            abort();
        undo[undos].at = o;
        undo[undos].n = n;
        undo[undos].old = malloc(n);
        if (pread(fd, undo[undos].old, n, o) != (ssize_t)n)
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
    while (undos)
        free(undo[--undos].old);
    return 0;
}
static int dfl(gendisk *d) { return blk_flush(d); }

static optical_super sb;
static f2fs_ns_store store;
static f2fs_ns_store_ops ops;
static void bind_ops(void) { if (f2fs_ns_store_bind(&store, &sb, &ops)) abort(); }

/* The inode of the folder of path, and the last name in it */
static int parent(const char *path, uint32_t *ino, const char **name)
{
    *ino = f2fs_volume_of(&sb)->root_ino;
    for (;;) {
        const char *end;
        f2fs_ns_entry e;
        int r;

        while (*path == '/')
            path++;
        end = strchr(path, '/');
        if (!end) {
            *name = path;
            return 0;
        }
        bind_ops();
        r = f2fs_ns_lookup(&ops, *ino, (const uint8_t *)path, end - path, &e);
        if (r)
            return r;
        *ino = e.ino;
        path = end;
    }
}

static int find(const char *path, uint32_t *ino)
{
    const char *name;
    f2fs_ns_entry e;
    int r = parent(path, ino, &name);

    if (r)
        return r;
    bind_ops();
    r = f2fs_ns_lookup(&ops, *ino, (const uint8_t *)name, strlen(name), &e);
    *ino = e.ino;
    return r;
}

int main(int argc, char **argv)
{
    static const struct block_ops bops = { dfl };
    static queue_limits lim;
    static request_queue q;
    wvd_source src = { .read = rd, .write = wr, .flush = fl };
    gendisk disk = { .src = &src, .ops = &bops, .queue = &q };
    char line[4096];
    int r, bad = 0;

    (void)lim;
    if (argc != 2 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    cut = getenv("CUT") ? atoi(getenv("CUT")) : 0;
    seed = cut;
    src.size = lseek(fd, 0, SEEK_END);
    sb.disk = &disk;
    sb.bytes = src.size;
    sb.exclusive = true;
    sb.mount_options = "rw,inline_xattr,inline_data,inline_dentry";
    r = f2fs_probe(&sb);
    if (r) {
        printf("mount: %s\n", strerror(r & 0xFFFF));
        return 1;
    }
    while (fgets(line, sizeof(line), stdin)) {
        char *c = strtok(line, " \n"), *a = strtok(NULL, " \n"), *b = strtok(NULL, " \n"), *n = strtok(NULL, " \n");
        uint32_t ino, ino2;
        const char *name, *name2;
        f2fs_ns_inode made;

        if (!c)
            continue;
        if (!strcmp(c, "mkdir") || !strcmp(c, "create")) {
            r = parent(a, &ino, &name);
            bind_ops();
            if (!r)
                r = f2fs_ns_create(&ops, ino, (const uint8_t *)name, strlen(name), *c == 'm' ? S_IFDIR | 0755 : S_IFREG | 0644,
                                   *c == 'm' ? F2FS_NS_CREATE_DIRECTORY : 0, &made);
        } else if (!strcmp(c, "rm") || !strcmp(c, "rmdir")) {
            r = parent(a, &ino, &name);
            bind_ops();
            if (!r)
                r = f2fs_ns_unlink(&ops, ino, (const uint8_t *)name, strlen(name), c[2] == 'd');
            while (!r && f2fs_volume_of(&sb)->orphan_count)
                r = f2fs_ino_reclaim(&sb, f2fs_volume_of(&sb)->orphans[0]);
        } else if (!strcmp(c, "mv")) {
            r = parent(a, &ino, &name);
            if (!r)
                r = parent(b, &ino2, &name2);
            if (!r) {
                f2fs_ns_entry from, to = { 0 };
                int there;

                bind_ops();
                r = f2fs_ns_lookup(&ops, ino, (const uint8_t *)name, strlen(name), &from);
                bind_ops();
                there = f2fs_ns_lookup(&ops, ino2, (const uint8_t *)name2, strlen(name2), &to);
                bind_ops();
                if (!r)
                    r = there && there != ENOENT ? there : f2fs_ns_rename_expected_target(&ops, ino, (const uint8_t *)name, strlen(name),
                            from.ino, !there, to.ino, ino2, (const uint8_t *)name2, strlen(name2));
                while (!r && f2fs_volume_of(&sb)->orphan_count)
                    r = f2fs_ino_reclaim(&sb, f2fs_volume_of(&sb)->orphans[0]);
            }
        } else if (!strcmp(c, "truncate")) {
            r = find(a, &ino);
            bind_ops();
            if (!r)
                r = f2fs_ns_truncate(&ops, ino, strtoull(b, NULL, 0));
        } else if (!strcmp(c, "put")) {         /* put PATH FILE OFFSET: the content of FILE at OFFSET, in pieces of 1 MiB */
            FILE *f = fopen(b, "rb");
            static char buf[1 << 20];
            uint64_t at = n ? strtoull(n, NULL, 0) : 0;
            size_t got;

            r = f ? find(a, &ino) : ENOENT;
            while (!r && (got = fread(buf, 1, sizeof(buf), f))) {
                r = f2fs_ino_write(&sb, ino, at, buf, got);
                at += got;
            }
            if (f)
                fclose(f);
        } else
            r = EINVAL;
        printf("done\n");
        if (r) {
            printf("%s %s: %s\n", c, a, strerror(r));
            bad = 1;
        }
    }
    printf("reads %llu writes %llu flushes %llu\n", (unsigned long long)disk.reads, (unsigned long long)disk.writes, (unsigned long long)disk.flushes);
    f2fs_destroy(&sb);
    return bad;
}
