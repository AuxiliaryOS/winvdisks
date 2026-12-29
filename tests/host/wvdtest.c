/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the image formats and file systems.
 *
 *   wvdtest [-f format] info  image
 *   wvdtest [-f format] check image reference      content against a file from make_fixtures.py
 *   wvdtest [-f format] fail  image error          opening or reading must fail with that text
 *   wvdtest [-f format] fuzz  image rounds seed    damaged copies must not crash, hang or leak
 *   wvdtest [-f format] oom   image                every allocation fails once
 *   wvdtest [-f format] write image raw rounds seed   random writes into image; raw: what it must hold now
 *   wvdtest [-f format] crash image out rounds seed   the same with power cuts; out: the last state left by one
 *   wvdtest [-f format] writefixed image raw rounds seed   write, with a file that cannot grow
 *   wvdtest [-f format] rofail image error         opening for writing must fail with that text
 *   wvdtest fs      partition path raw             a file on a file system against its content
 *   wvdtest fsfail  partition path error
 *   wvdtest fsrofail partition path error         the same when opened for writing
 *   wvdtest fswrite partition path raw seed        change the file in place; raw: what it must hold now
 *   wvdtest fsfuzz  partition path rounds seed
 *   wvdtest fsoom   partition path
 *   wvdtest fsbreak partition path size step judge cut the file off, and every step-th access to the disk fails once
 *   wvdtest [-f format] create image size sector   a new image in a new file
 *   wvdtest [-f format] fscreate partition path size sector      ... on a file system
 *   wvdtest fsremove partition path
 *   wvdtest [-f format] fsfull partition path     write to an image until the file system is full; what was written is there
 *   wvdtest [-f format] late image size sector      what is discarded while the image gets smaller counts, too
 *   wvdtest edge   empty/tail/room/parent image    a case that chance does not find, with a new image; its path has a slash
 *   wvdtest child image parent-from-there         a new differencing vhdx
 *   wvdtest save image raw                         all of its content
 *   wvdtest fschild partition path parent-from-there
 *   wvdtest [-f format] fscrash partition path out rounds seed judge   as crash, for an image on a file system, which grows
 *                                                  there; judge: a command that checks the partition
 *   FAIL=1: with crash and fscrash, an access to the disk fails once in each round, and the image is used on
 */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#include <io.h>
#define truncate64(f, n) _chsize_s(_fileno(f), (int64_t)(n))
#else
#define _FILE_OFFSET_BITS 64
#define fseek64 fseeko
#define ftell64 ftello
#include <unistd.h>
#define truncate64(f, n) ftruncate(fileno(f), (off_t)(n))
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "../../core/wvd_int.h"
#include "../../core/wvd_fs.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define REF_CHUNK 65536u

/* ---- allocator with leak count, failure injection and, on Windows, an unmapped page behind each block ---- */

bool wvd_ignore_checksums;
static long live, allocs, fail_at = -1;

#ifdef _WIN32
#define PAGE 4096u

static void *guarded_alloc(size_t size)
{
    size_t need = (size + 15) & ~(size_t)15, pages = (need + PAGE - 1) & ~(size_t)(PAGE - 1);
    uint8_t *base = VirtualAlloc(NULL, pages + PAGE, MEM_RESERVE, PAGE_NOACCESS);

    return base && VirtualAlloc(base, pages, MEM_COMMIT, PAGE_READWRITE) ? base + pages - need : NULL;
}

static void guarded_free(void *p)
{
    MEMORY_BASIC_INFORMATION info;

    CHECK(VirtualQuery(p, &info, sizeof(info)) && VirtualFree(info.AllocationBase, 0, MEM_RELEASE));
}
#else
#define guarded_alloc(size) calloc(1, size)
#define guarded_free free
#endif

void *wvd_alloc(size_t size)
{
    void *p;

    CHECK(size && size <= (256u << 20));
    if (allocs++ == fail_at)
        return NULL;
    p = guarded_alloc(size);
    CHECK(p);
    live++;
    return p;
}

int wvd_on_large_stack(int (*fn)(void *arg), void *arg) { return fn(arg); }

void wvd_random(void *buf, size_t len)
{
    static uint64_t x = 0x9E3779B97F4A7C15u;    /* never the same twice: a repeated GUID would bring an old log back */

    while (len--) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        *(uint8_t *)buf = (uint8_t)(x >> 32), buf = (uint8_t *)buf + 1;
    }
}

void wvd_free(void *p)
{
    if (!p)
        return;
    live--;
    guarded_free(p);
}

/* ---- sources ---- */

static const char *arg_format;
static bool arg_writable, arg_fixed;     /* fixed: the file cannot grow */

typedef struct file_src { wvd_source s; FILE *f; char dir[1024]; } file_src;

static int file_read_cb(wvd_source *s, uint64_t offset, void *buf, size_t len)
{
    file_src *fs = s->ctx;

    CHECK(len && offset <= s->size && len <= s->size - offset);
    if (fseek64(fs->f, (int64_t)offset, SEEK_SET) || fread(buf, 1, len, fs->f) != len)
        return WVD_EIO;
    return WVD_OK;
}

/* The worst that may happen to discarded bytes */
static int file_discard_cb(wvd_source *s, uint64_t offset, uint64_t len)
{
    static uint8_t junk[65536];

    CHECK(len && offset <= s->size && len <= s->size - offset);
    memset(junk, 0xDD, sizeof(junk));
    while (len) {
        size_t n = (size_t)WVD_MIN(len, (uint64_t)sizeof(junk));
        int r = s->write(s, offset, junk, n);

        if (r)
            return r;
        offset += n;
        len -= n;
    }
    return WVD_OK;
}

static int file_write_cb(wvd_source *s, uint64_t offset, const void *buf, size_t len)
{
    file_src *fs = s->ctx;

    CHECK(len && offset <= s->size && len <= s->size - offset);
    return fseek64(fs->f, (int64_t)offset, SEEK_SET) || fwrite(buf, 1, len, fs->f) != len ? WVD_EIO : WVD_OK;
}

static int file_flush_cb(wvd_source *s)
{
    return fflush(((file_src *)s->ctx)->f) ? WVD_EIO : WVD_OK;
}

static int file_resize_cb(wvd_source *s, uint64_t size)
{
    file_src *fs = s->ctx;

    CHECK(size > s->size);
    if (fflush(fs->f) || truncate64(fs->f, size))
        return WVD_EIO;
    s->size = size;
    return WVD_OK;
}

static int file_shrink_cb(wvd_source *s, uint64_t size)
{
    file_src *fs = s->ctx;

    CHECK(size <= s->size);
    if (fflush(fs->f) || truncate64(fs->f, size))
        return WVD_EIO;
    s->size = size;
    return WVD_OK;
}

static void file_close(wvd_source *s)
{
    file_src *fs = s->ctx;

    fclose(fs->f);
    free(fs);
}

static wvd_source *file_open(const char *path)
{
    file_src *fs = calloc(1, sizeof(*fs));
    const char *slash = path;

    CHECK(fs && strlen(path) < sizeof(fs->dir));
    fs->f = fopen(path, arg_writable ? "r+b" : "rb");
    if (!fs->f) {
        free(fs);
        return NULL;
    }
    if (arg_writable) {
        fs->s.write = file_write_cb;
        fs->s.discard = file_discard_cb;
        fs->s.flush = file_flush_cb;
        fs->s.resize = arg_fixed ? NULL : file_resize_cb;
        fs->s.shrink = arg_fixed ? NULL : file_shrink_cb;
    }
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            slash = p + 1;
    memcpy(fs->dir, path, (size_t)(slash - path));
    CHECK(!fseek64(fs->f, 0, SEEK_END));
    fs->s.size = (uint64_t)ftell64(fs->f);
    fs->s.read = file_read_cb;
    fs->s.close = file_close;
    fs->s.ctx = fs;
    return &fs->s;
}

/* The image is on a file system in this partition; the parent is, too, and stays open there with it. */
static wvd_source *inside_dev;
static const char *inside_path;

static int open_inside(wvd_source *child, const char *path, wvd_source **out)
{
    char full[2100];
    const char *from = wvd_fs_path(child) ? wvd_fs_path(child) : inside_path;
    size_t dir = (size_t)(strrchr(from, '/') - from);
    int r;

    for (;; path += 3) {
        while (!strncmp(path, "./", 2))
            path += 2;
        if (strncmp(path, "../", 3))
            break;
        while (dir && from[--dir] != '/')
            ;
    }
    snprintf(full, sizeof(full), "%.*s/%s", (int)dir, from, path);
    r = wvd_fs_open_file(inside_dev, NULL, full, false, out);
    if (r)
        fprintf(stderr, "parent %s: %s\n", full, wvd_strerror(r));
    return r;
}

static int open_parent(void *ctx, wvd_source *child, const char *path, wvd_source **out)
{
    const char *dir = ctx ? ctx : ((file_src *)child->ctx)->dir;
    char full[2100];

    if (inside_dev)
        return open_inside(child, path, out);
    if (strlen(path) > 1024)
        return WVD_ENOPARENT;
    snprintf(full, sizeof(full), "%s%s", dir, path);
    *out = file_open(full);
    return *out ? WVD_OK : WVD_ENOPARENT;
}

