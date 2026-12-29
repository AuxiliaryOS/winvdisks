/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * f2fs_t IMAGE [-f AT:LENGTH] [-x LIST] [-p INO]: the writer and the light reader on an image of an f2fs, for f2fs.sh.
 * Commands are read from the standard input, one a line, and every one says what came of it.
 *
 * -f: reads that touch these bytes fail.
 * -x: LIST has block numbers, one a line, of contents with a key of their own. The view of a partition of which the
 *     whole volume has a key, too, shows them as something that depends on where they are: reads of them are changed by
 *     their address, until something is written there. A copy made through the view is then not the copy it looks like.
 * -p: the inode is one that has to stay.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "wvd.h"
#include "wvd_fs.h"
#include "wvd_volume.h"

/* what core/ needs from its platform */
bool wvd_ignore_checksums;
void *wvd_alloc(size_t size) { return calloc(1, size); }
void wvd_free(void *p) { free(p); }
int wvd_on_large_stack(int (*fn)(void *arg), void *arg) { return fn(arg); }
void wvd_random(void *buf, size_t len) { memset(buf, 7, len); }

static int fd;
static uint64_t fail_at, fail_length, writes, keyed_count;
static uint64_t write_limit = UINT64_MAX;   /* writes fail from this one on */
static uint64_t flushes, flush_limit = UINT64_MAX;   /* and so do flushes */
static uint8_t *keyed;
static uint64_t pinned_ino;
static uint64_t count_at, count_length, counted;    /* reads that start in a part of the disk */

static void view(uint64_t at, uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint64_t block = (at + i) / 4096;

        if (block < keyed_count && keyed[block])
            b[i] ^= (uint8_t)(block * 167 + (at + i) % 4096 + 1);
    }
}

static int rd(wvd_source *s, uint64_t at, void *b, size_t n)
{
    (void)s;
    if (at >= count_at && at < count_at + count_length)
        counted++;
    if (fail_length && at < fail_at + fail_length && fail_at < at + n)
        return WVD_EIO;
    if (pread(fd, b, n, at) != (ssize_t)n)
        return WVD_EIO;
    view(at, b, n);
    return WVD_OK;
}

