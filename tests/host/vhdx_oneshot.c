/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vhdx_oneshot: targeted one-shot failure-then-recovery tests for dynamic VHDX preallocation and tail cleanup.
 * Covers:
 *  1. Multi-block grow ENOSPC falls back to single-block grow and succeeds.
 *  2. One-shot ENOSPC on log write, post-log flush, and BAT write during multi-block add_payload:
 *     returns error, performs no retry grow/metadata commit, latches img->failed, and preserves flushed data on reopen.
 *  3. Dirty reopen (reclaim_ahead) one-shot EIO on pre-header flush, header write, post-header flush, pre-shrink flush:
 *     fails wvd_open, never shrinks before clean header flush, and recovers cleanly on next reopen.
 *  4. Normal wvd_settle one-shot EIO on final pre-shrink flush: fails wvd_settle, latches img->failed, no shrink.
 *  5. Lost mapping after shrink failure (both mock lost source and real fs.c f->lost via find_again failure):
 *     reclaim_ahead and wvd_settle fail and latch img->failed rather than returning WVD_OK on a dead mapping.
 *  6. Optional shrink failure with intact mapping (flush succeeds): reopen and settle succeed, image stays usable.
 *  7. vhdx_close with unreleased ahead blocks clears the log header once (no duplicate header write).
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "wvd.h"
#include "wvd_int.h"
#include "wvd_fs.h"

#define MIB (1024ull * 1024ull)
#define BLOCK_SIZE (2ull * MIB)
#define HEADER_START (64u * 1024u)
#define HEADER_END (192u * 1024u)
#define LOG_START (1ull * MIB)
#define LOG_END (2ull * MIB)
#define BAT_START (3ull * MIB)
#define BAT_END (4ull * MIB)

/* Platform hooks required by core/ */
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

typedef enum {
    INJ_NONE = 0,
    INJ_GROW_MULTI_ENOSPC,
    INJ_WRITE_LOG_ONCE,
    INJ_FLUSH_AFTER_LOG_ONCE,
    INJ_WRITE_BAT_ONCE,
    INJ_FLUSH_NTH_ONCE,
    INJ_WRITE_HEADER_NTH_ONCE,
    INJ_SHRINK_LOST_ONCE,
    INJ_SHRINK_OPT_ONCE,
    INJ_SHRINK_SHORT_ONCE,
} inj_kind;

typedef struct mem_src {
    wvd_source src;
    uint8_t *buf;
    size_t cap;
    bool lost;

    inj_kind inj;
    int inj_err;
    uint32_t target_nth;
    uint32_t seen_nth;
    bool fired;
    bool saw_log_write;

    uint32_t grows;
    uint32_t shrinks;
    uint32_t header_writes;
    uint32_t log_writes;
    uint32_t bat_writes;
    uint32_t flushes;
    uint32_t grows_after_fire;
    uint32_t meta_writes_after_fire;
} mem_src;

static void mem_reset_counters(mem_src *m)
{
    m->inj = INJ_NONE;
    m->inj_err = WVD_OK;
    m->target_nth = 0;
    m->seen_nth = 0;
    m->fired = false;
    m->saw_log_write = false;
    m->grows = m->shrinks = m->header_writes = m->log_writes = m->bat_writes = m->flushes = 0;
    m->grows_after_fire = m->meta_writes_after_fire = 0;
}

static int mem_read(wvd_source *s, uint64_t at, void *b, size_t n)
{
    mem_src *m = s->ctx;

    if (m->lost || at > s->size || n > s->size - at)
        return WVD_EIO;
    memcpy(b, m->buf + at, n);
    return WVD_OK;
}

