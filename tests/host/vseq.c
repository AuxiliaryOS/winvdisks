/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vseq IMAGE [-c] [MIB]: a dynamic VHDX that is written from the front to the end, with a write elsewhere now and then,
 * so that blocks get their places several at once. -c first makes the image (2 MiB blocks as we make them), else IMAGE is
 * one that is there, say from qemu-img. The power is cut after each write to the file in turn: writes that no flush has
 * passed are dropped or kept by chance. Then the image is opened again: what was flushed has to be there, what was not
 * may be there or read as zeros, and no byte may be anything else; and after writing it all again it reads back.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "wvd.h"
#include "wvd_fs.h"

#define PIECE (1u << 20)

/* what core/ asks of its platform */
bool wvd_ignore_checksums;
void *wvd_alloc(size_t size) { return calloc(1, size); }
void wvd_free(void *p) { free(p); }
int wvd_on_large_stack(int (*fn)(void *arg), void *arg) { return fn(arg); }

void wvd_random(void *buf, size_t len)
{
    static uint64_t x = 0x9E3779B97F4A7C15u;

    for (uint8_t *p = buf; len--; p++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        *p = (uint8_t)(x >> 32);
    }
}

typedef struct pending { uint64_t at; size_t length; uint8_t *old; } pending;

static int fd;
static uint64_t writes, limit, flushes;
static pending *list;
static size_t count, room;

static void forget(void)
{
    while (count)
        free(list[--count].old);
}