static int wr(wvd_source *s, uint64_t at, const void *b, size_t n)
{
    (void)s;
    if (writes >= write_limit)
        return WVD_EIO;
    writes++;
    for (uint64_t block = at / 4096; block < (at + n + 4095) / 4096; block++)
        if (block < keyed_count)
            keyed[block] = 0;
    return pwrite(fd, b, n, at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int fl(wvd_source *s)
{
    (void)s;
    if (flushes >= flush_limit) {
        printf("flush failed after %llu writes\n", (unsigned long long)writes);
        return WVD_EIO;
    }
    flushes++;
    return WVD_OK;
}
static bool pinned(void *ctx, uint64_t id) { (void)ctx; return id == pinned_ino; }

/* The newer of the two checkpoints that are whole: its version, and whether it lists orphans */
static void state(void)
{
    uint8_t sb[4096], head[4096], tail[4096];
    uint64_t version = 0;
    uint32_t cp, flags = 0;

    if (pread(fd, sb, 4096, 0) != 4096)
        return;
    memcpy(&cp, sb + 1024 + 76, 4);
    for (int k = 0; k < 2; k++) {
        uint64_t at = ((uint64_t)cp + k * 512) * 4096, v, w;
        uint32_t total;

        if (pread(fd, head, 4096, at) != 4096)
            continue;
        memcpy(&v, head, 8);
        memcpy(&total, head + 136, 4);
        if (total <= 2 || total > 512 || pread(fd, tail, 4096, at + (total - 1) * 4096ull) != 4096)
            continue;
        memcpy(&w, tail, 8);
        if (v == w && v >= version) {
            version = v;
            memcpy(&flags, head + 132, 4);
        }
    }
    printf("state cp=%llu orphans=%d\n", (unsigned long long)version, !!(flags & 2));
}

/* All that a file that is open gives, and where it says that it is */
static int dump(wvd_source *f, const char *to, bool places)
{
    static uint8_t buf[65536];
    FILE *out = fopen(to, "w");
    uint64_t at = 0;
    int r = out ? WVD_OK : WVD_EIO;

    while (!r && at < f->size) {
        uint64_t len = f->size - at, below_at = 0;
        wvd_source *below = NULL;

        if (places) {
            r = f->place(f, at, &len, &below, &below_at);
            if (!r)
                fprintf(out, "%llu %llu %llu\n", (unsigned long long)at, (unsigned long long)below_at, (unsigned long long)len);
            if (!len)
                break;
        } else {
            len = len < sizeof(buf) ? len : sizeof(buf);
            r = f->read(f, at, buf, len);
            if (!r && fwrite(buf, 1, len, out) != len)
                r = WVD_EIO;
        }
        at += len;
    }
    if (out && fclose(out))
        r = WVD_EIO;
    return r;
}

int main(int argc, char **argv)
{
    wvd_source dev = { .read = rd, .write = wr, .flush = fl };
    wvd_volume_options opts = { pinned, NULL };
    wvd_volume *v = NULL;
    wvd_source *reader = NULL, *writer = NULL;
    void *files = NULL;         /* those that are open on the partition */
    char line[4096];
    int bad = 0;

    if (argc < 2 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    dev.size = lseek(fd, 0, SEEK_END);
    dev.shared = &files;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-f")) {
            unsigned long long at, length;

            if (sscanf(argv[i + 1], "%llu:%llu", &at, &length) != 2)
                return 2;
            fail_at = at;
            fail_length = length;
        } else if (!strcmp(argv[i], "-x")) {
            FILE *f = fopen(argv[i + 1], "r");
            unsigned long long block;

            if (!f)
                return 2;
            keyed_count = dev.size / 4096;
            keyed = calloc(keyed_count, 1);
            while (fscanf(f, "%llu", &block) == 1)
                if (block < keyed_count)
                    keyed[block] = 1;
            fclose(f);
        } else if (!strcmp(argv[i], "-r")) {
            unsigned long long at, length;

            if (sscanf(argv[i + 1], "%llu:%llu", &at, &length) != 2)
                return 2;
            count_at = at;
            count_length = length;
        } else if (!strcmp(argv[i], "-p")) {
            pinned_ino = strtoull(argv[i + 1], NULL, 0);
        } else {
            return 2;
        }
    }
    while (fgets(line, sizeof(line), stdin)) {
        char *c = strtok(line, " \n"), *a = strtok(NULL, " \n"), *b = strtok(NULL, " \n");
        int r = WVD_EINVAL;

        if (!c)
            continue;
        if (!strcmp(c, "open")) {
            r = wvd_volume_open(&dev, "f2fs", &opts, &v);
        } else if (!strcmp(c, "fopen")) {       /* as an image is opened, to write */
            wvd_source *file = NULL;

            r = wvd_fs_open_file(&dev, "f2fs", a, true, &file);
            if (!r)
                file->close(file);
        } else if (!strcmp(c, "flushes")) {    /* so far */
            printf("flushes %llu\n", (unsigned long long)flushes);
            r = WVD_OK;
        } else if (!strcmp(c, "flushfail")) {  /* that many more flushes, then they fail */
            flush_limit = flushes + strtoull(a, NULL, 0);
            r = WVD_OK;
        } else if (!strcmp(c, "fail")) {       /* that many more writes, then the disk fails */
            write_limit = writes + strtoull(a, NULL, 0);
            r = WVD_OK;
        } else if (!strcmp(c, "heal")) {
            write_limit = UINT64_MAX;
            r = WVD_OK;
        } else if (reader && !strcmp(c, "rdump")) {
            r = dump(reader, a, false);
        } else if (reader && !strcmp(c, "rplace")) {
            r = dump(reader, a, true);
        } else if (!strcmp(c, "state")) {
            state();
            r = WVD_OK;
        } else if (!strcmp(c, "peak")) {        /* the most memory that this process has had resident */
            FILE *f = fopen("/proc/self/status", "r");
            char line[128];

            while (f && fgets(line, sizeof(line), f))
                if (!strncmp(line, "VmHWM:", 6))
                    fputs(line, stdout);
            if (f)
                fclose(f);
            r = WVD_OK;
        } else if (v && !strcmp(c, "fill")) {   /* path offset length */
            char *more = strtok(NULL, " \n");

            r = wvd_volume_fill(v, a, strtoull(b, NULL, 0), more ? strtoull(more, NULL, 0) : 0);
        } else if (v && !strcmp(c, "mv")) {
            r = wvd_volume_rename(v, a, b);
        } else if (!writer && !strcmp(c, "wopen")) {    /* one that stays open to write */
            r = wvd_fs_open_file(&dev, "f2fs", a, true, &writer);
        } else if (writer && !strcmp(c, "wgrow")) {
            r = writer->resize(writer, strtoull(a, NULL, 0));
        } else if (!strcmp(c, "fcreate")) {    /* a new image, made under another name first */
            r = wvd_fs_create_image(&dev, "f2fs", a, "raw", strtoull(b, NULL, 0), 512);
        } else if (!strcmp(c, "frm")) {        /* a file is removed, with others open on the partition */
            r = wvd_fs_remove_file(&dev, "f2fs", a);
        } else if (!strcmp(c, "fgrow")) {      /* an image that is open to write gets longer */
            wvd_source *file = NULL;

            r = wvd_fs_open_file(&dev, "f2fs", a, true, &file);
            if (!r) {
                r = file->resize(file, strtoull(b, NULL, 0));
                file->close(file);
            }
        } else if (!reader && !strcmp(c, "ropen")) {    /* one that stays open to read */
            r = wvd_fs_open_file(&dev, "f2fs", a, false, &reader);
        } else if (v && !strcmp(c, "create")) {
            r = wvd_volume_create(v, a, false);
        } else if (v && !strcmp(c, "mkdir")) {
            r = wvd_volume_create(v, a, true);
        } else if (v && !strcmp(c, "grow")) {
            r = wvd_volume_grow(v, a, strtoull(b, NULL, 0));
        } else if (v && !strcmp(c, "shrink")) {
            r = wvd_volume_shrink(v, a, strtoull(b, NULL, 0));
        } else if (v && !strcmp(c, "rm")) {
            r = wvd_volume_remove(v, a);
        }
        printf("%s %s: %d\n", c, a ? a : "", r);
        bad |= r != WVD_OK;
    }
    if (writer)
        writer->close(writer);
    if (reader)
        reader->close(reader);
    if (v)
        (void)wvd_volume_close(v);
    if (count_length)
        printf("counted %llu\n", (unsigned long long)counted);
    printf("writes %llu\n", (unsigned long long)writes);
    free(keyed);
    return bad;
}