static int mem_write(wvd_source *s, uint64_t at, const void *b, size_t n)
{
    mem_src *m = s->ctx;

    if (m->lost || at > s->size || n > s->size - at)
        return WVD_EIO;

    bool is_header = at >= HEADER_START && at < HEADER_END;
    bool is_log = at >= LOG_START && at < LOG_END;
    bool is_bat = at >= BAT_START && at < BAT_END;

    if (m->fired && (is_header || is_log || is_bat))
        m->meta_writes_after_fire++;

    if (is_header) {
        m->header_writes++;
        if (m->inj == INJ_WRITE_HEADER_NTH_ONCE && !m->fired && ++m->seen_nth == m->target_nth) {
            m->fired = true;
            return m->inj_err;
        }
    }
    if (is_log) {
        m->log_writes++;
        if (m->inj == INJ_WRITE_LOG_ONCE && !m->fired) {
            m->fired = true;
            return m->inj_err;
        }
        m->saw_log_write = true;
    }
    if (is_bat) {
        m->bat_writes++;
        if (m->inj == INJ_WRITE_BAT_ONCE && !m->fired && m->saw_log_write) {
            m->fired = true;
            return m->inj_err;
        }
    }

    memcpy(m->buf + at, b, n);
    return WVD_OK;
}

static int mem_flush(wvd_source *s)
{
    mem_src *m = s->ctx;

    if (m->lost)
        return WVD_EIO;
    m->flushes++;
    if (m->inj == INJ_FLUSH_AFTER_LOG_ONCE && !m->fired && m->saw_log_write) {
        m->fired = true;
        return m->inj_err;
    }
    if (m->inj == INJ_FLUSH_NTH_ONCE && !m->fired && ++m->seen_nth == m->target_nth) {
        m->fired = true;
        return m->inj_err;
    }
    return WVD_OK;
}

static int mem_resize(wvd_source *s, uint64_t size)
{
    mem_src *m = s->ctx;

    if (m->lost)
        return WVD_EIO;
    if (m->fired)
        m->grows_after_fire++;
    if (m->inj == INJ_GROW_MULTI_ENOSPC && !m->fired && size > s->size + BLOCK_SIZE) {
        m->fired = true;
        return WVD_ENOSPC;
    }
    if (size > m->cap) {
        size_t ncap = m->cap ? m->cap : (size_t)(16 * MIB);

        while (ncap < size)
            ncap *= 2;
        uint8_t *nb = realloc(m->buf, ncap);

        if (!nb)
            return WVD_ENOMEM;
        m->buf = nb;
        m->cap = ncap;
    }
    if (size > s->size)
        memset(m->buf + s->size, 0, (size_t)(size - s->size));
    s->size = size;
    m->grows++;
    return WVD_OK;
}

static int mem_shrink(wvd_source *s, uint64_t size)
{
    mem_src *m = s->ctx;

    if (m->lost)
        return WVD_EIO;
    if (m->inj == INJ_SHRINK_LOST_ONCE && !m->fired) {
        m->fired = true;
        m->lost = true;
        return WVD_EIO;
    }
    if (m->inj == INJ_SHRINK_OPT_ONCE && !m->fired) {
        m->fired = true;
        return m->inj_err;
    }
    if (m->inj == INJ_SHRINK_SHORT_ONCE && !m->fired) {
        m->fired = true;
        if (size > MIB)
            s->size = size - MIB;
        return m->inj_err;
    }
    if (size > s->size)
        return WVD_ECORRUPT;
    s->size = size;
    m->shrinks++;
    return WVD_OK;
}

static void mem_init(mem_src *m)
{
    memset(m, 0, sizeof(*m));
    m->src.ctx = m;
    m->src.read = mem_read;
    m->src.write = mem_write;
    m->src.flush = mem_flush;
    m->src.resize = mem_resize;
    m->src.shrink = mem_shrink;
}

static void mem_free(mem_src *m)
{
    free(m->buf);
    memset(m, 0, sizeof(*m));
}

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, msg); failures++; } \
    else { printf("ok   %s\n", msg); } \
} while (0)

static void fill_pattern(uint8_t *b, size_t n, uint8_t tag)
{
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)(tag + (i >> 9));
}

/* Prepare a fresh 64 MiB dynamic VHDX (2 MiB blocks) with blocks 0 and 1 written and flushed. */
static int setup_seq2(mem_src *m, wvd_image **out)
{
    wvd_options o = { .writable = true };
    uint8_t *buf = malloc(BLOCK_SIZE);
    int r;

    mem_init(m);
    r = wvd_create(&m->src, "vhdx", 64 * MIB, 512);
    if (!r)
        r = wvd_open(&m->src, &o, out);
    if (!r) {
        fill_pattern(buf, BLOCK_SIZE, 0x11);
        r = wvd_write(*out, 0, buf, BLOCK_SIZE);
    }
    if (!r) {
        fill_pattern(buf, BLOCK_SIZE, 0x22);
        r = wvd_write(*out, BLOCK_SIZE, buf, BLOCK_SIZE);
    }
    if (!r)
        r = wvd_flush(*out);
    free(buf);
    return r;
}

