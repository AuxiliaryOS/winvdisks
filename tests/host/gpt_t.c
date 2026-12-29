/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * gpt_t: core/gpt.c on tables in memory, with 512 and 4096 bytes per sector. The read callback refuses what a disk would not
 * take: less than a sector, anything unaligned (place, length, buffer), and what is not on the disk. One refusal fails the case.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../include/wvd_gpt.h"
#include "../../external/winufs/src/uke_ufs_vlun.h"

#define ENTRIES 128u
#define ENTRY 128u
#define EIO_ (-5)

typedef struct disk {
    uint8_t *data;
    uint32_t sector;                    /* what the disk has, whatever the reader is told */
    uint64_t length;
    unsigned refused, reads;
    uint64_t fail[2];                   /* offsets whose read fails with EIO_, or 0 */
    const UKE_VLUN *vlun;               /* blocks made up as wvdufs.sys does, instead of data */
} disk;

static const uint8_t wanted[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
static const uint8_t type_guid[16] = { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 };
static int failed, run;

static int disk_read(void *ctx, uint64_t offset, void *buf, uint32_t len)
{
    disk *d = ctx;

    d->reads++;
    if (offset % d->sector || len % d->sector || len < d->sector || (uintptr_t)buf % d->sector || offset > d->length ||
        len > d->length - offset) {
        d->refused++;
        return EIO_;
    }
    if (offset && (offset == d->fail[0] || offset == d->fail[1]))
        return EIO_;
    if (d->vlun)
        for (uint32_t i = 0; i < len; i += UKE_VLUN_BLOCK)
            UkeVlunSynthBlock(d->vlun, (offset + i) / UKE_VLUN_BLOCK, (uint8_t *)buf + i);
    else
        memcpy(buf, d->data + offset, len);
    return 0;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t crc(const uint8_t *p, size_t n)
{
    static uint32_t t[256];
    uint32_t c = 0xFFFFFFFFu;

    if (!t[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t x = i;

            for (int k = 0; k < 8; k++)
                x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1;
            t[i] = x;
        }
    while (n--)
        c = t[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}

static uint64_t sectors_of(const disk *d)
{
    return d->length / d->sector;
}

static uint64_t entry_sectors(const disk *d)
{
    return (ENTRIES * ENTRY + d->sector - 1) / d->sector;
}

/* The header of one copy, after its fields or its entries were changed */
static void seal(disk *d, int backup)
{
    uint8_t *h = d->data + (backup ? sectors_of(d) - 1 : 1) * d->sector;
    uint64_t lba = 0;
    uint32_t n, size;

    for (int i = 0; i < 8; i++)
        lba |= (uint64_t)h[72 + i] << (8 * i);
    n = (uint32_t)(h[80] | h[81] << 8 | h[82] << 16) * (uint32_t)(h[84] | h[85] << 8);
    size = (uint32_t)(h[12] | h[13] << 8 | h[14] << 16);
    if (lba * d->sector + n <= d->length)
        put32(h + 88, crc(d->data + lba * d->sector, n));
    put32(h + 16, 0);
    if (size <= d->sector)
        put32(h + 16, crc(h, size));
}

static uint64_t first_usable(const disk *d)
{
    return 2 + entry_sectors(d);
}

static uint64_t last_usable(const disk *d)
{
    return sectors_of(d) - 2 - entry_sectors(d);
}

static uint8_t *entries_of(disk *d, int backup)
{
    return d->data + (backup ? sectors_of(d) - 1 - entry_sectors(d) : 2) * d->sector;
}

/* Two equal copies; the wanted partition is the second entry, from first_usable + 8 to + 107 */
static void make(disk *d, uint32_t sector, uint64_t sectors)
{
    memset(d, 0, sizeof(*d));
    d->sector = sector;
    d->length = sectors * sector;
    d->data = calloc(1, d->length);
    if (!d->data) {
        perror("calloc");
        exit(2);
    }
    for (int backup = 0; backup < 2; backup++) {
        uint8_t *h = d->data + (backup ? sectors - 1 : 1) * sector, *e = entries_of(d, backup);

        memcpy(e, type_guid, 16);
        memset(e + 16, 0x55, 16);
        put64(e + 32, first_usable(d));
        put64(e + 40, first_usable(d) + 7);
        memcpy(e + ENTRY, type_guid, 16);
        memcpy(e + ENTRY + 16, wanted, 16);
        put64(e + ENTRY + 32, first_usable(d) + 8);
        put64(e + ENTRY + 40, first_usable(d) + 107);
        memcpy(h, "EFI PART", 8);
        put32(h + 8, 0x00010000);
        put32(h + 12, 92);
        put64(h + 24, backup ? sectors - 1 : 1);
        put64(h + 32, backup ? 1 : sectors - 1);
        put64(h + 40, first_usable(d));
        put64(h + 48, last_usable(d));
        memset(h + 56, 0x77, 16);
        put64(h + 72, (uint64_t)(e - d->data) / sector);
        put32(h + 80, ENTRIES);
        put32(h + 84, ENTRY);
        seal(d, backup);
    }
}

static uint8_t *header_of(disk *d, int backup)
{
    return d->data + (backup ? sectors_of(d) - 1 : 1) * d->sector;
}

/* told: the sector size the reader is given. Returns what the reader returned; found gets the rest. */
static int look(disk *d, uint32_t told, uint64_t length, const uint8_t *guid, wvd_gpt_found *f)
{
    void *work = aligned_alloc(WVD_GPT_SECTOR_MOST, WVD_GPT_WORK);
    int r;

    if (!work) {
        perror("aligned_alloc");
        exit(2);
    }
    r = wvd_gpt_find(disk_read, d, told, length, guid, work, f);
    free(work);
    return r;
}

/* want: the result; count and notes as expected; the partition at first_usable + 8, 100 sectors */
static void check(const char *name, disk *d, int want, uint32_t count, uint32_t notes)
{
    wvd_gpt_found f;
    int r = look(d, d->sector, d->length, wanted, &f);
    int ok = r == want && f.count == count && f.notes == notes && !d->refused;

    if (ok && count && !d->vlun)
        ok = f.start == (first_usable(d) + 8) * d->sector && f.size == 100ull * d->sector;
    run++;
    if (!ok) {
        failed++;
        printf("FAIL %u %s: result %d count %u notes %u refused %u of %u reads\n", d->sector, name, r, f.count, f.notes, d->refused,
               d->reads);
    } else {
        printf("ok   %u %s\n", d->sector, name);
    }
    free(d->data);
}

static void cases(uint32_t sector)
{
    const uint64_t n = 4096;
    disk d;

    make(&d, sector, n);
    check("good table", &d, 0, 1, 0);

    make(&d, sector, n);
    memset(header_of(&d, 1), 0, sector);
    check("only the primary", &d, 0, 1, WVD_GPT_BACKUP_UNUSABLE);

    make(&d, sector, n);
    memset(header_of(&d, 0), 0, sector);
    check("only the backup", &d, 0, 1, WVD_GPT_PRIMARY_UNUSABLE);

    make(&d, sector, n);
    entries_of(&d, 0)[ENTRY + 33] ^= 1;         /* entry CRC does not fit any more */
    check("primary entries damaged", &d, 0, 1, WVD_GPT_PRIMARY_UNUSABLE);

    make(&d, sector, n);
    put64(entries_of(&d, 1) + ENTRY + 32, first_usable(&d) + 9);
    seal(&d, 1);
    check("two whole copies that differ", &d, WVD_GPT_CORRUPT, 0, WVD_GPT_DIFFER);

    make(&d, sector, n);
    memset(header_of(&d, 0), 0, sector);
    memset(header_of(&d, 1), 0, sector);
    check("both bad", &d, WVD_GPT_CORRUPT, 0, 0);

    make(&d, sector, n);
    put64(header_of(&d, 0) + 24, 2);            /* its own place is wrong */
    seal(&d, 0);
    check("primary names another LBA", &d, 0, 1, WVD_GPT_PRIMARY_UNUSABLE);

    for (int k = 0; k < 2; k++) {
        const uint32_t size = k ? sector + 4 : 88;

        make(&d, sector, n);
        for (int b = 0; b < 2; b++) {
            put32(header_of(&d, b) + 12, size);
            seal(&d, b);
        }
        check(k ? "header larger than a sector" : "header too small", &d, WVD_GPT_CORRUPT, 0, 0);
    }

    for (int k = 0; k < 3; k++) {
        static const uint32_t sizes[] = { 120, 132, 8192 };

        make(&d, sector, n);
        for (int b = 0; b < 2; b++) {
            put32(header_of(&d, b) + 84, sizes[k]);
            seal(&d, b);
        }
        check(k == 0 ? "entry size 120" : k == 1 ? "entry size 132" : "entry size 8192", &d, WVD_GPT_CORRUPT, 0, 0);
    }

    make(&d, sector, n);
    for (int b = 0; b < 2; b++) {
        put64(header_of(&d, b) + 72, n - 2);    /* the array would end behind the disk */
        seal(&d, b);
    }
    check("entry array past the end", &d, WVD_GPT_CORRUPT, 0, 0);

    make(&d, sector, n);
    for (int b = 0; b < 2; b++) {
        put64(header_of(&d, b) + 48, n);        /* last usable behind the disk */
        seal(&d, b);
    }
    check("usable range past the end", &d, WVD_GPT_CORRUPT, 0, 0);

    make(&d, sector, n);
    for (int b = 0; b < 2; b++) {
        put64(entries_of(&d, b) + ENTRY + 40, n + 5);
        seal(&d, b);
    }
    check("partition past the end", &d, WVD_GPT_CORRUPT, 0, 0);

    make(&d, sector, n);
    d.fail[0] = sector;
    check("primary cannot be read", &d, 0, 1, WVD_GPT_PRIMARY_UNUSABLE);

    make(&d, sector, n);
    d.fail[0] = sector;
    d.fail[1] = (n - 1) * sector;
    check("neither can be read: the error is handed on", &d, EIO_, 0, 0);

    make(&d, sector, n);
    {
        wvd_gpt_found f;
        int r = look(&d, sector, d.length - 100, wanted, &f);

        run++;
        if (r == WVD_GPT_CORRUPT && !d.reads)
            printf("ok   %u length is no multiple of the sector\n", sector);
        else
            failed++, printf("FAIL %u length no multiple: result %d, %u reads\n", sector, r, d.reads);
        free(d.data);
    }
}

/* The disk that wvdufs.sys makes up (uke_ufs_vlun.c), 4096 bytes per sector */
static void winufs(void)
{
    static UKE_VLUN v;
    uint8_t part[16];
    wvd_gpt_found f;
    disk d = { .sector = UKE_VLUN_BLOCK, .vlun = &v };
    int r;

    memcpy(part, wanted, 16);
    if (UkeVlunInit(&v, 6, 0, 1000, 54321, part)) {
        printf("FAIL winufs: no disk\n");
        failed++;
        return;
    }
    d.length = v.Total * UKE_VLUN_BLOCK;
    r = look(&d, UKE_VLUN_BLOCK, d.length, v.PartGuid, &f);
    run++;
    if (!r && f.count == 1 && !f.notes && !d.refused && f.start == (uint64_t)UKE_VLUN_PART_START * UKE_VLUN_BLOCK &&
        f.size == 54321ull * UKE_VLUN_BLOCK)
        printf("ok   4096 the table of winufs: found, both copies\n");
    else
        failed++, printf("FAIL winufs: result %d count %u notes %u refused %u start %llu size %llu\n", r, f.count, f.notes,
                         d.refused, (unsigned long long)f.start, (unsigned long long)f.size);
    r = look(&d, UKE_VLUN_BLOCK, d.length, wanted, &f);
    run++;
    if (!r && !f.count)
        printf("ok   4096 the table of winufs: the GUID of the real partition is not on it\n");
    else
        failed++, printf("FAIL winufs, real GUID: result %d count %u\n", r, f.count);
}

/* A reader that takes every disk for one of 512 bytes per sector must not get through: the control of the cases above. */
static void control(void)
{
    wvd_gpt_found f;
    disk d;
    int r;

    make(&d, 4096, 4096);
    r = look(&d, 512, d.length, wanted, &f);
    run++;
    if (r && !f.count && d.refused)
        printf("ok   control: told 512 on a 4096 disk, it fails (result %d, %u of %u reads refused)\n", r, d.refused, d.reads);
    else
        failed++, printf("FAIL control: a reader for 512 passes on a 4096 disk: result %d count %u\n", r, f.count);
    free(d.data);
}

int main(void)
{
    cases(512);
    cases(4096);
    winufs();
    control();
    printf("%d cases, %d failed\n", run, failed);
    return failed != 0;
}
