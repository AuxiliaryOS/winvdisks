/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * trim_fixed partition path before offset length [offset length]...: opens the image at path for writing, writes to it once, saves
 * the partition as it is then to the file before, discards the ranges, asks for the image to be made smaller, and closes it. What
 * is discarded reads as 0xDD afterwards. Says what opening writes, and how many writes there are other than by a discard after
 * the partition was saved.
 */
#define main wvdtest_main
#include "wvdtest.c"
#undef main

static bool discarding, opening;
static uint64_t writes, discarded;
static int (*real_write)(wvd_source *src, uint64_t offset, const void *buf, size_t len);
static int (*real_discard)(wvd_source *src, uint64_t offset, uint64_t len);

static int part_write(wvd_source *src, uint64_t offset, const void *buf, size_t len)
{
    writes += !discarding;
    if (opening) {
        uint8_t *was = malloc(len);
        size_t n = 0;

        CHECK(was && !src->read(src, offset, was, len));
        for (size_t i = 0; i < len; i++)
            n += was[i] != ((const uint8_t *)buf)[i];
        printf("opening writes %zu bytes at %llu, %zu of them new\n", len, (unsigned long long)offset, n);
        free(was);
    }
    return real_write(src, offset, buf, len);
}

/* As the driver on Windows does it: only the blocks of 4 KiB that lie within the range as a whole. */
static int part_discard(wvd_source *src, uint64_t offset, uint64_t len)
{
    const uint64_t from = (offset + 4095) & ~4095ull, to = (offset + len) & ~4095ull;
    int r;

    if (from >= to)
        return WVD_OK;
    discarded += to - from;
    discarding = true;
    r = real_discard(src, from, to - from);
    discarding = false;
    return r;
}

static void save_partition(wvd_source *part, const char *path)
{
    static uint8_t buf[1u << 20];
    FILE *f = fopen(path, "wb");

    CHECK(f);
    for (uint64_t at = 0; at < part->size; at += sizeof(buf)) {
        const size_t n = (size_t)WVD_MIN(part->size - at, (uint64_t)sizeof(buf));

        CHECK(!part->read(part, at, buf, n) && fwrite(buf, 1, n, f) == n);
    }
    CHECK(!fclose(f));
}

int main(int argc, char **argv)
{
    wvd_options opts = { .writable = true };
    wvd_source *part, *file;
    wvd_image *img;
    static uint8_t sector[4096];
    bool more = true;

    CHECK(argc >= 6 && !(argc % 2));
    arg_writable = true;
    part = file_open(argv[1]);
    CHECK(part);
    real_write = part->write;
    real_discard = part->discard;
    part->write = part_write;
    part->discard = part_discard;
    if (strstr(argv[2], ".raw"))
        opts.format = "raw";            /* never guessed for writing */
    opening = true;
    CHECK(!wvd_fs_open_file(part, NULL, argv[2], true, &file));
    CHECK(!wvd_open(file, &opts, &img));
    opening = false;
    /* The first write changes the headers of a VHDX, and before it, nothing that is discarded reaches the partition. */
    CHECK(!wvd_read(img, 0, sector, sizeof(sector)) && !wvd_write(img, 0, sector, sizeof(sector)) && !wvd_flush(img));
    writes = 0;
    save_partition(part, argv[3]);
    for (int i = 4; i < argc; i += 2)
        CHECK(!wvd_discard(img, strtoull(argv[i], NULL, 0), strtoull(argv[i + 1], NULL, 0)));
    while (more)
        CHECK(!wvd_compact(img, &more));
    CHECK(!wvd_flush(img));
    wvd_close(img);
    file->close(file);                  /* and the partition */
    printf("other writes: %llu\ndiscarded: %llu\n", (unsigned long long)writes, (unsigned long long)discarded);
    return 0;
}