static void verify_blocks_0_2(mem_src *m, const char *label, bool check_block2)
{
    wvd_options o = { .writable = true };
    wvd_image *img = NULL;
    uint8_t *got = malloc(BLOCK_SIZE), *want = malloc(BLOCK_SIZE);
    int r = wvd_open(&m->src, &o, &img);

    CHECK(r == WVD_OK, label);
    if (!r) {
        fill_pattern(want, BLOCK_SIZE, 0x11);
        CHECK(wvd_read(img, 0, got, BLOCK_SIZE) == WVD_OK && !memcmp(got, want, BLOCK_SIZE), "reopen block 0 intact");
        fill_pattern(want, BLOCK_SIZE, 0x22);
        CHECK(wvd_read(img, BLOCK_SIZE, got, BLOCK_SIZE) == WVD_OK && !memcmp(got, want, BLOCK_SIZE), "reopen block 1 intact");
        if (check_block2) {
            fill_pattern(want, BLOCK_SIZE, 0x33);
            CHECK(wvd_read(img, 2 * BLOCK_SIZE, got, BLOCK_SIZE) == WVD_OK && !memcmp(got, want, BLOCK_SIZE),
                  "reopen block 2 (0x33) intact");
        }
        wvd_close(img);
    }
    free(got);
    free(want);
}

static void verify_blocks_0_1(mem_src *m, const char *label)
{
    verify_blocks_0_2(m, label, false);
}

/* Case 1: Multi-block grow ENOSPC falls back to single-block grow and succeeds. */
static void test_grow_enospc_fallback(void)
{
    mem_src m;
    wvd_image *img = NULL;
    uint8_t *buf = malloc(BLOCK_SIZE), *got = malloc(BLOCK_SIZE);

    CHECK(setup_seq2(&m, &img) == WVD_OK, "grow fallback: setup");
    mem_reset_counters(&m);
    m.inj = INJ_GROW_MULTI_ENOSPC;
    fill_pattern(buf, BLOCK_SIZE, 0x33);
    int r = wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE);

    CHECK(m.fired && r == WVD_OK && m.grows == 1, "grow fallback: multi ENOSPC falls back to single block and succeeds");
    CHECK(wvd_flush(img) == WVD_OK && wvd_settle(img) == WVD_OK, "grow fallback: flush and settle succeed");
    wvd_close(img);

    wvd_options o = { .writable = false };
    CHECK(wvd_open(&m.src, &o, &img) == WVD_OK, "grow fallback: reopen");
    if (img) {
        CHECK(wvd_read(img, 2 * BLOCK_SIZE, got, BLOCK_SIZE) == WVD_OK && !memcmp(buf, got, BLOCK_SIZE),
              "grow fallback: block 2 reads back");
        wvd_close(img);
    }
    free(buf);
    free(got);
    mem_free(&m);
}

/* Case 2: One-shot metadata failure (log write, post-log flush, BAT write) during multi-block add_payload. */
static void test_meta_oneshot_no_retry(inj_kind kind, int err, const char *name)
{
    mem_src m;
    wvd_image *img = NULL;
    uint8_t *buf = malloc(BLOCK_SIZE);

    CHECK(setup_seq2(&m, &img) == WVD_OK, name);
    mem_reset_counters(&m);
    m.inj = kind;
    m.inj_err = err;
    fill_pattern(buf, BLOCK_SIZE, 0x44);
    int r = wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE);

    CHECK(m.fired && r == err, "meta oneshot: original write returns injected error");
    CHECK(m.grows == 1 && m.grows_after_fire == 0 && m.meta_writes_after_fire == 0,
          "meta oneshot: no retry grow or metadata commit after failure");
    CHECK(img->failed == err, "meta oneshot: img->failed latches first error");
    CHECK(wvd_write(img, 0, buf, 512) == err, "meta oneshot: subsequent write retains first error");
    CHECK(wvd_flush(img) == err, "meta oneshot: subsequent flush retains first error");
    wvd_close(img);

    mem_reset_counters(&m);
    verify_blocks_0_1(&m, "meta oneshot: reopen recovers cleanly with prior flushed data");
    free(buf);
    mem_free(&m);
}