typedef struct mem_src { wvd_source s; uint8_t *data; uint8_t *seen; } mem_src;    /* seen: marks blocks of 4 KiB */

static int mem_read(wvd_source *s, uint64_t offset, void *buf, size_t len)
{
    mem_src *m = s->ctx;

    CHECK(len && offset <= s->size && len <= s->size - offset);
    memcpy(buf, m->data + offset, len);
    for (uint64_t b = offset / 4096; m->seen && b <= (offset + len - 1) / 4096; b++)
        m->seen[b] = 1;
    return WVD_OK;
}

static uint64_t rng_state;

static uint64_t rng(void)
{
    uint64_t z = (rng_state += 0x9E3779B97F4A7C15ull);

    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* ---- reference: 64 KiB pieces that are not all zeros ---- */

typedef struct ref { uint64_t size, count, *offset; uint8_t *data; } ref;

static ref ref_load(const char *path)
{
    ref r = { 0 };
    uint8_t h[24];
    FILE *f = fopen(path, "rb");

    CHECK(f && fread(h, 1, 24, f) == 24);
    if (memcmp(h, "WVDREF1", 8)) {      /* the plain content */
        CHECK(!fseek64(f, 0, SEEK_END));
        r.size = (uint64_t)ftell64(f);
        r.count = (r.size + REF_CHUNK - 1) / REF_CHUNK;
        r.offset = malloc((size_t)r.count * 8 + 8);
        r.data = calloc((size_t)r.count + 1, REF_CHUNK);
        CHECK(r.offset && r.data && !fseek64(f, 0, SEEK_SET) && fread(r.data, 1, (size_t)r.size, f) == r.size);
        for (uint64_t i = 0; i < r.count; i++)
            r.offset[i] = i * REF_CHUNK;
        fclose(f);
        return r;
    }
    r.size = rd_le64(h + 8);
    r.count = rd_le64(h + 16);
    r.offset = malloc((size_t)r.count * 8 + 8);
    r.data = malloc((size_t)r.count * REF_CHUNK + 1);
    CHECK(r.offset && r.data);
    for (uint64_t i = 0; i < r.count; i++) {
        CHECK(fread(h, 1, 8, f) == 8);
        r.offset[i] = rd_le64(h);
        CHECK(fread(r.data + i * REF_CHUNK, 1, REF_CHUNK, f) == REF_CHUNK);
    }
    fclose(f);
    return r;
}

static void ref_check(const ref *r, uint64_t offset, const uint8_t *buf, size_t len)
{
    static const uint8_t zero[REF_CHUNK] = { 0 };

    while (len) {
        uint64_t chunk = offset & ~(uint64_t)(REF_CHUNK - 1);
        size_t in = (size_t)(offset - chunk), n = WVD_MIN(len, REF_CHUNK - in);
        const uint8_t *want = zero;
        uint64_t lo = 0, hi = r->count;

        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;

            if (r->offset[mid] < chunk)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < r->count && r->offset[lo] == chunk)
            want = r->data + lo * REF_CHUNK + in;
        if (memcmp(buf, want, n)) {
            size_t i = 0;

            while (buf[i] == want[i])
                i++;
            fprintf(stderr, "content differs at %llu\n", (unsigned long long)(offset + i));
            exit(1);
        }
        buf += n;
        offset += n;
        len -= n;
    }
}

/* ---- commands ---- */

static int open_image(wvd_source *src, void *ctx, wvd_image **img)
{
    wvd_options o = { 0 };

    o.format = arg_format;
    o.writable = arg_writable;
    o.open_parent = open_parent;
    o.ctx = ctx;
    return wvd_open(src, &o, img);
}

static void must(int r)
{
    if (r) {
        fprintf(stderr, "failed: %s\n", wvd_strerror(r));
        exit(1);
    }
}

static void check(wvd_image *img, const char *ref_path)
{
    enum { BUF = 3 << 20 };
    ref r = ref_load(ref_path);
    uint8_t *buf = malloc(BUF);
    wvd_info info;

    wvd_get_info(img, &info);
    CHECK(buf);
    if (info.size != r.size) {
        fprintf(stderr, "size %llu, should be %llu\n", (unsigned long long)info.size, (unsigned long long)r.size);
        exit(1);
    }
    for (uint64_t at = 0; at < info.size; at += BUF) {
        size_t n = (size_t)WVD_MIN((uint64_t)BUF, info.size - at);

        memset(buf, 0xA5, n);
        must(wvd_read(img, at, buf, n));
        ref_check(&r, at, buf, n);
    }
    /* Small and unaligned reads, half of them close to data. */
    rng_state = 1;
    for (int i = 0; i < 20000; i++) {
        uint64_t at = rng() % info.size;
        size_t n = 1 + (size_t)(rng() % (i % 16 ? 9000 : 300000));

        if (r.count && (i & 1)) {
            uint64_t base = r.offset[rng() % r.count] + rng() % (2 * REF_CHUNK);

            at = base >= REF_CHUNK ? base - REF_CHUNK : 0;
            at = WVD_MIN(at, info.size - 1);
        }
        n = (size_t)WVD_MIN((uint64_t)n, info.size - at);
        memset(buf, 0xA5, n);
        must(wvd_read(img, at, buf, n));
        ref_check(&r, at, buf, n);
    }
    CHECK(wvd_read(img, info.size, buf, 1) == WVD_EINVAL);
    CHECK(wvd_read(img, info.size - 1, buf, 2) == WVD_EINVAL);
    CHECK(wvd_read(img, info.size, buf, 0) == WVD_OK);
    free(buf);
    free(r.offset);
    free(r.data);
}

/* Read a sample of the image, ignoring errors. */
static int sample(wvd_image *img)
{
    static uint8_t buf[200000];
    wvd_info info;
    int err = 0;

    wvd_get_info(img, &info);
    for (int i = 0; i < 40; i++) {
        uint64_t at = i < 20 ? (uint64_t)i * 65536 : rng() % info.size;
        int r;

        if (at >= info.size)
            continue;
        r = wvd_read(img, at, buf, (size_t)WVD_MIN((uint64_t)sizeof(buf), info.size - at));
        err = err ? err : r;
    }
    return err;
}

static void fuzz(const char *path, long rounds)
{
    file_src *fs = (file_src *)file_open(path);
    mem_src m = { 0 };
    uint8_t *good;
    long opened = 0;

    CHECK(fs && fs->s.size < (512u << 20));
    good = malloc((size_t)fs->s.size);
    m.data = malloc((size_t)fs->s.size);
    CHECK(good && m.data);
    CHECK(!file_read_cb(&fs->s, 0, good, (size_t)fs->s.size));
    memcpy(m.data, good, (size_t)fs->s.size);
    wvd_ignore_checksums = true;
    m.s.read = mem_read;
    m.s.ctx = &m;
    for (long i = 0; i < rounds; i++) {
        struct { uint64_t at; } hit[16];
        unsigned hits = 1 + (unsigned)(rng() % 16);
        wvd_image *img = NULL;
        uint64_t size = fs->s.size;

        for (unsigned k = 0; k < hits; k++) {
            /* Metadata sits near the start; the VHD footer at the end. */
            uint64_t span = rng() % 4 ? WVD_MIN(size, 1ull << (6 + rng() % 7)) : size;
            uint64_t at = rng() % span;

            /* VHDX: headers, region tables, log, BAT, metadata table and items */
            if (rng() % 2 && !memcmp(good, "vhdxfile", 8)) {
                static const uint32_t part[] = { 0x10000, 0x20000, 0x30000, 0x40000, 0x100000, 0x200000,
                                                 0x300000, 0x310000 };

                at = (part[rng() % WVD_ARRAY_SIZE(part)] + rng() % span) % size;
            }

            if (rng() % 8 == 0)
                at = size - 1 - at;
            hit[k].at = at & ~7ull;
            for (unsigned b = 0; b < 8 && hit[k].at + b < size; b++) {
                if (rng() % 3 == 0) {
                    static const uint8_t v[] = { 0, 1, 0x7f, 0x80, 0xff };
                    uint64_t x = rng();

                    m.data[hit[k].at + b] = x & 8 ? v[x % 5] : (uint8_t)(x >> 8);
                }
            }
        }
        m.s.size = rng() % 8 ? size : 1 + rng() % size;
        if (!open_image(&m.s, fs->dir, &img)) {
            opened++;
            sample(img);
            wvd_close(img);
        }
        CHECK(live == 0);
        for (unsigned k = 0; k < hits; k++)
            for (unsigned b = 0; b < 8 && hit[k].at + b < size; b++)
                m.data[hit[k].at + b] = good[hit[k].at + b];
    }
    printf("%ld of %ld damaged copies opened\n", opened, rounds);
    file_close(&fs->s);
    free(good);
    free(m.data);
}

static void oom(const char *path)
{
    long total;

    for (fail_at = 0;; fail_at++) {
        wvd_source *src = file_open(path);
        wvd_image *img = NULL;
        int r;

        CHECK(src);
        allocs = 0;
        rng_state = 7;
        r = open_image(src, NULL, &img);
        if (!r) {
            r = sample(img);
            /* A failed read must not spoil the next one. */
            if (allocs > fail_at)
                must(sample(img));
            wvd_close(img);
        }
        total = allocs;
        file_close(src);
        CHECK(live == 0);
        if (total <= fail_at) {
            CHECK(!r);
            break;
        }
        CHECK(r == WVD_ENOMEM);
        if (fail_at > 60)       /* what follows are the same decompressions again */
            break;
    }
    printf("%ld failures survived\n", fail_at);
}

