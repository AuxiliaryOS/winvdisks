/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * incr PARTITION PATH grow|check STEPS STEP_MIB DONE [N]: a file that grows while it is open.
 * grow: each step makes it STEP_MIB longer, writes what is new, writes some blocks that were there (holes among them) anew
 * and flushes; the number of the step goes to DONE. With N, the device takes no write after the Nth from the first step on.
 * At the end it is closed, opened again and compared block for block. check: opens it and compares what the steps in DONE
 * have flushed. Every block holds a pattern of its number and of the step that wrote it last.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "wvd.h"
#include "wvd_fs.h"

#define BLOCK 4096u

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

static int fd;
static uint64_t writes, reads, write_limit = UINT64_MAX;

/*
 * How often the range that is new was proved alone, and how often a second, smaller attempt was made: counted by test
 * builds of core/fs.c that have the two lines for it (incr.sh says which); else they stay 0.
 */
unsigned wvd_remap_narrow, wvd_remap_retry;

static int rd(wvd_source *s, uint64_t at, void *b, size_t n)
{
    (void)s;
    reads++;
    return pread(fd, b, n, at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int wr(wvd_source *s, uint64_t at, const void *b, size_t n)
{
    (void)s;
    if (writes >= write_limit)
        return WVD_EIO;
    writes++;
    return pwrite(fd, b, n, at) == (ssize_t)n ? WVD_OK : WVD_EIO;
}

static int fl(wvd_source *s)
{
    (void)s;
    return writes >= write_limit ? WVD_EIO : WVD_OK;
}

static uint32_t mix(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ x >> 16;
}

/* gen[i]: the step that wrote block i last; 0: what was there before the first step (not compared then, but kept) */
static void pattern(uint8_t *b, uint64_t block, uint32_t step)
{
    for (uint32_t i = 0; i < BLOCK; i += 4) {
        uint32_t v = mix((uint32_t)block * 1021u + i + step * 7919u + 1);

        memcpy(b + i, &v, 4);
    }
}

#define MUST(x) do { int r_ = (x); if (r_) { fprintf(stderr, "line %d: %s\n", __LINE__, wvd_strerror(r_)); exit(2); } } while (0)

int main(int argc, char **argv)
{
    wvd_source dev = { .read = rd, .write = wr, .flush = fl };
    wvd_source *file = NULL;
    void *files = NULL;
    static uint8_t buf[BLOCK], want[BLOCK];

    if (argc < 7 || (fd = open(argv[1], O_RDWR)) < 0)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);                   /* in order with what the writer traces to stderr */
    dev.size = lseek(fd, 0, SEEK_END);
    /* a caller without the list of open files: the cleaner does not know about ours, and the whole file has to be proved */
    const bool noshared = getenv("INCR_NOSHARED") != NULL;
    const bool spare = getenv("INCR_SPARE") != NULL;           /* growths ask for more than they need, then for less */

    dev.shared = noshared ? NULL : (void *)&files;
    const bool check = !strcmp(argv[3], "check");
    const bool more = !strcmp(argv[3], "more");        /* goes on where DONE says an earlier run stopped */
    const uint32_t steps = atoi(argv[4]);
    const uint64_t step = (uint64_t)atoi(argv[5]) << 20;
    uint32_t done = 0;
    uint64_t start = 0;
    FILE *d = fopen(argv[6], "r");

    if (d) {
        unsigned long long s = 0;

        if (fscanf(d, "%llu %u", &s, &done) == 2)
            start = s;
        fclose(d);
    }
    MUST(wvd_fs_open_file(&dev, NULL, argv[2], true, &file));
    if (!check && !more) {
        start = file->size;
        done = 0;
    }
    const uint32_t made = more ? done : 0;              /* steps that are not to be made again */
    const uint64_t most = (start + steps * step) / BLOCK;
    uint16_t *gen = calloc(most, sizeof(*gen));
    uint8_t *old = malloc(start);           /* what was there: blocks that no step writes must stay so */

    if (!gen || !old)
        return 2;
    if (!check && !more) {
        for (uint64_t at = 0; at < start; at += BLOCK)
            MUST(file->read(file, at, old + at, BLOCK));
        FILE *o = fopen("before.bin", "w");

        if (!o || fwrite(old, 1, start, o) != start || fclose(o))
            return 2;
        o = fopen(argv[6], "w");
        fprintf(o, "%llu 0\n", (unsigned long long)start);
        fclose(o);
    } else {
        FILE *o = fopen("before.bin", "r");

        if (!o || fread(old, 1, start, o) != start)
            return 2;
        fclose(o);
    }
    if (argc > 7)
        write_limit = writes + strtoull(argv[7], NULL, 0);
    const uint64_t base = writes;           /* N of the command line and what is printed of writes count from here */
    uint32_t bad_path = 0;

    if (!check && !more && getenv("INCR_FILL_END")) {
        /* a write into the hole at the very end: what is filled ends where the file does */
        const uint64_t last = file->size / BLOCK - 1;
        const unsigned was = wvd_remap_narrow;

        pattern(buf, last, 1);
        MUST(file->write(file, last * BLOCK, buf, BLOCK));
        MUST(file->flush(file));
        gen[last] = 1;
        printf("fill at the end: narrow %u\n", wvd_remap_narrow - was);
        bad_path += wvd_remap_narrow - was != (noshared ? 0u : 1u);
    }

    for (uint32_t k = 1; k <= (check ? done : steps); k++) {
        const uint64_t from = start + (k - 1) * step, to = start + k * step;
        uint64_t before = reads;
        int r = WVD_OK;
        const bool only_mark = check || k <= made;

        if (!only_mark) {
            printf("begin %u\n", k);
            const uint64_t first = writes - base;

            if (spare)
                file->unused(file, file->size);
            const unsigned narrow = wvd_remap_narrow, retry = wvd_remap_retry;

            r = file->resize(file, to);
            fprintf(stdout, "resize %u writes %llu %llu\n", k, (unsigned long long)first, (unsigned long long)(writes - base));
            fprintf(stdout, "step %u: resize %s, %llu reads, size %llu MiB, narrow %u retry %u\n", k, wvd_strerror(r),
                    (unsigned long long)(reads - before), (unsigned long long)(file->size >> 20), wvd_remap_narrow - narrow,
                    wvd_remap_retry - retry);
            /* narrow exactly where the growth worked at once and the file is in the list */
            if (!r && getenv("INCR_COUNT"))
                bad_path += wvd_remap_narrow - narrow != (noshared || wvd_remap_retry != retry ? 0u : 1u);
            if (noshared || wvd_remap_retry != retry)
                bad_path += wvd_remap_narrow != narrow;
        }
        /* what is new, then 64 blocks of what was there, some of them in holes */
        for (uint64_t n = 0; !r && n < step / BLOCK + 64; n++) {
            const uint64_t block = n < step / BLOCK ? from / BLOCK + n : mix(k * 65537u + (uint32_t)n) % (from / BLOCK);

            gen[block] = (uint16_t)k;
            if (!only_mark) {
                pattern(buf, block, k);
                r = file->write(file, block * BLOCK, buf, BLOCK);
            }
        }
        if (only_mark)
            continue;
        if (!r)
            r = file->flush(file);
        if (r) {
            printf("step %u: stopped: %s after %llu writes\n", k, wvd_strerror(r), (unsigned long long)writes);
            break;
        }
        done = k;
        FILE *o = fopen(argv[6], "w");

        fprintf(o, "%llu %u\n", (unsigned long long)start, done);
        fclose(o);
    }
    printf("writes %llu\n", (unsigned long long)writes);
    file->close(file);
    if (argc > 7) {
        free(gen);
        free(old);
        return 0;                           /* cut: the next run checks */
    }
    MUST(wvd_fs_open_file(&dev, NULL, argv[2], true, &file));
    const uint64_t length = (start + done * step) / BLOCK;
    uint64_t bad = 0, first = 0;

    if (file->size < length * BLOCK) {
        printf("FAIL size %llu MiB, %llu MiB were made\n", (unsigned long long)(file->size >> 20), (unsigned long long)(length * BLOCK >> 20));
        exit(1);
    }
    for (uint64_t i = 0; i < length; i++) {
        /* A step after the last whole one may have written some blocks already: either is right for those. */
        uint32_t later = 0;

        MUST(file->read(file, i * BLOCK, buf, BLOCK));
        if (gen[i])
            pattern(want, i, gen[i]);
        else if (i < start / BLOCK)
            memcpy(want, old + i * BLOCK, BLOCK);
        else
            memset(want, 0, BLOCK);
        if (memcmp(buf, want, BLOCK)) {
            if (check && done < steps) {
                pattern(want, i, done + 1);
                later = !memcmp(buf, want, BLOCK);
            }
            if (!later && !bad++)
                first = i;
        }
    }
    file->close(file);
    free(gen);
    free(old);
    printf("%s %llu of %llu blocks differ%s%llu, %u steps\n", bad ? "FAIL" : "ok", (unsigned long long)bad,
           (unsigned long long)length, bad ? ", the first is " : ": ", (unsigned long long)first, done);
    if (getenv("INCR_COUNT")) {
        printf("narrow proofs %u, second attempts %u, wrong path %u times\n", wvd_remap_narrow, wvd_remap_retry, bad_path);
        if (getenv("INCR_SPARE") && !wvd_remap_retry)
            bad_path++;                     /* the case that this run is for did not happen */
    }
    return bad != 0 || bad_path != 0;
}