/* Snapshot a dirty VHDX image that has ahead-allocated zero blocks at EOF (blocks 2..3 allocated, only block 2 written). */
static void make_dirty_ahead_snapshot(mem_src *snap)
{
    mem_src m;
    wvd_image *img = NULL;
    uint8_t *buf = malloc(BLOCK_SIZE);

    CHECK(setup_seq2(&m, &img) == WVD_OK, "snapshot: setup");
    fill_pattern(buf, BLOCK_SIZE, 0x33);
    /* Block 2 triggers count=2 (blocks 2 and 3 allocated; block 3 stays zero & in ahead[]). */
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "snapshot: write block 2 (allocates 2 & 3)");
    CHECK(wvd_flush(img) == WVD_OK, "snapshot: flush");

    /* Copy raw bytes BEFORE wvd_close so the log header is still dirty and block 3 is still allocated & zero. */
    mem_init(snap);
    snap->buf = malloc((size_t)m.src.size);
    memcpy(snap->buf, m.buf, (size_t)m.src.size);
    snap->cap = (size_t)m.src.size;
    snap->src.size = m.src.size;

    wvd_close(img);
    free(buf);
    mem_free(&m);
}

static void clone_mem(const mem_src *src, mem_src *dst)
{
    mem_init(dst);
    dst->buf = malloc((size_t)src->src.size);
    memcpy(dst->buf, src->buf, (size_t)src->src.size);
    dst->cap = (size_t)src->src.size;
    dst->src.size = src->src.size;
}