/* ---- writing ---- */

/* The content of sector number s after write number g. */
static void pattern(uint8_t *p, uint64_t s, uint64_t g)
{
    for (int i = 0; i < 512; i += 16) {
        wr_le64(p + i, s ^ 0x5EC70A5EC70A5EC7ull);
        wr_le64(p + i + 8, g * 0x9E3779B97F4A7C15ull);
    }
}

static void random_range(uint64_t size, uint32_t sector, uint64_t *at, size_t *len, size_t max)
{
    static uint64_t last;
    uint64_t sectors = size / sector, n = 1 + rng() % (rng() % 4 ? 16 : max / sector);

    /* Go on where the last one ended, stay close, or jump. */
    *at = rng() % 3 == 0 ? last % sectors : rng() % (rng() % 2 ? sectors : WVD_MIN(sectors, 4096));
    n = WVD_MIN(n, sectors - *at);
    last = *at + n;
    *at *= sector;
    *len = (size_t)n * sector;
}

static uint8_t *read_all(wvd_image *img, uint64_t size)
{
    uint8_t *p = malloc((size_t)size);

    CHECK(p && size < (1u << 30));
    must(wvd_read(img, 0, p, (size_t)size));
    return p;
}

static void save(const char *path, const uint8_t *data, uint64_t size)
{
    FILE *f = fopen(path, "wb");

    CHECK(f && fwrite(data, 1, (size_t)size, f) == size && !fclose(f));
}

/* wvd_write, or the same as the driver does it where data can be written in place: past the image, at the source */
static uint64_t in_place, through_image;
static int write_somehow(wvd_image *img, uint64_t offset, const void *buf, size_t len, unsigned dice)
{
    const uint8_t *p = buf;

    while (dice & 1 && len && !getenv("NO_IN_PLACE")) {
        wvd_extent e;
        int r = wvd_map_write(img, offset, len, &e);

        if (r)
            return r;
        if (e.type != WVD_EXT_DATA)
            break;
        r = e.source->write(e.source, e.offset, p, (size_t)e.length);
        if (r)
            return r;
        in_place++;
        p += e.length;
        offset += e.length;
        len -= (size_t)e.length;
    }
    through_image += len != 0;
    return len ? wvd_write(img, offset, p, len) : WVD_OK;
}

static unsigned long failures;
static uint64_t compactions;
/* Pieces of the work, as long as there is some and dice allows */
static int compact_some(wvd_image *img, uint64_t dice)
{
    static bool busy;
    bool more = true;
    int r = WVD_OK;

    if (!busy && !wvd_discarded(img))
        return r;
    while (more && dice--) {
        r = wvd_compact(img, &more);
        busy = more;
        compactions += !more && !r;
    }
    return r;
}

/* A sector that was discarded may read as anything until it is written, also differently each time. */
static bool same(const uint8_t *want, const uint8_t *got, const uint8_t *loose, uint64_t at, uint64_t n)
{
    for (uint64_t i = 0; i < n; i += 512)
        if (!loose[(at + i) / 512] && memcmp(want + at + i, got + i, 512))
            return false;
    return true;
}

static void compact_all(wvd_image *img)
{
    bool more = true;

    while (more)
        must(wvd_compact(img, &more));
}

static void discard_range(wvd_image *img, const wvd_info *info, uint64_t *at, uint64_t *n)
{
    uint64_t sectors = info->size / info->sector_size;

    (void)img;
    *at = rng() % sectors;
    *n = 1 + rng() % (sectors - *at);
    if (rng() % 2)
        *n = WVD_MIN(*n, sectors / 8 + 1);
    *at *= info->sector_size;
    *n *= info->sector_size;
}

static void discard_much(wvd_image *img, const wvd_info *info, uint8_t *loose)
{
    uint64_t at, n;

    discard_range(img, info, &at, &n);
    must(wvd_discard(img, at, n));
    memset(loose + at / 512, 1, (size_t)(n / 512));
}

static void write_test(const char *path, const char *raw, long rounds, uint64_t seed)
{
    wvd_source *src;
    wvd_image *img;
    wvd_info info;
    uint8_t *want = NULL, *got, *loose = NULL;

    arg_writable = true;
    rng_state = seed;
    for (int pass = 0; pass < 3; pass++) {
        CHECK((src = file_open(path)) != NULL);
        must(open_image(src, NULL, &img));
        wvd_get_info(img, &info);
        CHECK(info.writable);
        got = read_all(img, info.size);
        CHECK(!want || same(want, got, loose, 0, info.size));
        free(want);
        want = got;
        if (!loose)
            loose = calloc((size_t)(info.size / 512), 1);
        CHECK(loose);
        CHECK(wvd_write(img, 1, got, 512) == WVD_EINVAL);
        CHECK(wvd_write(img, info.size, got, info.sector_size) == WVD_EINVAL);
        for (long i = 0; pass < 2 && i < rounds; i++) {
            static uint8_t buf[1 << 20];
            uint64_t at;
            size_t n;

            random_range(info.size, info.sector_size, &at, &n, rng() % 16 ? 200000 : sizeof(buf));
            if (rng() % 8 == 0)
                memset(want + at, 0, n);
            else
                for (size_t k = 0; k < n; k += 512)
                    pattern(want + at + k, (at + k) / 512, (uint64_t)i + 1);
            must(write_somehow(img, at, want + at, n, (unsigned)rng()));
            memset(loose + at / 512, 0, n / 512);
            if (rng() % 4 == 0) {       /* what is discarded may read as anything, and nothing else changes */
                random_range(info.size, info.sector_size, &at, &n, sizeof(buf));
                must(wvd_discard(img, at, n));
                memset(loose + at / 512, 1, n / 512);
            }
            if (rng() % 32 == 0) {      /* a lot at once, as when large files are deleted */
                discard_much(img, &info, loose);
            }
            must(compact_some(img, rng() % 4));
            random_range(info.size, info.sector_size, &at, &n, sizeof(buf));
            must(wvd_read(img, at, buf, n));
            CHECK(same(want, buf, loose, at, n));
            if (rng() % 64 == 0)
                must(rng() % 2 ? wvd_flush(img) : wvd_settle(img));
        }
        if (pass == 1)
            compact_all(img);
        got = read_all(img, info.size);
        CHECK(same(want, got, loose, 0, info.size));
        if (pass == 2)
            memcpy(want, got, (size_t)info.size);       /* what it is from now on */
        free(got);
        must(wvd_flush(img));
        wvd_close(img);
        file_close(src);
        CHECK(live == 0);
    }
    save(raw, want, info.size);
    free(want);
    free(loose);
}

/* A file whose unflushed writes can get lost. */
typedef struct op { uint64_t at; size_t len; uint8_t *data; } op;    /* data NULL: the size becomes at */
typedef struct cut_src { wvd_source s; uint8_t *cur, *safe; uint64_t safe_size, room; op *ops; size_t count, max; bool spare; uint64_t real, stale; unsigned atom; uint64_t die, fail; bool dead; unsigned long failed; uint64_t bound; } cut_src;       /* dead: the power is gone, and only cur goes on; fail: so many accesses to go until one fails; failed: how many did */

static bool cut_fails(cut_src *c)
{
    if (!c->fail || c->dead || --c->fail)
        return false;
    c->failed++;
    return true;
}

static int cut_read(wvd_source *s, uint64_t offset, void *buf, size_t len)
{
    CHECK(len && offset <= s->size && len <= s->size - offset);
    if (cut_fails(s->ctx))
        return WVD_EIO;
    memcpy(buf, ((cut_src *)s->ctx)->cur + offset, len);
    return WVD_OK;
}

static op *cut_op(cut_src *c)
{
    if (c->count == c->max) {
        c->max = c->max ? c->max * 2 : 256;
        c->ops = realloc(c->ops, c->max * sizeof(op));
        CHECK(c->ops);
    }
    return &c->ops[c->count++];
}

static void cut_settle(cut_src *c, bool cut);

/* With c->die writes to go, the power goes now, whatever the image is doing. */
static void cut_die(cut_src *c)
{
    if (c->die && !--c->die) {
        cut_settle(c, true);
        c->dead = true;
    }
}

static int cut_write(wvd_source *s, uint64_t offset, const void *buf, size_t len)
{
    cut_src *c = s->ctx;
    int r = WVD_OK;
    op *o;

    CHECK(len && offset <= s->size && len <= s->size - offset);
    cut_die(c);
    if (c->dead) {
        memcpy(c->cur + offset, buf, len);
        return WVD_OK;
    }
    if (cut_fails(c)) {                 /* and yet it may have happened */
        r = WVD_EIO;
        if (rng() % 2)
            return r;
    }
    o = cut_op(c);
    o->at = offset;
    o->len = len;
    CHECK((o->data = malloc(len)) != NULL);
    memcpy(o->data, buf, len);
    memcpy(c->cur + offset, buf, len);
    return r;
}

static uint64_t largest;                /* the file of the crash test, as large as it ever was */