static int rd(wvd_source *s, uint64_t at, void *b, size_t n)
{
    (void)s;
    return pread(fd, b, n, at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int wr(wvd_source *s, uint64_t at, const void *b, size_t n)
{
    (void)s;
    if (writes >= limit)
        return WVD_EIO;
    writes++;
    if (count == room) {
        room = room * 2 + 64;
        list = realloc(list, room * sizeof(*list));
    }
    list[count] = (pending){ at, n, malloc(n) };
    if (!list || !list[count].old || pread(fd, list[count].old, n, at) != (ssize_t)n)
        exit(2);
    count++;
    return pwrite(fd, b, n, at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int fl(wvd_source *s)
{
    (void)s;
    if (writes >= limit)
        return WVD_EIO;
    flushes++;
    forget();
    return WVD_OK;
}

static int resize(wvd_source *s, uint64_t size)
{
    if (writes >= limit || ftruncate(fd, size))
        return WVD_EIO;
    s->size = size;
    return WVD_OK;
}

/* Some of what no flush has passed never reached the disk; never an older write on top of a newer one that stays. */
static void drop(unsigned seed)
{
    uint8_t *kept = calloc(1, count + 1);

    srand(seed);
    for (size_t i = count; i--;) {
        bool covered = false;

        for (size_t j = i + 1; !covered && j < count; j++)
            covered = kept[j] && list[j].at < list[i].at + list[i].length && list[i].at < list[j].at + list[j].length;
        if (covered || rand() % 2)
            kept[i] = 1;
        else if (pwrite(fd, list[i].old, list[i].length, list[i].at) != (ssize_t)list[i].length)
            exit(2);
    }
    free(kept);
    forget();
}

/* the pieces in the order they are written: from the front, and every seventh time one far behind */
static uint32_t piece_of(uint32_t n, uint32_t pieces)
{
    return n % 7 == 6 ? pieces + n / 7 * 5 : n - n / 7;
}

static int open_image(wvd_source *src, wvd_image **img)
{
    wvd_options o = { 0 };

    o.writable = true;
    return wvd_open(src, &o, img);
}

/* Blocks that have a place and hold nothing but zeros: space that was given ahead and not used. */
static uint32_t empty_blocks(wvd_image *img)
{
    wvd_info info;
    uint32_t found = 0;

    wvd_get_info(img, &info);
    uint8_t *b = malloc(info.block_size);

    for (uint64_t at = 0; b && at < info.size; at += info.block_size) {
        wvd_extent e;
        uint32_t i = 0;

        if (wvd_map(img, at, info.block_size, &e) || e.type != WVD_EXT_DATA || wvd_read(img, at, b, info.block_size))
            continue;
        while (i < info.block_size && !b[i])
            i++;
        found += i == info.block_size;
    }
    free(b);
    return found;
}

#define MUST(x) do { int r_ = (x); if (r_) { fprintf(stderr, "cut %llu, line %d: %s\n", (unsigned long long)cut, __LINE__, \
                                                   wvd_strerror(r_)); exit(1); } } while (0)

/* What the image is in: the whole of dev, or with VSEQ_FS=/path that file of the file system on it. */
static int open_top(wvd_source *dev, wvd_source **top)
{
    const char *path = getenv("VSEQ_FS");

    *top = dev;
    return path ? wvd_fs_open_file(dev, NULL, path, true, top) : WVD_OK;
}

static void close_top(wvd_source *dev, wvd_source *top)
{
    if (top && top != dev)
        top->close(top);
}

int main(int argc, char **argv)
{
    wvd_source src = { .read = rd, .write = wr, .flush = fl, .resize = resize, .shrink = resize };
    wvd_source *top = NULL;
    void *files = NULL;                     /* those that are open on the partition */
    static uint8_t piece[PIECE], got[PIECE];
    uint64_t cut = 0;
    struct stat st;
    bool make = argc > 2 && !strcmp(argv[2], "-c");
    const uint32_t pieces = argc > 2 + make ? (uint32_t)atoi(argv[2 + make]) : 96;
    const uint32_t total = pieces + pieces / 6, far = pieces + pieces;

    if (argc < 2 || (fd = open(argv[1], O_RDWR | (make ? O_CREAT : 0), 0600)) < 0 || fstat(fd, &st))
        return 2;
    src.size = st.st_size;
    src.shared = (void *)&files;
    if (getenv("VSEQ_FS")) {                /* a partition does not change its size */
        src.resize = NULL;
        src.shrink = NULL;
    }
    limit = UINT64_MAX;
    if (make)
        MUST(wvd_create(&src, "vhdx", (uint64_t)far << 20, 512));
    fl(&src);
    const uint64_t length = src.size;
    uint8_t *start = malloc(length);

    if (!start || pread(fd, start, length, 0) != (ssize_t)length)
        return 2;
    for (cut = 0;; cut++) {
        wvd_image *img = NULL;
        uint32_t written = 0, flushed = 0;
        int r;

        if (ftruncate(fd, 0) || pwrite(fd, start, length, 0) != (ssize_t)length)
            return 2;
        src.size = length;
        writes = 0;
        limit = cut;
        r = open_top(&src, &top);
        if (!r)
            r = open_image(top, &img);
        for (; !r && written < total;) {
            memset(piece, (int)(piece_of(written, pieces) % 251 + 1), PIECE);
            r = wvd_write(img, (uint64_t)piece_of(written, pieces) << 20, piece, PIECE);
            if (!r)
                written++;
            if (!r && written % 4 == 0) {
                r = wvd_flush(img);
                if (!r)
                    flushed = written;
            }
        }
        if (!r)
            r = wvd_flush(img);
        const bool whole = !r;

        if (whole)
            flushed = written;
        /* a clean end either way: the driver settles before it closes, a tool may only close */
        if (img && whole && getenv("VSEQ_SETTLE")) {
            limit = UINT64_MAX;                     /* this one is not cut */
            MUST(wvd_settle(img));
        }
        if (img)
            wvd_close(img);
        const uint64_t ended = whole ? top->size : 0;

        close_top(&src, top);
        drop((unsigned)cut * 2654435761u);
        limit = UINT64_MAX;
        MUST(open_top(&src, &top));
        MUST(open_image(top, &img));
        const uint32_t empty = empty_blocks(img);

        if (empty) {
            fprintf(stderr, "cut %llu: %u blocks have places and hold nothing after the image is opened again%s\n",
                    (unsigned long long)cut, empty, whole ? " (ended well)" : "");
            return 1;
        }
        if (whole)
            printf("ended well: the file has %llu MiB\n", (unsigned long long)(ended >> 20));
        for (uint32_t n = 0; n < total; n++) {
            const uint32_t p = piece_of(n, pieces);

            MUST(wvd_read(img, (uint64_t)p << 20, got, PIECE));
            for (uint32_t at = 0; at < PIECE; at += 512) {
                const uint8_t want = (uint8_t)(p % 251 + 1), is = got[at];
                /* the one that the cut stopped, and those behind the last flush, may be there or not */
                const bool may_miss = n >= flushed;

                if (memcmp(got + at, got + at + 1, 511) || (is != want && !(may_miss && !is)) || (n > written && is)) {
                    fprintf(stderr, "cut %llu: piece %u (number %u, %u flushed, %u written) holds %u at %u\n",
                            (unsigned long long)cut, p, n, flushed, written, is, at);
                    return 1;
                }
            }
        }
        for (uint32_t n = 0; n < total; n++) {
            memset(piece, (int)(piece_of(n, pieces) % 251 + 1), PIECE);
            MUST(wvd_write(img, (uint64_t)piece_of(n, pieces) << 20, piece, PIECE));
        }
        MUST(wvd_flush(img));
        for (uint32_t n = 0; n < total; n++) {
            memset(piece, (int)(piece_of(n, pieces) % 251 + 1), PIECE);
            MUST(wvd_read(img, (uint64_t)piece_of(n, pieces) << 20, got, PIECE));
            if (memcmp(piece, got, PIECE)) {
                fprintf(stderr, "cut %llu: piece %u differs after writing all again\n", (unsigned long long)cut, piece_of(n, pieces));
                return 1;
            }
        }
        wvd_close(img);
        close_top(&src, top);
        forget();
        /* the file system as it is now, judged by its own checker */
        if (getenv("VSEQ_FSCK") && system(getenv("VSEQ_FSCK"))) {
            fprintf(stderr, "cut %llu: the file system check fails\n", (unsigned long long)cut);
            return 1;
        }
        if (whole)
            break;
    }
    free(start);
    free(list);
    printf("ok %llu cuts, the image ends with %llu MiB\n", (unsigned long long)cut, (unsigned long long)(src.size >> 20));
    return 0;
}
