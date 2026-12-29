/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vhdx_log make FILE: leaves a dynamic VHDX that was closed cleanly as one that was not. One sector of its block allocation
 * table goes into the log, as a valid entry that is still to be replayed, and is zeros in its place. Without the replay the
 * blocks in it read as zeros; with it the disk is what it was.
 * vhdx_log show FILE: whether there is a log to replay, and the checksum of the whole table. After the replay it has to be the
 * one that make printed, and there is no log any more.
 *
 * Only for a copy that is made for this. Runs on Linux and Android (static), little endian, and needs nothing else:
 *     aarch64-linux-gnu-gcc -std=gnu2x -O2 -Wall -Wextra -static -o vhdx_log vhdx_log.c
 *
 * The order is that of a writer which lost its power: the entry, the headers that name the log, then the table. Stopped
 * anywhere in between, the file is a valid image with the same contents.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECTOR 4096
#define HEADER_1 (64 << 10)
#define HEADER_2 (128 << 10)
#define REGIONS_1 (192 << 10)
#define REGIONS_2 (256 << 10)
#define REGIONS_SIZE (64 << 10)
#define TABLE_MOST (64 << 20)

typedef struct image {
    int fd;
    uint8_t header[2][SECTOR];
    bool valid[2];
    int now;                            /* the header that counts */
    uint64_t log, table;
    uint32_t log_size, table_size;
} image;

static const uint8_t table_guid[16] = {
    0x66, 0x77, 0xc2, 0x2d, 0x23, 0xf6, 0x00, 0x42, 0x9d, 0x64, 0x11, 0x5e, 0x9b, 0xfd, 0x4a, 0x08
};

static void die(const char *what)
{
    if (errno)
        fprintf(stderr, "vhdx_log: %s: %s\n", what, strerror(errno));
    else
        fprintf(stderr, "vhdx_log: %s\n", what);
    exit(1);
}

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static uint32_t crc32c(const uint8_t *p, size_t n)
{
    uint32_t c = ~0u;

    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = c >> 1 ^ (c & 1 ? 0x82f63b78u : 0);
    }
    return ~c;
}

/* Of size bytes whose checksum is at 4 */
static uint32_t checksum(uint8_t *raw, size_t size)
{
    uint32_t was = get32(raw + 4), sum;

    put32(raw + 4, 0);
    sum = crc32c(raw, size);
    put32(raw + 4, was);
    return sum;
}

static void read_at(int fd, void *data, size_t size, uint64_t at)
{
    for (size_t done = 0; done < size;) {
        ssize_t n = pread(fd, (uint8_t *)data + done, size - done, (off_t)(at + done));

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (!n)
                errno = 0;
            die(n ? "read" : "the file is too short");
        }
        done += (size_t)n;
    }
}

static void write_at(int fd, const void *data, size_t size, uint64_t at)
{
    for (size_t done = 0; done < size;) {
        ssize_t n = pwrite(fd, (const uint8_t *)data + done, size - done, (off_t)(at + done));

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            die("write");
        done += (size_t)n;
    }
    if (fsync(fd) < 0)
        die("fsync");
}

static bool find_table(image *im, uint64_t at)
{
    uint8_t *raw = malloc(REGIONS_SIZE);
    bool found = false;

    if (!raw)
        die("memory");
    read_at(im->fd, raw, REGIONS_SIZE, at);
    if (!memcmp(raw, "regi", 4) && checksum(raw, REGIONS_SIZE) == get32(raw + 4) && get32(raw + 8) <= 2047)
        for (uint32_t i = 0; !found && i < get32(raw + 8); i++) {
            const uint8_t *e = raw + 16 + i * 32;

            if (memcmp(e, table_guid, 16))
                continue;
            im->table = get64(e + 16);
            im->table_size = get32(e + 24);
            found = true;
        }
    free(raw);
    return found;
}