static int cut_resize(wvd_source *s, uint64_t size)
{
    cut_src *c = s->ctx;
    op *o;

    /* A file that is never cut again must fail by name, not by want of memory: the copies of it here grow with it. */
    largest = WVD_MAX(largest, size);
    if (size > c->bound) {
        fprintf(stderr, "FAIL the file grew to %llu MiB, more than %llu MiB\n", (unsigned long long)(size >> 20),
                (unsigned long long)(c->bound >> 20));
        exit(1);
    }
    CHECK(size > s->size && size <= c->room);
    cut_die(c);
    if (c->dead) {
        memset(c->cur + s->size, 0, (size_t)(size - s->size));
        s->size = size;
        return WVD_OK;
    }
    o = cut_op(c);
    if (c->spare) {                     /* longer in advance, which is safe at once, as in a volume */
        uint64_t was = s->size, from = was, end = WVD_MIN(size, c->stale);

        c->count--;
        if (size > c->real) {
            c->real = size + ((rng() % 5) << 20);
            CHECK(c->real <= c->room);
            memset(c->cur + c->safe_size, 0, (size_t)(c->real - c->safe_size));
            memset(c->safe + c->safe_size, 0, (size_t)(c->real - c->safe_size));
            c->safe_size = c->real;
        }
        s->size = size;
        while (from < end) {
            static const uint8_t zeros[65536] = { 0 };
            size_t n = (size_t)WVD_MIN(end - from, (uint64_t)sizeof(zeros));

            if (cut_write(s, from, zeros, n)) {
                s->size = was;
                return WVD_EIO;
            }
            from += n;
        }
        if (!c->dead)
            cut_settle(c, false);
        return WVD_OK;
    }
    o->at = size;
    o->len = 0;
    o->data = NULL;
    memset(c->cur + s->size, 0, (size_t)(size - s->size));      /* a file grows with zeros */
    s->size = size;
    return WVD_OK;
}

static void cut_unused(wvd_source *s, uint64_t end)
{
    cut_src *c = s->ctx;

    CHECK(end <= s->size && !c->count);
    c->spare = true;
    c->real = c->stale = s->size;
    s->size = end;
}

/* Everything arrives (cut false), or each sector of the pending writes may be lost. */
static void cut_settle(cut_src *c, bool cut)
{
    unsigned mode = (unsigned)(rng() % 4);              /* nothing, all but the last, any */

    for (size_t i = 0; i < c->count; i++) {
        op *o = &c->ops[i];

        if (!o->data) {
            if ((!cut || (mode && rng() % 4)) && o->at > c->safe_size) {
                memset(c->safe + c->safe_size, 0, (size_t)(o->at - c->safe_size));
                c->safe_size = o->at;
            }
            continue;
        }
        for (uint64_t at = o->at; at < o->at + o->len;) {
            size_t n = (size_t)WVD_MIN(o->at + o->len - at, c->atom - at % c->atom);

            if (!cut || (mode == 1 && i + 1 < c->count) || (mode > 1 && rng() % 2)) {
                if (at > c->safe_size)
                    memset(c->safe + c->safe_size, 0, (size_t)(at - c->safe_size));
                memcpy(c->safe + at, o->data + (at - o->at), n);
                c->safe_size = WVD_MAX(c->safe_size, at + n);
            }
            at += n;
        }
        free(o->data);
    }
    c->count = 0;
}

/* Done at once, and before it all that was written: the caller has flushed */
static int cut_shrink(wvd_source *s, uint64_t size)
{
    cut_src *c = s->ctx;

    CHECK(size <= s->size);
    cut_die(c);
    if (!c->dead) {
        CHECK(!c->count);
        memset(c->safe + size, 0, (size_t)(c->safe_size > size ? c->safe_size - size : 0));
        c->safe_size = WVD_MIN(c->safe_size, size);
    }
    s->size = size;
    c->real = WVD_MIN(c->real, size);
    c->stale = WVD_MIN(c->stale, size);
    return WVD_OK;
}

static int cut_flush(wvd_source *s)
{
    cut_die(s->ctx);
    if (cut_fails(s->ctx))
        return WVD_EIO;
    if (!((cut_src *)s->ctx)->dead)
        cut_settle(s->ctx, false);
    return WVD_OK;
}

/* The tools of the file system look at the partition as it is. */
static void judge_part(const uint8_t *data, uint64_t size, const char *out, const char *judge)
{
    char cmd[4096];

    save(out, data, size);
    snprintf(cmd, sizeof(cmd), "%s %s", judge, out);
    if (system(cmd)) {
        fprintf(stderr, "the file system is damaged\n");
        exit(1);
    }
}

/* What is given back may be zeros at once, or after a power cut still be what it was. */
static int cut_discard(wvd_source *s, uint64_t offset, uint64_t len)
{
    static const uint8_t zeros[65536] = { 0 };
    int r = WVD_OK;

    for (uint64_t n; !r && len; offset += n, len -= n) {
        n = WVD_MIN(len, (uint64_t)sizeof(zeros));
        r = cut_write(s, offset, zeros, (size_t)n);
    }
    return r;
}

/*
 * What the sectors of the disk may have. Writes have numbers from 1 to g, those up to flushed were flushed with success.
 * settled: the write that a sector has for certain, 0 for the original; maybe: a later one that failed, and may be there or not;
 * any: discarded after this write.
 */
typedef struct model {
    uint8_t *original;
    uint64_t sectors, g, flushed, *settled, *maybe, *any;
    struct { uint64_t at; size_t len; bool failed; } *log;
} model;

static bool has_write(const uint8_t *p, uint64_t s, uint64_t g)
{
    uint8_t want[512];

    pattern(want, s, g);
    return !memcmp(p, want, 512);
}

/* Did write i go to sector s? Of very old ones that is not known any more. */
static bool wrote(const model *m, uint64_t i, uint64_t s)
{
    const uint64_t at = m->log[i % 65536].at;

    return m->g - i >= 65536 || (s * 512 >= at && s * 512 < at + m->log[i % 65536].len);
}

/* cut: this is what is left after a power cut, and stays. Otherwise the disk is in use, and has to have the last write. */
static bool may_have(model *m, uint64_t s, const uint8_t *p, bool cut)
{
    const bool gone = m->any[s] != UINT64_MAX && m->settled[s] <= m->any[s];
    uint64_t found = UINT64_MAX;

    for (uint64_t i = m->g; found == UINT64_MAX && i > (gone ? WVD_MAX(m->flushed, m->any[s]) : m->flushed); i--) {
        if (s * 512 < m->log[i % 65536].at || s * 512 >= m->log[i % 65536].at + m->log[i % 65536].len)
            continue;
        if (has_write(p, s, i))
            found = i;
        else if (!cut && !m->log[i % 65536].failed)
            return false;
    }
    if (found == UINT64_MAX && m->maybe[s] && has_write(p, s, m->maybe[s]))
        found = m->maybe[s];
    if (found == UINT64_MAX && gone) {  /* no write after it: zeros, or what this sector had once, but not what another one had */
        uint64_t inverse = 1, i;        /* of the odd number in pattern: gives back the number of the write */

        for (int k = 0; k < 6; k++)
            inverse *= 2 - 0x9E3779B97F4A7C15ull * inverse;
        i = rd_le64(p + 8) * inverse;
        if (cut)
            m->maybe[s] = 0;            /* that one did not happen */
        return (i && i <= m->any[s] && has_write(p, s, i) && wrote(m, i, s)) || !memcmp(p, m->original + s * 512, 512) ||
               (!p[0] && !memcmp(p, p + 1, 511));
    }
    if (found == UINT64_MAX && (m->settled[s] ? has_write(p, s, m->settled[s]) : !memcmp(p, m->original + s * 512, 512)))
        found = m->settled[s];
    if (cut && found != UINT64_MAX) {
        m->settled[s] = found;
        m->maybe[s] = 0;
    }
    return found != UINT64_MAX;
}

static void all_flushed(model *m)
{
    for (uint64_t w = m->flushed + 1; w <= m->g; w++)
        for (uint64_t s = m->log[w % 65536].at / 512; s < (m->log[w % 65536].at + m->log[w % 65536].len) / 512; s++) {
            if (!m->log[w % 65536].failed)
                m->settled[s] = w;
            m->maybe[s] = m->log[w % 65536].failed ? w : 0;
        }
    m->flushed = m->g;
}

/* Say what is there instead */
static void explain(const model *m, uint64_t s, const uint8_t *p, long round, bool cut)
{
    uint8_t want[512];
    uint64_t was = 0;
    bool zero = true;

    for (uint64_t i = 1; i <= m->g && !was; i++)
        was = has_write(p, s, i) ? i : 0;
    for (int i = 0; i < 512; i++)
        zero = zero && !p[i];
    /* One bit is the memory of this computer, and not us. */
    for (uint64_t i = m->g + 1; i--;) {
        int bits = 0, at = 0;

        if (i)
            pattern(want, s, i);
        for (int k = 0; k < 512; k++)
            for (int b = p[k] ^ (i ? want[k] : m->original[s * 512 + k]); b; b &= b - 1)
                bits++, at = k;
        if (bits < 64)
            fprintf(stderr, "sector %llu is write %llu but for %d bits, the last in byte %d\n", (unsigned long long)s,
                    (unsigned long long)i, bits, at);
    }
    fprintf(stderr, "round %ld%s: sector %llu is neither old nor new: %s%llu, should be %llu or one of %llu to %llu\n", round,
            cut ? "" : ", in use", (unsigned long long)s, zero ? "zeros " : !memcmp(p, m->original + s * 512, 512) ? "the original " : "write ",
            (unsigned long long)was, (unsigned long long)m->settled[s], (unsigned long long)m->flushed + 1, (unsigned long long)m->g);
}

