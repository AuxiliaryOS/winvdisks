/* SPDX-License-Identifier: GPL-2.0-or-later */
/* esw IMAGE: as fsw, for ext4. */
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include "e4/ext4.h"
int ext_close_cb(file *fo);
int ext_remove_cb(file *fo);
int ext_rename_cb(file *fo, file *folder, const char *name, file *target, unsigned flags);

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


static file root;

file *file_ref(file *f) { f->refcnt++; return f; }
static int closed;                      /* what the last close said */
/* A folder stays open as long as something in it. */
void file_unref(file *f)
{
    if (f == &root || --f->refcnt)
        return;
    closed = ext_close_cb(f);
    file_unref(f->parent);
    free(f);
}
file *file_new_child(file *parent, const char *name, file_type type)
{
    file *f = calloc(1, sizeof(*f));

    f->refcnt = 1;
    f->fs = parent->fs;
    f->parent = file_ref(parent);
    f->type = type;
    strcpy(f->name, name);
    return f;
}

static int done(file *f, int r) { closed = 0; if (f) file_unref(f); return r ? r : closed; }

/* Open path, or with name its folder. */
static int walk(const char *path, file **out, const char **name)
{
    file *at = &root;

    for (;;) {
        const char *end;
        char part[256];
        file *next;
        int r;

        while (*path == '/')
            path++;
        end = strchrnul(path, '/');
        if (name && !*end) {
            *name = path;
            break;
        }
        if (!*path)
            break;
        memcpy(part, path, end - path);
        part[end - path] = 0;
        r = ext_open_cb(at, &next, part, FILE_READ);
        done(at, 0);
        if (r)
            return r;
        at = next;
        path = end;
    }
    *out = at;
    return 0;
}

int main(int argc, char **argv)
{
    static const struct block_ops bops = { dfl };
    wvd_source src = { .read = rd, .write = wr, .flush = fl };
    gendisk disk = { .src = &src, .ops = &bops, .logical_block_size = 512, .name = "disk" };
    static fs_driver drv = { "ext4" };
    static filesystem fs = { .mount_options = "rw", .name = "ext4", .drv = &drv };
    char line[4096];
    int r, bad = 0;

    if (argc != 2 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    cut = getenv("CUT") ? atoi(getenv("CUT")) : 0;
    seed = cut + (getenv("SEED") ? atoi(getenv("SEED")) * 100003 : 0);
    src.size = lseek(fd, 0, SEEK_END);
    disk.capacity = src.size / 512;
    fs.source = &disk;
    root.refcnt = 1;
    root.fs = &fs;
    r = ext_super_mount(&fs, &root);
    if (r || ((ext_super *)fs.userdata)->read_only) {
        printf("mount: %s %s\n", strerror(r), r ? "" : ((ext_super *)fs.userdata)->read_only_reason);
        return 1;
    }
    while (fgets(line, sizeof(line), stdin)) {
        char *c = strtok(line, " \n"), *a = strtok(NULL, " \n"), *b = strtok(NULL, " \n"), *n = strtok(NULL, " \n");
        file *f = NULL, *g = NULL;
        const char *name;

        if (!c)
            continue;
        if (!strcmp(c, "mkdir") || !strcmp(c, "create")) {
            file_perm perm = { .mode = *c == 'm' ? 0755 : 0644, .owned = true };

            r = walk(a, &f, &name);
            if (!r)
                r = ext_create_cb(f, &g, name, FILE_CREATE | FILE_EXCL | FILE_WRITE | (*c == 'm' ? FILE_DIR : 0), &perm);
            r = done(g, r);
        } else if (!strcmp(c, "rm") || !strcmp(c, "rmdir")) {
            r = walk(a, &f, NULL);
            if (!r)
                r = ext_remove_cb(f);
        } else if (!strcmp(c, "mv")) {
            r = walk(a, &f, NULL);
            if (!r)
                r = walk(b, &g, &name);
            if (!r)
                r = ext_rename_cb(f, g, name, NULL, 0);
            r = done(g, r);
        } else if (!strcmp(c, "truncate")) {
            r = walk(a, &f, NULL);
            if (!r)
                r = ext_file_truncate(f, strtoull(b, NULL, 0));
        } else if (!strcmp(c, "put")) {
            FILE *h = fopen(b, "rb");
            static char buf[1 << 20];
            off_t at = n ? strtoull(n, NULL, 0) : 0;
            size_t got, wrote;

            r = h ? walk(a, &f, NULL) : ENOENT;
            while (!r && (got = fread(buf, 1, sizeof(buf), h)))
                r = ext_file_write(f, buf, got, &wrote, &at);
            if (h)
                fclose(h);
        } else
            r = EINVAL;
        r = done(f, r);
        printf("done\n");
        if (r) {
            printf("%s %s: %s\n", c, a, strerror(r));
            bad = 1;
        }
    }
    r = ext_super_umount(&fs);
    if (r)
        printf("umount: %s\n", strerror(r)), bad = 1;
    printf("reads %llu writes %llu flushes %llu\n", (unsigned long long)disk.reads, (unsigned long long)disk.writes, (unsigned long long)disk.flushes);
    return bad;
}