static void open_image(image *im, const char *path, bool writable)
{
    char id[8];
    struct stat st;

    memset(im, 0, sizeof(*im));
    im->now = -1;
    im->fd = open(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    if (im->fd < 0 || fstat(im->fd, &st) < 0)
        die(path);
    errno = 0;
    if (!S_ISREG(st.st_mode))
        die("not a file");
    read_at(im->fd, id, 8, 0);
    if (memcmp(id, "vhdxfile", 8))
        die("not a VHDX");
    for (int i = 0; i < 2; i++) {
        uint8_t *h = im->header[i];

        read_at(im->fd, h, SECTOR, i ? HEADER_2 : HEADER_1);
        im->valid[i] = !memcmp(h, "head", 4) && checksum(h, SECTOR) == get32(h + 4);
        if (im->valid[i] && (im->now < 0 || get64(h + 8) > get64(im->header[im->now] + 8)))
            im->now = i;
    }
    if (im->now < 0)
        die("no valid header");
    im->log_size = get32(im->header[im->now] + 68);
    im->log = get64(im->header[im->now] + 72);
    if (!find_table(im, REGIONS_1) && !find_table(im, REGIONS_2))
        die("no block allocation table");
    if (!im->table_size || im->table_size > TABLE_MOST || im->table_size % SECTOR || im->table % SECTOR)
        die("the block allocation table is not as expected");
}

static uint8_t *read_table(const image *im)
{
    uint8_t *raw = malloc(im->table_size);

    if (!raw)
        die("memory");
    read_at(im->fd, raw, im->table_size, im->table);
    return raw;
}

static bool has_log(const image *im)
{
    static const uint8_t none[16];

    return memcmp(im->header[im->now] + 48, none, 16);
}

static void show(const image *im)
{
    uint8_t *raw = read_table(im);

    printf("log to replay: %s\n", has_log(im) ? "yes" : "no");
    printf("table in the file: %u bytes at %llu, crc32c %08x\n", im->table_size, (unsigned long long)im->table,
           crc32c(raw, im->table_size));
    free(raw);
}

/* Blocks of the sector that are in the file as a whole: state 6 */
static unsigned present(const uint8_t *sector)
{
    unsigned n = 0;

    for (unsigned i = 0; i < SECTOR / 8; i++)
        n += (get64(sector + i * 8) & 7) == 6;
    return n;
}

static void random_guid(uint8_t guid[16])
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        die("/dev/urandom");
    read_at(fd, guid, 16, 0);
    close(fd);
    guid[0] |= 1;                       /* never the one that says that there is no log */
}

static void make(image *im)
{
    static uint8_t entry[2 * SECTOR], zeros[SECTOR];
    const uint64_t sequence = 1;
    uint8_t *table = read_table(im), *old = NULL, log_guid[16];
    uint64_t at = 0;
    struct stat st;

    errno = 0;
    if (has_log(im))
        die("there is a log already: replay it first");
    if (im->log_size < sizeof(entry) || im->log % SECTOR)
        die("no room for a log");
    for (uint32_t i = 0; !old && i < im->table_size; i += SECTOR)
        if (present(table + i)) {
            old = table + i;
            at = im->table + i;
        }
    if (!old)
        die("the disk has no block in the file: nothing would show");
    if (fstat(im->fd, &st) < 0)
        die("fstat");
    random_guid(log_guid);

    /* The header of the entry, one descriptor, and the sector it is about: its ends are in the descriptor. */
    memcpy(entry, "loge", 4);
    put32(entry + 8, sizeof(entry));
    put32(entry + 12, 0);               /* the entry that the log begins with is this one, at its start */
    put64(entry + 16, sequence);
    put32(entry + 24, 1);
    memcpy(entry + 32, log_guid, 16);
    put64(entry + 48, (uint64_t)st.st_size);
    put64(entry + 56, (uint64_t)st.st_size);
    memcpy(entry + 64, "desc", 4);
    memcpy(entry + 68, old + SECTOR - 4, 4);
    memcpy(entry + 72, old, 8);
    put64(entry + 80, at);
    put64(entry + 88, sequence);
    memcpy(entry + SECTOR, "data", 4);
    put32(entry + SECTOR + 4, (uint32_t)(sequence >> 32));
    memcpy(entry + SECTOR + 8, old + 8, SECTOR - 12);
    put32(entry + 2 * SECTOR - 4, (uint32_t)sequence);
    put32(entry + 4, checksum(entry, sizeof(entry)));
    write_at(im->fd, entry, sizeof(entry), im->log);

    /* Both headers, the one that does not count first. */
    for (int k = 1; k <= 2; k++) {
        const int i = k == 1 ? !im->now : im->now;
        uint8_t h[SECTOR];

        memcpy(h, im->header[im->now], SECTOR);
        put64(h + 8, get64(im->header[im->now] + 8) + (uint64_t)k);
        memcpy(h + 48, log_guid, 16);
        put32(h + 4, checksum(h, SECTOR));
        write_at(im->fd, h, SECTOR, i ? HEADER_2 : HEADER_1);
    }
    printf("table before: crc32c %08x\n", crc32c(table, im->table_size));
    write_at(im->fd, zeros, SECTOR, at);
    printf("log: 1 entry for the table's sector at %llu, which names %u blocks and is zeros now\n", (unsigned long long)at,
           present(old));
    free(table);
}

int main(int argc, char **argv)
{
    image im;

    if (argc != 3 || (strcmp(argv[1], "make") && strcmp(argv[1], "show"))) {
        fprintf(stderr, "Usage: vhdx_log make|show FILE\n");
        return 2;
    }
    open_image(&im, argv[2], argv[1][0] == 'm');
    if (argv[1][0] == 'm')
        make(&im);
    else
        show(&im);
    if (close(im.fd) < 0)
        die("close");
    return 0;
}