/* inside: path is a partition, and this the image on it; judge: a command that checks the partition */
static void crash_test(const char *path, const char *out, long rounds, uint64_t seed, const char *inside, const char *judge)
{
    wvd_source *file = NULL;
    file_src *fs = (file_src *)file_open(path);
    cut_src c = { 0 };
    wvd_info info;
    wvd_image *img;
    uint8_t *got;
    model m = { .log = malloc(65536 * sizeof(*m.log)) };

    CHECK(fs && m.log);
    arg_writable = true;
    rng_state = seed;
    c.room = fs->s.size + (2048ull << 20);      /* after a power cut qcow2 leaves some clusters unused */
    /* GROWTH: how many MiB the file may gain; the images of these tests are far smaller than what this allows. */
    c.bound = fs->s.size + ((uint64_t)(getenv("GROWTH") ? strtoull(getenv("GROWTH"), NULL, 0) : 1024) << 20);
    largest = fs->s.size;
    c.cur = calloc(1, (size_t)c.room);
    c.safe = calloc(1, (size_t)c.room);
    CHECK(c.cur && c.safe && !file_read_cb(&fs->s, 0, c.safe, (size_t)fs->s.size));
    c.safe_size = fs->s.size;
    c.s.read = cut_read;
    c.s.write = cut_write;
    c.s.flush = cut_flush;
    c.s.resize = inside ? NULL : cut_resize;
    c.s.shrink = inside ? NULL : cut_shrink;
    c.s.discard = cut_discard;
    if (!inside && getenv("SPARE") && *getenv("SPARE"))
        c.s.unused = cut_unused;
    c.atom = inside ? 4096 : 512;
    c.s.ctx = &c;
    for (long round = 0; round <= rounds; round++) {
        long writes = (long)(rng() % 60);
        const bool fault = getenv("FAIL") && *getenv("FAIL");
        bool broken = false, clean;     /* broken: an access has failed in this round, and what comes of that is all right */
        int r;

        /* What is left after the cut */
        memcpy(c.cur, c.safe, (size_t)c.safe_size);
        c.s.size = c.safe_size;
        c.spare = false;
        c.stale = 0;
        c.dead = false;
        c.die = rng() % 2 ? 1 + rng() % 400 : 0;
        c.fail = 0;
        file = &c.s;
        inside_dev = inside ? &c.s : NULL;
        inside_path = inside;
        if (inside)
            must(wvd_fs_open_file(&c.s, NULL, inside, true, &file));
        r = open_image(file, fs->dir, &img);
        must(r);
        wvd_get_info(img, &info);
        got = read_all(img, info.size);
        if (!m.original) {
            m.original = got;
            m.sectors = info.size / 512;
            m.settled = calloc((size_t)m.sectors, 8);
            m.maybe = calloc((size_t)m.sectors, 8);
            m.any = malloc((size_t)m.sectors * 8);
            CHECK(m.settled && m.maybe && m.any);
            memset(m.any, 0xff, (size_t)m.sectors * 8);
        } else {
            for (uint64_t s = 0; s < m.sectors; s++)
                if (!may_have(&m, s, got + s * 512, true)) {
                    explain(&m, s, got + s * 512, round, true);
                    save(out, c.safe, c.safe_size);
                    exit(1);
                }
            free(got);
        }
        m.flushed = m.g;
        if (fault)
            c.fail = 1 + rng() % 200;
        if (!info.writable) {
            fprintf(stderr, "read only\n");
            exit(1);
        }
        for (long i = 0; i < writes && round < rounds && !c.dead; i++) {
            static uint8_t buf[300000];
            uint64_t at;
            size_t n;
            bool refused = img->failed != WVD_OK;       /* then nothing may change any more */

            random_range(info.size, info.sector_size, &at, &n, 200000);
            m.g++;
            for (size_t k = 0; k < n; k += 512)
                pattern(buf + k, (at + k) / 512, m.g);
            r = write_somehow(img, at, buf, n, (unsigned)rng());
            broken = fault && !c.fail;
            CHECK(refused ? r != WVD_OK : !r || broken);
            failures += r != 0;
            m.log[m.g % 65536].at = at;
            m.log[m.g % 65536].len = refused ? 0 : n;
            m.log[m.g % 65536].failed = r != WVD_OK;    /* some of it may be there, now or later */
            if (c.dead)
                break;
            if (rng() % 8 == 0) {
                uint64_t from, len;

                refused = img->failed != WVD_OK;
                discard_range(img, &info, &from, &len);
                r = wvd_discard(img, from, len);
                broken = fault && !c.fail;
                CHECK(refused ? r != WVD_OK : !r || broken);
                /* Whoever discards does not want the contents any more, also when that failed on the way. */
                for (uint64_t s = from / 512; !refused && s < (from + len) / 512; s++)
                    m.any[s] = m.g;
            }
            r = compact_some(img, rng() % 5);
            broken = fault && !c.fail;
            CHECK(!r || broken);
            if (c.dead)
                break;
            if (rng() % 16 == 0 || (broken && rng() % 4 == 0)) {
                refused = img->failed != WVD_OK;
                r = rng() % 2 ? wvd_flush(img) : wvd_settle(img);
                broken = fault && !c.fail;
                CHECK(refused ? r != WVD_OK : !r || broken);
                failures += r != 0;
                if (c.dead)
                    break;
                if (r)
                    continue;
                all_flushed(&m);
            }
        }
        if (broken && !c.dead) {        /* what can be read after the failure is as good */
            got = read_all(img, info.size);
            for (uint64_t s = 0; s < m.sectors; s++)
                if (!may_have(&m, s, got + s * 512, false)) {
                    explain(&m, s, got + s * 512, round, false);
                    exit(1);
                }
            free(got);
        }
        clean = !c.dead && rng() % 4 == 0 && round < rounds;
        if (clean) {
            c.die = c.fail = 0;
            r = wvd_flush(img);
            CHECK(img->failed ? r != WVD_OK : !r || broken);
            clean = !r;
        }
        if (clean) {                    /* closing writes the rest */
            all_flushed(&m);
            wvd_close(img);
            if (inside)
                file->close(file);
            cut_settle(&c, false);
        } else {
            if (!c.dead)
                cut_settle(&c, true);
            c.dead = true;              /* closing writes nothing any more */
            /* Free the memory, but keep what closing writes from the file. */
            {
                uint8_t *keep = malloc((size_t)c.safe_size);
                uint64_t size = c.safe_size;

                CHECK(keep);
                memcpy(keep, c.safe, (size_t)size);
                wvd_close(img);
                if (inside)
                    file->close(file);
                for (size_t i = 0; i < c.count; i++)
                    free(c.ops[i].data);
                c.count = 0;
                memset(c.safe, 0, (size_t)WVD_MAX(c.safe_size, c.s.size));
                memcpy(c.safe, keep, (size_t)size);
                c.safe_size = size;
                free(keep);
            }
        }
        CHECK(live == 0);
        if (inside && round % 4 == 0)
            judge_part(c.safe, c.safe_size, out, judge);
    }
    save(out, c.safe, c.safe_size);
    /* The last round had a power cut while opening, too. What is saved is read once more, now that nothing goes wrong. */
    memcpy(c.cur, c.safe, (size_t)c.safe_size);
    c.s.size = c.safe_size;
    c.spare = c.dead = false;
    c.die = c.fail = c.stale = 0;
    file = &c.s;
    inside_dev = inside ? &c.s : NULL;
    inside_path = inside;
    if (inside)
        must(wvd_fs_open_file(&c.s, NULL, inside, true, &file));
    must(open_image(file, fs->dir, &img));
    wvd_get_info(img, &info);
    CHECK(info.size / 512 == m.sectors);
    got = read_all(img, info.size);
    for (uint64_t s = 0; s < m.sectors; s++)
        if (!may_have(&m, s, got + s * 512, true)) {
            explain(&m, s, got + s * 512, rounds + 1, true);
            exit(1);
        }
    free(got);
    wvd_close(img);
    if (inside)
        file->close(file);
    cut_settle(&c, false);
    CHECK(live == 0);
    if (inside)
        judge_part(c.safe, c.safe_size, out, judge);
    printf("%ld rounds, %llu writes, %lu failures, %lu accesses failed, the largest file %llu MiB\n", rounds, (unsigned long long)m.g,
           failures, c.failed, (unsigned long long)(largest >> 20));
    file_close(&fs->s);
    free(c.cur);
    free(c.safe);
    free(c.ops);
    free(m.original);
    free(m.settled);
    free(m.maybe);
    free(m.any);
    free(m.log);
}

/* ---- file systems ---- */

