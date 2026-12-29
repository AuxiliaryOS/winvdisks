/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * compact_steps image blocks writes [drops]: an image with a large table gets a sector in each of `blocks` blocks spread over the
 * disk, `drops` (else twenty) of the first ones are discarded, and the image is made smaller step by step. writes: so many sectors
 * are written to other blocks between any two steps, or with -n one such sector every n steps. Says how long the longest step took,
 * how much of the file has no block afterwards, and reads back everything that was not discarded. Then, with no more writes, 100
 * times what the disk thread does when it is quiet: a run when enough is given up (64 MiB, as shortly after a run). Says how many
 * runs began and after which of the 100 the last one did. COLD=1: the host forgets the file before each step, so it reads it again.
 */
#define main wvdtest_main
#include "wvdtest.c"
#undef main
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

const char *__asan_default_options(void) { return "detect_leaks=0"; }

static double seconds(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

/* Each sector says where it belongs and which write made it, all through: a block at a wrong place cannot pass. */
static void fill_sector(uint8_t *s, uint64_t at, uint64_t write)
{
    for (int i = 0; i < 512; i += 16) {
        wr_le64(s + i, at ^ 0x5EC70A5EC70A5EC7ull);
        wr_le64(s + i + 8, write * 0x9E3779B97F4A7C15ull);
    }
}

int main(int argc, char **argv)
{
    static uint8_t sector[512], back[512];
    wvd_options opts = { .writable = true };
    static uint64_t extra[1 << 20], extra_write[1 << 20];
    uint64_t stride, blocks, i, extras = 0, seed = 1, wrong = 0, steps = 0, longest_at = 0, block;
    int writes;
    uint64_t drops, repeats = 0;
    double longest = 0, total = 0;
    long most_held = 0;
    wvd_source *src;
    wvd_image *img;
    wvd_info info;
    bool more = true;

    CHECK(argc == 4 || argc == 5);
    arg_writable = true;
    src = file_open(argv[1]);
    CHECK(src);
    must(wvd_open(src, &opts, &img));
    wvd_get_info(img, &info);
    blocks = strtoull(argv[2], NULL, 0);
    writes = atoi(argv[3]);
    drops = argc == 5 ? strtoull(argv[4], NULL, 0) : 20;
    CHECK(drops < blocks);
    block = info.block_size;            /* what a discard has to cover for a block to go */
    stride = info.size / block / blocks;
    CHECK(stride > 1);
    for (i = 0; i < blocks; i++) {
        fill_sector(sector, i * stride * block, i + 1);
        must(wvd_write(img, i * stride * block, sector, 512));
    }
    must(wvd_flush(img));
    for (i = 0; i < drops; i++)
        must(wvd_discard(img, i * stride * block, block));
    while (more) {
        double from, took;
        int r;

        if (getenv("COLD")) {
            FILE *f = ((file_src *)src->ctx)->f;

            CHECK(!fflush(f) && !fdatasync(fileno(f)) && !posix_fadvise(fileno(f), 0, 0, POSIX_FADV_DONTNEED));
        }
        from = seconds();
        r = wvd_compact(img, &more);
        took = seconds() - from;
        must(r);
        most_held = live > most_held ? live : most_held;
        total += took;
        steps++;
        if (took > longest) {
            longest = took;
            longest_at = steps;
        }
        const int now = writes >= 0 ? writes : steps % (uint64_t)-writes == 0;

        for (int w = 0; w < now && extras < WVD_ARRAY_SIZE(extra); w++) {
            /* A block that nothing was written to yet, anywhere on the disk. */
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            uint64_t at = (seed >> 20) % (info.size / block);

            if (at % stride == 0)
                at++;
            fill_sector(sector, at * block, blocks + extras + 1);
            must(wvd_write(img, at * block, sector, 512));
            extra_write[extras] = blocks + extras + 1;
            extra[extras++] = at * block;
            /* A place written twice has what was written last. */
            bool again = false;

            for (uint64_t k = 0; k + 1 < extras; k++)
                if (extra[k] == at * block) {
                    extra_write[k] = extra_write[extras - 1];
                    again = true;
                }
            repeats += again;           /* such a write adds no block */
        }
    }
    must(wvd_flush(img));
    printf("after the first run %llu MiB of the file have no block\n",
           (unsigned long long)((src->size - (blocks - drops + extras - repeats) * block) >> 20));
    {
        unsigned runs = 0, last_at = 0;

        for (unsigned turn = 1; turn <= 100; turn++) {
            if (wvd_discarded(img) < 64ull << 20)
                continue;
            runs++;
            last_at = turn;
            more = true;
            while (more)
                must(wvd_compact(img, &more));
        }
        printf("quiet: %u runs began, the last at turn %u of 100\n", runs, last_at);
    }
    must(wvd_flush(img));
    wvd_close(img);
    /* Closed, so that what is read back is what is in the file. */
    file_close(src);
    src = file_open(argv[1]);
    CHECK(src);
    must(wvd_open(src, &opts, &img));
    for (i = drops; i < blocks; i++) {
        fill_sector(sector, i * stride * block, i + 1);
        must(wvd_read(img, i * stride * block, back, 512));
        wrong += memcmp(sector, back, 512) != 0;
    }
    for (i = 0; i < extras; i++) {
        fill_sector(sector, extra[i], extra_write[i]);
        must(wvd_read(img, extra[i], back, 512));
        wrong += memcmp(sector, back, 512) != 0;
    }
    printf("%llu steps, longest %.1f ms (step %llu), all %.1f ms, %llu sectors written meanwhile, %llu wrong, the file has %llu MiB\n",
           (unsigned long long)steps, longest * 1e3, (unsigned long long)longest_at, total * 1e3, (unsigned long long)extras,
           (unsigned long long)wrong, (unsigned long long)(src->size >> 20));
    printf("%llu MiB of the file are beyond the %llu blocks that have data\n",
           (unsigned long long)((src->size - (blocks - drops + extras - repeats) * block) >> 20),
           (unsigned long long)(blocks - drops + extras - repeats));
    wvd_close(img);
    file_close(src);
    /* What the library took with wvd_alloc and still has: at most between two steps, and after closing. */
    printf("allocations held: %ld at most, %ld at the end\n", most_held, live);
    return wrong != 0 || live != 0;
}