/* Case 3: Dirty reopen (reclaim_ahead) one-shot failures inside cut_behind_end. */
static void test_reclaim_oneshot_failures(void)
{
    mem_src snap;
    make_dirty_ahead_snapshot(&snap);

    /*
     * First do a clean probe reopen to count exact header writes and flushes during dirty reopen:
     * apply_log: put_header (flush, hdr write, flush) -> hdr #1, flushes #1,#2
     * reclaim_ahead -> release_ahead -> vhdx_set_items:
     *   begin_writing -> mark_changed put_header (fl #3, hdr #2, fl #4) + log guid put_header (fl #5, hdr #3, fl #6)
     *   log_commit (fl #7, log write, fl #8, bat write)
     * cut_behind_end:
     *   end_log -> put_header (fl #9, hdr #4, fl #10)
     *   pre-shrink wvd_meta_flush (fl #11)
     *   wvd_src_shrink
     */
    mem_src probe;
    clone_mem(&snap, &probe);
    wvd_options o = { .writable = true };
    wvd_image *img = NULL;
    CHECK(wvd_open(&probe.src, &o, &img) == WVD_OK, "reclaim probe: clean dirty reopen succeeds");
    uint32_t total_hdr = probe.header_writes, total_fl = probe.flushes;
    CHECK(probe.shrinks == 1 && total_hdr >= 4 && total_fl >= 11, "reclaim probe: shrank unused ahead block");
    if (img)
        wvd_close(img);
    mem_free(&probe);

    /* Fail cut_behind_end's header write (last header write = total_hdr) */
    mem_src c1;
    clone_mem(&snap, &c1);
    c1.inj = INJ_WRITE_HEADER_NTH_ONCE;
    c1.inj_err = WVD_EIO;
    c1.target_nth = total_hdr;
    img = NULL;
    int r = wvd_open(&c1.src, &o, &img);
    CHECK(c1.fired && r == WVD_EIO && !img && c1.shrinks == 0,
          "reclaim oneshot: header clear failure fails wvd_open and skips shrink");
    mem_reset_counters(&c1);
    verify_blocks_0_2(&c1, "reclaim oneshot: next reopen recovers after header clear failure", true);
    mem_free(&c1);

    /* Fail each of the last 3 flushes: pre-header flush (total_fl-2), post-header flush (total_fl-1), pre-shrink flush (total_fl) */
    const char *labels[3] = {
        "reclaim oneshot: pre-header flush failure fails wvd_open without shrink",
        "reclaim oneshot: post-header flush failure fails wvd_open without shrink",
        "reclaim oneshot: pre-shrink flush failure fails wvd_open without shrink",
    };
    for (int k = 0; k < 3; k++) {
        mem_src ck;
        clone_mem(&snap, &ck);
        ck.inj = INJ_FLUSH_NTH_ONCE;
        ck.inj_err = WVD_EIO;
        ck.target_nth = total_fl - 2 + (uint32_t)k;
        img = NULL;
        r = wvd_open(&ck.src, &o, &img);
        CHECK(ck.fired && r == WVD_EIO && !img && ck.shrinks == 0, labels[k]);
        mem_reset_counters(&ck);
        verify_blocks_0_2(&ck, "reclaim oneshot: next reopen recovers after flush failure", true);
        mem_free(&ck);
    }

    /* Lost mapping during shrink in reclaim_ahead */
    mem_src cl;
    clone_mem(&snap, &cl);
    cl.inj = INJ_SHRINK_LOST_ONCE;
    img = NULL;
    r = wvd_open(&cl.src, &o, &img);
    CHECK(cl.fired && r == WVD_EIO && !img, "reclaim oneshot: lost mapping on shrink fails wvd_open");
    mem_free(&cl);

    /* Real one-shot EIO on shrink followed by healthy flush must NOT be masked */
    mem_src ce;
    clone_mem(&snap, &ce);
    ce.inj = INJ_SHRINK_OPT_ONCE;
    ce.inj_err = WVD_EIO;
    img = NULL;
    r = wvd_open(&ce.src, &o, &img);
    CHECK(ce.fired && r == WVD_EIO && !img,
          "reclaim oneshot: shrink EIO with healthy subsequent flush still fails wvd_open");
    mem_reset_counters(&ce);
    verify_blocks_0_2(&ce, "reclaim oneshot: next reopen intact after shrink EIO", true);
    mem_free(&ce);

    /* Re-checked size shorter than end must fail wvd_open */
    mem_src cs;
    clone_mem(&snap, &cs);
    cs.inj = INJ_SHRINK_SHORT_ONCE;
    cs.inj_err = WVD_OK;
    img = NULL;
    r = wvd_open(&cs.src, &o, &img);
    CHECK(cs.fired && r == WVD_ECORRUPT && !img,
          "reclaim oneshot: shrink leaving size < end fails wvd_open with ECORRUPT");
    mem_free(&cs);

    /* Optional shrink refusal (EUNSUPP) with intact mapping in reclaim_ahead */
    mem_src co;
    clone_mem(&snap, &co);
    co.inj = INJ_SHRINK_OPT_ONCE;
    co.inj_err = WVD_EUNSUPP;
    img = NULL;
    r = wvd_open(&co.src, &o, &img);
    CHECK(co.fired && r == WVD_OK && img && img->failed == 0 && co.src.size == snap.src.size,
          "reclaim oneshot: optional EUNSUPP shrink with intact mapping succeeds");
    if (img)
        wvd_close(img);
    mem_free(&co);

    mem_free(&snap);
}