static void fs_check(const char *part, const char *path, const char *raw, bool change, uint64_t seed)
{
    wvd_source *dev, *file, *ref;
    uint8_t *want, *got;
    size_t size;

    ref = file_open(raw);
    CHECK(ref && ref->size < (1u << 30));
    size = (size_t)ref->size;
    want = malloc(size);
    got = malloc(size);
    CHECK(want && got && !ref->read(ref, 0, want, size));
    file_close(ref);
    arg_writable = change;
    rng_state = seed;
    for (int pass = 0; pass < 2; pass++) {
        CHECK((dev = file_open(part)) != NULL);
        must(wvd_fs_open_file(dev, NULL, path, change, &file));
        if (file->size != size) {
            fprintf(stderr, "size %llu, should be %zu\n", (unsigned long long)file->size, size);
            exit(1);
        }
        must(file->read(file, 0, got, size));
        if (memcmp(got, want, size)) {
            fprintf(stderr, "content differs\n");
            exit(1);
        }
        for (int i = 0; i < 2000; i++) {
            size_t at = (size_t)(rng() % size), n = 1 + (size_t)(rng() % (i % 16 ? 9000 : 300000));

            n = WVD_MIN(n, size - at);
            if (change && !pass) {
                for (size_t k = 0; k < n; k++)
                    want[at + k] = (uint8_t)rng();
                must(file->write(file, at, want + at, n));
            } else {
                must(file->read(file, at, got, n));
                CHECK(!memcmp(got, want + at, n));
            }
        }
        if (change)
            must(file->flush(file));
        file->close(file);
        CHECK(live == 0);
    }
    if (change)
        save(raw, want, size);
    free(want);
    free(got);
}

/*
 * An image gets smaller, and each read, write or flush of that fails once. Then another file takes the space that is free:
 * writing to the first one must not change it. Also: who may open a file that is open.
 */
static struct { long at, count; } broken = { -1, 0 };
static wvd_source *whole;

static int broken_read(wvd_source *s, uint64_t offset, void *buf, size_t len)
{
    (void)s;
    return broken.count++ == broken.at ? WVD_EIO : whole->read(whole, offset, buf, len);
}

static int broken_write(wvd_source *s, uint64_t offset, const void *buf, size_t len)
{
    CHECK(len && offset <= s->size && len <= s->size - offset);
    if (broken.count++ == broken.at)
        return WVD_EIO;
    memcpy(((mem_src *)whole->ctx)->data + offset, buf, len);
    return WVD_OK;
}

static int broken_flush(wvd_source *s)
{
    (void)s;
    return broken.count++ == broken.at ? WVD_EIO : WVD_OK;
}

/* What was there is gone at once. */
static int broken_discard(wvd_source *s, uint64_t offset, uint64_t len)
{
    (void)s;
    if (broken.count++ == broken.at)
        return WVD_EIO;
    memset(((mem_src *)whole->ctx)->data + offset, 0xEE, (size_t)len);
    return WVD_OK;
}

/* Where the block at offset is on the partition */
static bool place_of(wvd_source *file, uint64_t offset, uint64_t *where)
{
    uint64_t len = 4096;
    wvd_source *below = NULL;

    must(file->place(file, offset, &len, &below, where));
    return len != 0;
}

static void fs_break(const char *part, const char *path, uint64_t size, long step, const char *judge)
{
    wvd_source *disk = file_open(part);
    size_t bytes = (size_t)disk->size, kept = (size_t)size;
    uint8_t *good = malloc(bytes), *buf = malloc(1u << 20), *before = malloc(kept), *after = malloc(kept);
    uint8_t *freed = malloc(bytes / 4096);      /* the blocks that are given back */
    mem_src m = { .s = { .size = bytes, .read = mem_read, .ctx = &m }, .data = malloc(bytes) };
    void *open = NULL;
    wvd_source dev = { .size = bytes, .read = broken_read, .write = broken_write, .flush = broken_flush,
                       .discard = broken_discard, .shared = &open };
    long hits = 0, count[3] = { 0 }, reused[3] = { 0 };         /* smaller; not, but still open; given up */
    bool hit = true;
    int r;

    CHECK(step > 0 && good && buf && before && after && freed && m.data && !disk->read(disk, 0, good, bytes));
    file_close(disk);
    whole = &m.s;
    for (long at = 0; hit; at += step) {        /* the last time all goes well */
        wvd_source *file, *other;
        uint64_t end, where;
        bool taken = false, lost = false;
        int how;

        memcpy(m.data, good, bytes);
        broken.at = -1;
        must(wvd_fs_open_file(&dev, NULL, path, true, &file));
        CHECK(wvd_fs_open_file(&dev, NULL, path, true, &other) == WVD_EBUSY);
        CHECK(wvd_fs_open_file(&dev, NULL, path, false, &other) == WVD_EBUSY);
        CHECK(file->size > size && file->discard);
        must(file->read(file, 0, before, kept));
        memset(freed, 0, bytes / 4096);
        for (uint64_t o = (size + 4095) & ~4095ull; o < file->size; o += 4096)
            if (place_of(file, o, &where))
                freed[where / 4096] = 1;
        broken.at = at, broken.count = 0;
        r = file->shrink(file, size);
        broken.at = -1;
        hit = broken.count > at;
        CHECK(hit || !r);
        hits += hit;
        end = file->size;
        if (file->read(file, 0, after, kept))   /* only when it was given up */
            CHECK(r && file->write(file, 0, before, 4096) == WVD_EIO);
        else
            CHECK(!memcmp(before, after, kept));
        for (uint64_t mib = 96; ; mib -= 8) {  /* most of what is free, so that the old blocks are among it */
            int cw = wvd_fs_create_image(&dev, NULL, "/taken.img", "raw", mib << 20, 512);
            CHECK(!cw || (cw == WVD_ENOSPC && mib > 24));
            if (!cw)
                break;
        }
        memset(buf, 0xA5, 1u << 20);
        for (uint64_t o = 0; o < end; o += 1u << 20) {
            int w = file->write(file, o, buf, (size_t)WVD_MIN(end - o, (uint64_t)1 << 20));

            CHECK(o ? lost == (w != 0) : !w || (w == WVD_EIO && r));
            if (!o)
                lost = w != 0;
            if (w && !o) {              /* nor by any other way, until it is opened again */
                uint64_t len = 4096, at_where = 0;
                wvd_source *below = NULL;

                CHECK(file->read(file, 0, buf, 4096) && file->flush(file) && file->place(file, 0, &len, &below, &at_where));
                CHECK(file->resize(file, size + (64u << 20)) && file->resize(file, bytes) && file->shrink(file, 0) &&
                      file->discard(file, 0, 4096));
                CHECK(file->write(file, 0, buf, 4096) == WVD_EIO && file->size == end);
            }
        }
        must(wvd_fs_open_file(&dev, NULL, "/taken.img", false, &other));
        for (uint64_t o = 0; o < other->size; o += 1u << 20) {
            must(other->read(other, o, buf, 1u << 20));
            for (size_t i = 0; i < 1u << 20; i++)
                CHECK(!buf[i]);
        }
        for (uint64_t o = 0; o < other->size && !taken; o += 4096)
            taken = place_of(other, o, &where) && freed[where / 4096];
        how = lost ? 2 : r ? 1 : 0;
        count[how]++;
        reused[how] += taken;
        other->close(other);
        file->close(file);
        CHECK(!open && live == 0);
        must(wvd_fs_open_file(&dev, NULL, path, false, &file));         /* and what is on the disk now */
        CHECK(lost ? file->size >= size : file->size == end);
        must(file->read(file, 0, after, kept));
        if (lost)
            CHECK(!memcmp(before, after, kept));
        else
            for (size_t i = 0; i < kept; i++)
                CHECK(after[i] == 0xA5);
        file->close(file);
        CHECK(!open && live == 0);
        judge_part(m.data, bytes, part, judge);
    }
    /* Without another file in the old blocks, a round shows little: each way it can end had one with it. */
    for (int i = 0; i < 3; i++)
        CHECK(!count[i] || reused[i] || (i == 1 && step > 1));
    printf("%ld accesses failed. Rounds, and how many of them had the old blocks used again: smaller %ld/%ld, as large as before %ld/%ld, "
           "given up %ld/%ld\n", hits, count[0], reused[0], count[1], reused[1], count[2], reused[2]);
    free(before);
    free(after);
    free(freed);
    free(good);
    free(buf);
    free(m.data);
}

static void fs_fuzz(const char *part, const char *path, long rounds)
{
    file_src *fs = (file_src *)file_open(part);
    mem_src m = { 0 };
    uint8_t *good, buf[70000];
    uint64_t size;
    size_t *meta, metas = 0;
    long opened = 0;

    CHECK(fs && fs->s.size < (1u << 30));
    size = fs->s.size;
    good = malloc((size_t)size);
    m.data = malloc((size_t)size);
    meta = malloc((size_t)(size / 4096 + 1) * sizeof(*meta));
    CHECK(good && m.data && meta && !file_read_cb(&fs->s, 0, good, (size_t)size));
    memcpy(m.data, good, (size_t)size);
    wvd_ignore_checksums = true;
    m.s.read = mem_read;
    m.s.ctx = &m;
    m.s.size = size;
    /* Only what a lookup reads is worth damaging. */
    {
        wvd_source *file;

        CHECK((m.seen = calloc(1, (size_t)(size / 4096 + 1))) != NULL);
        must(wvd_fs_open_file(&m.s, NULL, path, false, &file));
        file->close(file);
        for (size_t b = 0; (b + 1) * 4096 <= size; b++)
            if (m.seen[b])
                meta[metas++] = b * 4096;
        free(m.seen);
        m.seen = NULL;
    }
    CHECK(metas);
    for (long i = 0; i < rounds; i++) {
        uint64_t hit[16];
        unsigned hits = 1 + (unsigned)(rng() % 16);
        wvd_source *file = NULL;

        for (unsigned k = 0; k < hits; k++) {
            uint64_t block = meta[rng() % metas];

            hit[k] = (block + rng() % (rng() % 2 ? 4096 : 256)) & ~3ull;
            for (int b = 0; b < 4; b++) {
                static const uint8_t v[] = { 0, 1, 0x7f, 0x80, 0xff };
                uint64_t x = rng();

                if (x % 3 == 0)
                    m.data[hit[k] + b] = x & 256 ? v[(x >> 16) % 5] : (uint8_t)(x >> 16);
            }
        }
        if (!wvd_fs_open_file(&m.s, NULL, path, false, &file)) {
            opened++;
            for (int k = 0; k < 20 && file->size; k++) {
                uint64_t at = rng() % file->size;

                (void)file->read(file, at, buf, (size_t)WVD_MIN((uint64_t)sizeof(buf), file->size - at));
            }
            file->close(file);
        }
        CHECK(live == 0);
        for (unsigned k = 0; k < hits; k++)
            memcpy(m.data + hit[k], good + hit[k], 4);
    }
    printf("%ld of %ld damaged copies opened\n", opened, rounds);
    file_close(&fs->s);
    free(good);
    free(m.data);
    free(meta);
}

static void fs_oom(const char *part, const char *path)
{
    for (fail_at = 0;; fail_at++) {
        wvd_source *dev = file_open(part), *file;
        int r;

        CHECK(dev);
        allocs = 0;
        r = wvd_fs_open_file(dev, NULL, path, false, &file);
        if (!r)
            file->close(file);
        else
            file_close(dev);
        CHECK(live == 0);
        CHECK(r == (allocs > fail_at ? WVD_ENOMEM : WVD_OK));
        if (allocs <= fail_at)
            break;
    }
    printf("%ld failures survived\n", fail_at);
}

/* ---- cases that chance does not find ---- */

static uint64_t edge_room;              /* so long may the file get */
static int edge_resize(wvd_source *s, uint64_t size) { return size > edge_room ? WVD_ENOSPC : file_resize_cb(s, size); }

static wvd_image *edge_open(const char *path, uint64_t create, wvd_source **src)
{
    wvd_image *img;

    if (create)
        fclose(fopen(path, "wb"));
    arg_writable = true;
    *src = file_open(path);
    CHECK(*src);
    if (create)
        must(wvd_create(*src, arg_format, create, 512));
    must(open_image(*src, NULL, &img));
    return img;
}

static void edge_close(wvd_image *img, wvd_source *src)
{
    must(wvd_flush(img));
    wvd_close(img);
    file_close(src);
    CHECK(live == 0);
}

static void edge_put(wvd_image *img, uint64_t at, size_t len, int result)
{
    static uint8_t buf[1 << 20];

    for (size_t i = 0; i < len; i += 512)
        pattern(buf + i, (at + i) / 512, 1);
    CHECK(wvd_write(img, at, buf, len) == result);
}

static void edge_get(wvd_image *img, uint64_t at, size_t len, bool written)
{
    static uint8_t buf[1 << 20], want[512];

    must(wvd_read(img, at, buf, len));
    for (size_t i = 0; i < len; i += 512) {
        memset(want, 0, 512);
        if (written)
            pattern(want, (at + i) / 512, 1);
        CHECK(!memcmp(buf + i, want, 512));
    }
}

static void edge_test(const char *name, const char *path)
{
    wvd_source *src;
    wvd_image *img;

    if (!strcmp(name, "empty")) {       /* a vhd of which all blocks are given back: there is a footer in a sector of its own */
        uint8_t f[512];

        arg_format = "vhd";
        img = edge_open(path, 100u << 20, &src);
        edge_put(img, 5u << 20, 1u << 20, WVD_OK);
        must(wvd_discard(img, 0, 100u << 20));
        compact_all(img);
        printf("%llu bytes\n", (unsigned long long)src->size);
        CHECK(src->size < 1u << 20 && src->size % 512 == 0);
        must(src->read(src, src->size - 512, f, 512));
        CHECK(!memcmp(f, "conectix", 8));
        edge_put(img, 7u << 20, 1u << 20, WVD_OK);
        edge_close(img, src);
        img = edge_open(path, 0, &src);
        edge_get(img, 7u << 20, 1u << 20, true);
        edge_close(img, src);
    } else if (!strcmp(name, "tail")) { /* a qcow2 that ends within its last cluster */
        wvd_extent e;

        arg_format = "qcow2";
        img = edge_open(path, 64u << 20, &src);
        edge_put(img, 0, 1024, WVD_OK);
        must(wvd_flush(img));
        must(wvd_map(img, 0, 65536, &e));
        CHECK(e.type == WVD_EXT_DATA);
        wvd_close(img);
        must(file_shrink_cb(src, e.offset + 1024));
        file_close(src);
        img = edge_open(path, 0, &src);
        edge_get(img, 0, 1024, true);
        edge_get(img, 1024, 64512, false);
        edge_put(img, 32768, 4096, WVD_OK);
        edge_put(img, 1u << 20, 65536, WVD_OK);
        edge_close(img, src);
        img = edge_open(path, 0, &src);
        edge_get(img, 0, 1024, true);
        edge_get(img, 1024, 31744, false);
        edge_get(img, 32768, 4096, true);
        edge_get(img, 36864, 28672, false);
        edge_get(img, 1u << 20, 65536, true);
        edge_close(img, src);
    } else if (!strcmp(name, "room")) { /* the last clusters that fit are used */
        for (uint64_t n = 1; n < 80; n++) {
            uint64_t fits = 0;

            arg_format = "qcow2";
            img = edge_open(path, 64u << 20, &src);
            src->resize = edge_resize;
            edge_room = ((src->size + 65535) & ~65535ull) + (n << 16);
            while (fits + 1 < n)        /* one is the table */
                edge_put(img, fits++ << 16, 65536, WVD_OK);
            edge_put(img, fits << 16, 65536, WVD_ENOSPC);
            must(wvd_flush(img));
            edge_close(img, src);
            img = edge_open(path, 0, &src);
            for (uint64_t i = 0; i < fits; i++)
                edge_get(img, i << 16, 65536, true);
            edge_close(img, src);
        }
    } else if (!strcmp(name, "parent")) {       /* a child of a vhdx that was written through the same handle */
        char child[1100];
        wvd_source *under;

        arg_format = "vhdx";
        img = edge_open(path, 64u << 20, &src);
        edge_put(img, 0, 65536, WVD_OK);
        must(wvd_settle(img));
        snprintf(child, sizeof(child), "%s.child", path);
        fclose(fopen(child, "wb"));
        under = file_open(child);
        must(wvd_create_child(under, img, strrchr(path, '/') + 1));
        file_close(under);
        edge_close(img, src);
        img = edge_open(child, 0, &src);
        edge_get(img, 0, 65536, true);
        edge_close(img, src);
    } else {
        CHECK(!"such a case");
    }
    printf("ok %s\n", name);
}

static void count_paths(void) { if (getenv("COUNT")) fprintf(stderr, "%llu compactions, in place %llu, through the image %llu\n", (unsigned long long)compactions, (unsigned long long)in_place, (unsigned long long)through_image); }