/* Case 4, 5, 6, 7: settle final flush failure, settle lost mapping, settle optional shrink failure, close single header write. */
static void test_settle_and_close(void)
{
    uint8_t *buf = malloc(BLOCK_SIZE);

    fill_pattern(buf, BLOCK_SIZE, 0x55);

    /* Probe settle flush count */
    mem_src m;
    wvd_image *img = NULL;
    CHECK(setup_seq2(&m, &img) == WVD_OK, "settle probe: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "settle probe: write block 2");
    mem_reset_counters(&m);
    CHECK(wvd_settle(img) == WVD_OK && m.shrinks == 1, "settle probe: clean settle shrinks");
    uint32_t settle_flushes = m.flushes;
    wvd_close(img);
    mem_free(&m);

    /* Fail the very last flush inside settle -> cut_behind_end */
    CHECK(setup_seq2(&m, &img) == WVD_OK, "settle final flush: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "settle final flush: write block 2");
    mem_reset_counters(&m);
    m.inj = INJ_FLUSH_NTH_ONCE;
    m.inj_err = WVD_EIO;
    m.target_nth = settle_flushes;
    int r = wvd_settle(img);
    CHECK(m.fired && r == WVD_EIO && img->failed == WVD_EIO && m.shrinks == 0,
          "settle final flush: propagates EIO, latches img->failed, skips shrink");
    CHECK(wvd_flush(img) == WVD_EIO, "settle final flush: subsequent flush returns latched EIO");
    wvd_close(img);
    mem_reset_counters(&m);
    verify_blocks_0_1(&m, "settle final flush: reopen intact");
    mem_free(&m);

    /* Settle with lost mapping during shrink */
    CHECK(setup_seq2(&m, &img) == WVD_OK, "settle lost shrink: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "settle lost shrink: write block 2");
    mem_reset_counters(&m);
    m.inj = INJ_SHRINK_LOST_ONCE;
    r = wvd_settle(img);
    CHECK(m.fired && r == WVD_EIO && img->failed == WVD_EIO,
          "settle lost shrink: propagates EIO and latches img->failed");
    wvd_close(img);
    mem_free(&m);

    /* Settle with real one-shot shrink EIO while subsequent flush succeeds: must fail and latch */
    CHECK(setup_seq2(&m, &img) == WVD_OK, "settle shrink EIO: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "settle shrink EIO: write block 2");
    mem_reset_counters(&m);
    m.inj = INJ_SHRINK_OPT_ONCE;
    m.inj_err = WVD_EIO;
    r = wvd_settle(img);
    CHECK(m.fired && r == WVD_EIO && img->failed == WVD_EIO,
          "settle shrink EIO: propagates EIO and latches img->failed even when flush would succeed");
    CHECK(wvd_flush(img) == WVD_EIO, "settle shrink EIO: subsequent flush returns latched EIO");
    wvd_close(img);
    mem_free(&m);

    /* Settle when shrink leaves size < end (both OK and EUNSUPP): must fail and latch */
    CHECK(setup_seq2(&m, &img) == WVD_OK, "settle short shrink: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "settle short shrink: write block 2");
    mem_reset_counters(&m);
    m.inj = INJ_SHRINK_SHORT_ONCE;
    m.inj_err = WVD_OK;
    r = wvd_settle(img);
    CHECK(m.fired && r == WVD_ECORRUPT && img->failed == WVD_ECORRUPT,
          "settle short shrink: size < end fails wvd_settle and latches ECORRUPT");
    wvd_close(img);
    mem_free(&m);

    /* Settle with optional shrink refusal (EUNSUPP) while mapping stays intact */
    CHECK(setup_seq2(&m, &img) == WVD_OK, "settle opt shrink: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "settle opt shrink: write block 2");
    uint64_t size_before = m.src.size;
    mem_reset_counters(&m);
    m.inj = INJ_SHRINK_OPT_ONCE;
    m.inj_err = WVD_EUNSUPP;
    r = wvd_settle(img);
    CHECK(m.fired && r == WVD_OK && img->failed == 0 && m.src.size == size_before,
          "settle opt shrink: returns OK with intact mapping when shrink declines");
    CHECK(wvd_write(img, 0, buf, 512) == WVD_OK && wvd_flush(img) == WVD_OK,
          "settle opt shrink: image remains writable and flushable");
    wvd_close(img);
    mem_free(&m);

    /* vhdx_close with unreleased ahead blocks writes clean header only once */
    CHECK(setup_seq2(&m, &img) == WVD_OK, "close single header: setup");
    CHECK(wvd_write(img, 2 * BLOCK_SIZE, buf, BLOCK_SIZE) == WVD_OK, "close single header: write block 2");
    mem_reset_counters(&m);
    wvd_close(img);
    CHECK(m.header_writes == 1 && m.shrinks == 1,
          "close single header: clears log header once and shrinks tail");
    mem_free(&m);

    free(buf);
}

/* Case 8: Real fs.c find_again failure (f->lost = true) during shrink inside wvd_settle, on an ext4 partition image. */
typedef struct fs_dev {
    wvd_source src;
    int fd;
    bool counting;
    bool armed;
    uint32_t writes;
    uint32_t target_writes;
    bool fired;
} fs_dev;

static int fdev_read(wvd_source *s, uint64_t at, void *b, size_t n)
{
    fs_dev *d = s->ctx;

    if (d->armed && !d->fired && d->writes >= d->target_writes) {
        d->fired = true;
        return WVD_EIO;
    }
    return pread(d->fd, b, n, (off_t)at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int fdev_write(wvd_source *s, uint64_t at, const void *b, size_t n)
{
    fs_dev *d = s->ctx;

    if (d->counting || d->armed)
        d->writes++;
    return pwrite(d->fd, b, n, (off_t)at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int fdev_flush(wvd_source *s)
{
    (void)s;
    return WVD_OK;
}

static int run_ext4_settle(const char *path, bool probe, uint32_t target_writes, uint32_t *out_writes, bool *out_fired)
{
    fs_dev dev = { 0 };
    void *shared = NULL;
    wvd_source *file = NULL;
    wvd_image *img = NULL;
    uint8_t *buf = malloc(BLOCK_SIZE);
    int res = WVD_EIO;

    dev.fd = open(path, O_RDWR);
    if (dev.fd < 0) {
        free(buf);
        return WVD_EIO;
    }
    dev.src.ctx = &dev;
    dev.src.size = (uint64_t)lseek(dev.fd, 0, SEEK_END);
    dev.src.shared = &shared;
    dev.src.read = fdev_read;
    dev.src.write = fdev_write;
    dev.src.flush = fdev_flush;

    wvd_options o = { .writable = true };
    if (wvd_fs_open_file(&dev.src, NULL, "/test.vhdx", true, &file) == WVD_OK &&
        wvd_open(file, &o, &img) == WVD_OK) {
        int r = WVD_OK;

        for (uint64_t b = 0; !r && b <= 2; b++) {
            fill_pattern(buf, BLOCK_SIZE, (uint8_t)(0x61 + b));
            r = wvd_write(img, b * BLOCK_SIZE, buf, BLOCK_SIZE);
        }
        if (!r)
            r = wvd_flush(img);
        if (!r) {
            dev.writes = 0;
            dev.fired = false;
            if (probe) {
                dev.counting = true;
                res = wvd_settle(img);
                dev.counting = false;
                if (out_writes)
                    *out_writes = dev.writes;
            } else {
                dev.target_writes = target_writes;
                dev.armed = true;
                res = wvd_settle(img);
                dev.armed = false;
                if (out_fired)
                    *out_fired = dev.fired;
                CHECK(res == WVD_EIO && img->failed == WVD_EIO,
                      "real fs lost: one-shot read EIO in find_again sets f->lost, fails wvd_settle, latches img->failed");
                CHECK(wvd_flush(img) == WVD_EIO, "real fs lost: subsequent flush stays failed after dev recovers");
            }
        }
        wvd_close(img);
        file->close(file);
    }
    close(dev.fd);
    free(buf);
    return res;
}

static void test_real_fs_lost_on_shrink(const char *ext4_probe_path, const char *ext4_trig_path)
{
    uint32_t settle_writes = 0;
    bool fired = false;

    CHECK(run_ext4_settle(ext4_probe_path, true, 0, &settle_writes, NULL) == WVD_OK && settle_writes > 0,
          "real fs lost: clean probe settle on ext4");
    (void)run_ext4_settle(ext4_trig_path, false, settle_writes, NULL, &fired);
    CHECK(fired, "real fs lost: one-shot read failure fired in find_again after shrink");
}

int main(int argc, char **argv)
{
    test_grow_enospc_fallback();
    test_meta_oneshot_no_retry(INJ_WRITE_LOG_ONCE, WVD_ENOSPC, "oneshot log write ENOSPC");
    test_meta_oneshot_no_retry(INJ_FLUSH_AFTER_LOG_ONCE, WVD_ENOSPC, "oneshot post-log flush ENOSPC");
    test_meta_oneshot_no_retry(INJ_FLUSH_AFTER_LOG_ONCE, WVD_EIO, "oneshot post-log flush EIO");
    test_meta_oneshot_no_retry(INJ_WRITE_BAT_ONCE, WVD_ENOSPC, "oneshot BAT write ENOSPC");
    test_reclaim_oneshot_failures();
    test_settle_and_close();
    if (argc < 3) {
        fprintf(stderr, "usage: %s EXT4_PROBE_IMG EXT4_TRIG_IMG\n", argv[0]);
        return 2;
    }
    test_real_fs_lost_on_shrink(argv[1], argv[2]);
    printf("vhdx_oneshot: %s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