int main(int argc, char **argv)
{
    atexit(count_paths);
    wvd_source *src;
    wvd_image *img = NULL;
    wvd_info info;
    const char *cmd;
    int r;

    if (argc > 2 && !strcmp(argv[1], "-f")) {
        arg_format = argv[2];
        argv += 2;
        argc -= 2;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: wvdtest [-f format] info|check|fail|fuzz|oom image ...\n");
        return 2;
    }
    CHECK(wvd_crc32c(0, "123456789", 9) == 0xE3069283u);
    cmd = argv[1];
    if (!strcmp(cmd, "fuzz") && argc == 5) {
        rng_state = strtoull(argv[4], NULL, 0);
        fuzz(argv[2], strtol(argv[3], NULL, 0));
        return 0;
    }
    if (!strcmp(cmd, "oom")) {
        oom(argv[2]);
        return 0;
    }
    arg_fixed = !strcmp(cmd, "writefixed");
    if ((arg_fixed || !strcmp(cmd, "write")) && argc == 6) {
        write_test(argv[2], argv[3], strtol(argv[4], NULL, 0), strtoull(argv[5], NULL, 0));
        return 0;
    }
    if (!strcmp(cmd, "crash") && argc == 6) {
        crash_test(argv[2], argv[3], strtol(argv[4], NULL, 0), strtoull(argv[5], NULL, 0), NULL, NULL);
        return 0;
    }
    if (!strcmp(cmd, "fscrash") && argc == 8) {
        crash_test(argv[2], argv[4], strtol(argv[5], NULL, 0), strtoull(argv[6], NULL, 0), argv[3], argv[7]);
        return 0;
    }
    if ((!strcmp(cmd, "create") && argc == 5) || (!strcmp(cmd, "fscreate") && argc == 6) || (!strcmp(cmd, "fsremove") && argc == 4)) {
        if (*cmd == 'c') {
            FILE *f = fopen(argv[2], "wb");

            CHECK(f && !fclose(f));
        }
        arg_writable = true;
        src = file_open(argv[2]);
        CHECK(src);
        if (*cmd == 'c')
            r = wvd_create(src, arg_format, strtoull(argv[3], NULL, 0), (uint32_t)atoi(argv[4]));
        else if (cmd[2] == 'c')
            r = wvd_fs_create_image(src, NULL, argv[3], arg_format, strtoull(argv[4], NULL, 0), (uint32_t)atoi(argv[5]));
        else
            r = wvd_fs_remove_file(src, NULL, argv[3]);
        file_close(src);
        CHECK(live == 0);
        if (r)
            fprintf(stderr, "%s\n", wvd_strerror(r));
        return r ? 1 : 0;
    }
    if (!strcmp(cmd, "save") && argc == 4) {
        static uint8_t piece[1 << 20], none[1 << 20];
        FILE *f = fopen(argv[3], "wb");

        src = file_open(argv[2]);
        CHECK(src && f);
        must(open_image(src, NULL, &img));
        wvd_get_info(img, &info);
        for (uint64_t at = 0; at < info.size; at += sizeof(piece)) {
            size_t n = (size_t)WVD_MIN((uint64_t)sizeof(piece), info.size - at);

            must(wvd_read(img, at, piece, n));
            if (memcmp(piece, none, n))
                CHECK(!fseek64(f, (int64_t)at, SEEK_SET) && fwrite(piece, 1, n, f) == n);
        }
        CHECK(!fflush(f) && !truncate64(f, info.size) && !fclose(f));
        wvd_close(img);
        file_close(src);
        return 0;
    }
    if (!strcmp(cmd, "late") && argc == 5) {
        static uint8_t piece[1 << 20];
        uint64_t size = strtoull(argv[3], NULL, 0), part = 16u << 20, longest = 0;

        for (long steps = 0; steps < 60; steps++) {
            bool more = true;

            fclose(fopen(argv[2], "wb"));
            arg_writable = true;
            src = file_open(argv[2]);
            must(wvd_create(src, arg_format, size, (uint32_t)atoi(argv[4])));
            must(open_image(src, NULL, &img));
            for (uint64_t at = 0; at < size; at += sizeof(piece)) {
                memset(piece, (int)(at >> 20) + 1, sizeof(piece));
                must(wvd_write(img, at, piece, sizeof(piece)));
            }
            /* The first half, some steps, then the other half but for the last part, in pieces that do not fit blocks */
            for (uint64_t at = 0; at < size / 2; at += part)
                must(wvd_discard(img, at, part));
            for (long i = 0; i < steps && more; i++)
                must(wvd_compact(img, &more));
            for (uint64_t at = size / 2; at < size - part; at += 5u << 20)
                must(wvd_discard(img, at, WVD_MIN(5ull << 20, size - part - at)));
            for (int run = 0; run < 2; run++)
                for (more = true; more;)
                    must(wvd_compact(img, &more));
            longest = WVD_MAX(longest, src->size);
            must(wvd_read(img, size - sizeof(piece), piece, sizeof(piece)));
            CHECK(piece[0] == (uint8_t)(((size >> 20) - 1) + 1) && piece[sizeof(piece) - 1] == piece[0]);
            CHECK(src->size < part + (24u << 20));
            wvd_close(img);
            file_close(src);
            CHECK(live == 0);
        }
        printf("at most %llu MiB\n", (unsigned long long)(longest >> 20));
        return 0;
    }
    if (!strcmp(cmd, "child") && argc == 4) {
        char full[2100];
        const char *slash = strrchr(argv[2], '/');
        wvd_source *up;

        snprintf(full, sizeof(full), "%.*s%s", slash ? (int)(slash + 1 - argv[2]) : 0, argv[2], argv[3]);
        up = file_open(full);
        CHECK(up);
        must(open_image(up, NULL, &img));
        fclose(fopen(argv[2], "wb"));
        arg_writable = true;
        src = file_open(argv[2]);
        CHECK(src);
        must(wvd_create_child(src, img, argv[3]));
        wvd_close(img);
        file_close(up);
        file_close(src);
        CHECK(live == 0);
        return 0;
    }
    if (!strcmp(cmd, "fschild") && argc == 5) {
        wvd_options opts = { .open_parent = open_parent, .max_depth = getenv("DEPTH") ? (uint32_t)atoi(getenv("DEPTH")) : 0 };

        arg_writable = true;
        src = file_open(argv[2]);
        CHECK(src);
        inside_dev = src;
        inside_path = argv[3];
        src->close = NULL;              /* all files on it share it */
        r = wvd_fs_create_child(src, NULL, argv[3], argv[4], &opts);
        file_close(src);
        CHECK(live == 0);
        if (r)
            fprintf(stderr, "%s\n", wvd_strerror(r));
        return r ? 1 : 0;
    }
    if (!strcmp(cmd, "fsfull") && argc == 4) {
        static uint8_t piece[1 << 20], got[1 << 20];
        uint64_t pieces = 0, seen = 0;

        arg_writable = true;
        for (int pass = 0; pass < 2; pass++) {
            wvd_source *file;

            src = file_open(argv[2]);
            CHECK(src);
            must(wvd_fs_open_file(src, NULL, argv[3], true, &file));
            must(open_image(file, NULL, &img));
            wvd_get_info(img, &info);
            for (r = WVD_OK; !pass && !r;) {
                CHECK((pieces + 1) * sizeof(piece) <= info.size);
                memset(piece, (int)(pieces % 251 + 1), sizeof(piece));
                r = wvd_write(img, pieces * sizeof(piece), piece, sizeof(piece));
                pieces += !r;
            }
            CHECK(pass || r == WVD_ENOSPC);
            must(wvd_flush(img));
            for (seen = 0; seen < pieces; seen++) {
                memset(piece, (int)(seen % 251 + 1), sizeof(piece));
                must(wvd_read(img, seen * sizeof(piece), got, sizeof(got)));
                CHECK(!memcmp(piece, got, sizeof(got)));
            }
            wvd_close(img);
            file->close(file);
            CHECK(live == 0);
        }
        printf("full after %llu MiB\n", (unsigned long long)pieces);
        return 0;
    }
    if (!strcmp(cmd, "fs") && argc == 5) {
        fs_check(argv[2], argv[3], argv[4], false, 1);
        return 0;
    }
    if (!strcmp(cmd, "fswrite") && argc == 6) {
        fs_check(argv[2], argv[3], argv[4], true, strtoull(argv[5], NULL, 0));
        return 0;
    }
    if (!strcmp(cmd, "fsfuzz") && argc == 6) {
        rng_state = strtoull(argv[5], NULL, 0);
        fs_fuzz(argv[2], argv[3], strtol(argv[4], NULL, 0));
        return 0;
    }
    if (!strcmp(cmd, "fsbreak") && argc == 7) {
        fs_break(argv[2], argv[3], strtoull(argv[4], NULL, 0), strtol(argv[5], NULL, 0), argv[6]);
        return 0;
    }
    if (!strcmp(cmd, "edge") && argc == 4) {
        edge_test(argv[2], argv[3]);
        return 0;
    }
    if (!strcmp(cmd, "fsoom") && argc == 4) {
        fs_oom(argv[2], argv[3]);
        return 0;
    }
    if ((!strcmp(cmd, "fsfail") || !strcmp(cmd, "fsrofail")) && argc == 5) {
        wvd_source *file;

        arg_writable = cmd[2] == 'r';
        src = file_open(argv[2]);
        CHECK(src);
        r = wvd_fs_open_file(src, NULL, argv[3], arg_writable, &file);
        if (strcmp(wvd_strerror(r), argv[4])) {
            fprintf(stderr, "got \"%s\"\n", wvd_strerror(r));
            return 1;
        }
        file_close(src);
        CHECK(live == 0);
        return 0;
    }
    if (!strcmp(cmd, "rofail")) {
        arg_writable = true;
        cmd = "fail";
    }
    src = file_open(argv[2]);
    if (!src) {
        fprintf(stderr, "cannot open %s\n", argv[2]);
        return 1;
    }
    r = open_image(src, NULL, &img);
    if (!strcmp(cmd, "fail") && argc == 4) {
        if (!r)
            r = sample(img);
        if (strcmp(wvd_strerror(r), argv[3])) {
            fprintf(stderr, "got \"%s\"\n", wvd_strerror(r));
            return 1;
        }
    } else {
        must(r);
        wvd_get_info(img, &info);
        if (!strcmp(cmd, "check") && argc == 4)
            check(img, argv[3]);
        printf("%s size=%llu sector=%u/%u block=%u depth=%u dirty=%d\n", info.format,
               (unsigned long long)info.size, info.sector_size, info.physical_sector_size, info.block_size,
               info.depth, info.dirty);
    }
    wvd_close(img);
    file_close(src);
    CHECK(live == 0);
    return 0;
}
