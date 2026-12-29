/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * disksum SOURCE...             SHA-256 of files and of whole disks (\\.\PhysicalDriveN)
 * disksum find ID               the number of the physical drive that is winvdisks disk ID; waits for it
 * disksum write ID SHA SIZE SEED COUNT  COUNT random writes to winvdisks disk ID, then its sum
 * disksum sync ID SHA SIZE COUNT        how long a flush of it takes
 * SHA and SIZE: what it has to contain, else nothing is written; "zeros" for a new one, see disk.h
 * disksum userdata              the number of the drive with the decrypted userdata
 * disksum list                  every physical drive, and its GPT partitions
 * disksum drives                how many disks have an interface, and what opening \\.\PhysicalDrive0 to 31 gives
 * disksum part NAME             SHA-256 of the GPT partition of that name, on any drive
 * disksum range N START LEN     SHA-256 of LEN MiB of the first partition of drive N, from START MiB
 * disksum trim ID SHA SIZE      fill winvdisks disk ID, trim parts of it, and check the rest
 * disksum gpt ID SHA SIZE       put winvdisks disk ID online and give it one partition, for Windows to format
 * disksum online ID             put it online and make it writable; nothing is written to it
 * disksum offline ID            dismount its volumes and take it offline, so that Windows has none of them mounted
 * disksum dos LETTER N          give the letter to \Device\HarddiskVolumeN, for a program that wants one; undos takes it back
 * disksum ondisk ID VOLUME      is that \\?\Volume{...}\ on winvdisks disk ID?
 * disksum volume ID SIZE        the \\?\Volume{...}\ name of the partition that gpt made on it, waiting for it
 * disksum isvolume ID SIZE VOLUME       is that still on this disk, of SIZE bytes, at the same offset?
 * disksum letter ID SIZE VOLUME W       give W: to it, waiting; fails if W: is something else's, takes no letter away
 * disksum isletter ID SIZE VOLUME W     is W: still it?
 * disksum unletter ID SIZE VOLUME W     take W: away, if W: is still it; fine if nothing is at W: any more
 * disksum magic N               do both f2fs superblocks of the first partition of drive N have their magic number?
 */
#define _CRT_SECURE_NO_WARNINGS
#include "disk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setupapi.h>
#pragma comment(lib, "setupapi.lib")

#define CHUNK (1u << 20)

static BYTE *buf;

/* want: NULL, or the SHA-256 that it has to have */
static int sum(HANDLE h, const wchar_t *path, const BYTE *want)
{
    BYTE digest[32];
    GET_LENGTH_INFORMATION len = { 0 };
    BCRYPT_HASH_HANDLE hash = NULL;
    LARGE_INTEGER zero = { 0 };
    ULONGLONG done = 0, left;
    BOOL disk;
    DWORD n;

    if (h == INVALID_HANDLE_VALUE) {
        printf("disksum: %ls: open error %lu\n", path, GetLastError());
        return 1;
    }
    disk = DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n, NULL);
    if (!disk && !GetFileSizeEx(h, &len.Length)) {
        printf("disksum: %ls: size error %lu\n", path, GetLastError());
        return 1;
    }
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0)) {
        printf("disksum: no SHA-256\n");
        return 1;
    }
    if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN)) {
        printf("disksum: %ls: seek error %lu\n", path, GetLastError());
        return 1;
    }
    while (done < (ULONGLONG)len.Length.QuadPart) {
        /* A read past the end of a disk fails; one of a file is cut short, but its length must stay aligned. */
        left = len.Length.QuadPart - done;
        if (!ReadFile(h, buf, disk && left < CHUNK ? (DWORD)left : CHUNK, &n, NULL) || !n) {
            printf("disksum: %ls: read error %lu at %llu\n", path, GetLastError(), done);
            return 1;
        }
        if (BCryptHashData(hash, buf, n, 0)) {
            printf("disksum: %ls: SHA-256 failed at %llu\n", path, done);
            return 1;
        }
        done += n;
    }
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0)) {
        printf("disksum: %ls: SHA-256 failed\n", path);
        return 1;
    }
    BCryptDestroyHash(hash);
    if (want && memcmp(digest, want, sizeof(digest))) {
        printf("disksum: %ls: does not read as what was there and what was written\n", path);
        return 1;
    }
    for (int i = 0; i < 32; i++)
        printf("%02x", digest[i]);
    printf(" %llu %ls\n", done, path);
    return 0;
}

static HANDLE open_source(const wchar_t *path, DWORD access)
{
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
}

/* id 0: the decrypted userdata of wvdufs.sys */
static int find(ULONG id)
{
    char want[16];

    sprintf(want, "WVD%08lX", id);
    for (int tries = 0; tries < 60; tries++) {
        for (int i = 0; i < DRIVES; i++) {
            STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
            char d[1024] = { 0 };
            STORAGE_DEVICE_DESCRIPTOR *desc = (void *)d;
            wchar_t path[32];
            HANDLE h;
            DWORD n;
            BOOL ok;

            swprintf(path, 32, L"\\\\.\\PhysicalDrive%d", i);
            h = open_source(path, 0);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), d, sizeof(d) - 1, &n, NULL);
            CloseHandle(h);
            if (ok && !id && desc->ProductIdOffset && desc->ProductIdOffset < n &&
                !strncmp(d + desc->ProductIdOffset, "Android userdata", 16)) {
                printf("%d\n", i);
                return 0;
            }
            if (ok && id && desc->SerialNumberOffset && desc->SerialNumberOffset < n && !strcmp(d + desc->SerialNumberOffset, want)) {
                printf("%d\n", i);
                return 0;
            }
        }
        Sleep(500);
    }
    printf("none\n");
    return 1;
}

/* Write number i of the series of a seed, on a disk of sectors: where, how long, and x, from which its content follows */
static void piece(ULONGLONG *seed, int i, ULONGLONG sectors, DWORD sector, ULONGLONG *at, DWORD *bytes, ULONGLONG *x)
{
    *seed = *seed * 6364136223846793005ull + 1442695040888963407ull;
    *x = *seed >> 20;
    *at = *x % sectors;
    *bytes = (DWORD)min(1 + (*seed >> 50) % (i % 8 ? 32 : CHUNK / sector), sectors - *at) * sector;
    *at *= sector;
}

/* The 8 bytes at offset k of that write */
#define PIECE_WORD(x, k) (((x) + (k)) * 0x9E3779B97F4A7C15ull)

/*
 * The SHA-256 that the disk has to have after the series: what it holds now, read before anything is written, with the writes
 * put over it in memory. What is read back afterwards has no part in it.
 */
static BOOL expected(HANDLE h, ULONGLONG size, DWORD sector, ULONGLONG seed, int count, BYTE digest[32])
{
    BCRYPT_HASH_HANDLE hash = NULL;
    LARGE_INTEGER zero = { 0 };
    DWORD n;
    BOOL ok = !BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0) && SetFilePointerEx(h, zero, NULL, FILE_BEGIN);

    for (ULONGLONG from = 0; ok && from < size; from += n) {
        ULONGLONG s = seed;

        n = (DWORD)min(size - from, CHUNK);
        ok = ReadFile(h, buf, n, &n, NULL) && n;
        for (int i = 0; ok && i < count; i++) {
            ULONGLONG at, x, p, end;
            DWORD bytes;

            piece(&s, i, size / sector, sector, &at, &bytes, &x);
            end = min(at + bytes, from + n);
            for (p = max(at, from); p < end; p += 8)
                *(ULONGLONG *)(buf + (p - from)) = PIECE_WORD(x, p - at);
        }
        ok = ok && !BCryptHashData(hash, buf, n, 0);
    }
    ok = ok && !BCryptFinishHash(hash, digest, 32, 0);
    if (hash)
        BCryptDestroyHash(hash);
    return ok;
}

/* h: from open_ours, as for the next two; path: what to call it */
static int scribble(HANDLE h, const wchar_t *path, ULONGLONG seed, int count)
{
    BYTE want[32];
    GET_LENGTH_INFORMATION len;
    DISK_GEOMETRY g;
    DWORD n;

    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n, NULL) ||
        !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &g, sizeof(g), &n, NULL)) {
        printf("disksum: %ls: error %lu\n", path, GetLastError());
        return 1;
    }
    if (!expected(h, (ULONGLONG)len.Length.QuadPart, g.BytesPerSector, seed, count, want)) {
        printf("disksum: %ls: cannot read it before writing, error %lu\n", path, GetLastError());
        return 1;
    }
    for (int i = 0; i < count; i++) {
        LARGE_INTEGER at;
        ULONGLONG x;
        DWORD bytes;

        piece(&seed, i, len.Length.QuadPart / g.BytesPerSector, g.BytesPerSector, (ULONGLONG *)&at.QuadPart, &bytes, &x);
        for (DWORD k = 0; k < bytes; k += 8)
            *(ULONGLONG *)(buf + k) = PIECE_WORD(x, k);
        if (!SetFilePointerEx(h, at, NULL, FILE_BEGIN) || !WriteFile(h, buf, bytes, &n, NULL) || n != bytes) {
            printf("disksum: %ls: write error %lu at %llu\n", path, GetLastError(), at.QuadPart);
            return 1;
        }
    }
    if (!FlushFileBuffers(h)) {
        printf("disksum: %ls: flush error %lu\n", path, GetLastError());
        return 1;
    }
    return sum(h, path, want);
}

/* part NULL: list all */
static int partitions(const wchar_t *part)
{
    static BYTE l[1 << 16];
    DRIVE_LAYOUT_INFORMATION_EX *layout = (void *)l;
    int found = 0;

    for (int i = 0; i < DRIVES; i++) {
        STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
        char d[1024] = { 0 };
        STORAGE_DEVICE_DESCRIPTOR *desc = (void *)d;
        GET_LENGTH_INFORMATION len = { 0 };
        DISK_GEOMETRY g = { 0 };
        wchar_t path[32];
        HANDLE h;
        DWORD n;

        swprintf(path, 32, L"\\\\.\\PhysicalDrive%d", i);
        h = open_source(path, GENERIC_READ);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_FILE_NOT_FOUND)
                printf("drive %d: open error %lu\n", i, GetLastError());
            continue;
        }
        DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n, NULL);
        DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &g, sizeof(g), &n, NULL);
        DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), d, sizeof(d) - 1, &n, NULL);
        layout->PartitionCount = 0;
        if (!DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, layout, sizeof(l), &n, NULL))
            layout->PartitionCount = 0;
        if (!part)
            printf("drive %d: %llu MiB, %lu-byte sectors, bus %d, %s %s, %s, %lu partitions\n", i, len.Length.QuadPart >> 20,
                   g.BytesPerSector, desc->BusType, desc->VendorIdOffset ? d + desc->VendorIdOffset : "",
                   desc->ProductIdOffset ? d + desc->ProductIdOffset : "",
                   DeviceIoControl(h, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0, &n, NULL) ? "WRITABLE" : "write protected",
                   layout->PartitionCount);
        for (DWORD k = 0; k < layout->PartitionCount && layout->PartitionStyle == PARTITION_STYLE_GPT; k++) {
            PARTITION_INFORMATION_EX *p = &layout->PartitionEntry[k];
            BYTE digest[32];
            BCRYPT_HASH_HANDLE hash = NULL;
            ULONGLONG left = p->PartitionLength.QuadPart;

            if (!part)
                printf("%ls:%llu ", p->Gpt.Name, left >> 10);
            if (!part || wcscmp(part, p->Gpt.Name))
                continue;
            found = 1;
            if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0)) {
                printf("disksum: no SHA-256\n");
                return 1;
            }
            if (!SetFilePointerEx(h, p->StartingOffset, NULL, FILE_BEGIN)) {
                printf("disksum: %ls: seek error %lu\n", part, GetLastError());
                return 1;
            }
            while (left) {
                if (!ReadFile(h, buf, (DWORD)min(left, CHUNK), &n, NULL) || !n) {
                    printf("disksum: %ls: read error %lu, %llu left\n", part, GetLastError(), left);
                    return 1;
                }
                if (BCryptHashData(hash, buf, n, 0)) {
                    printf("disksum: %ls: SHA-256 failed, %llu left\n", part, left);
                    return 1;
                }
                left -= n;
            }
            if (BCryptFinishHash(hash, digest, sizeof(digest), 0)) {
                printf("disksum: %ls: SHA-256 failed\n", part);
                return 1;
            }
            for (int b = 0; b < 32; b++)
                printf("%02x", digest[b]);
            printf(" %ls\n", part);
        }
        if (!part)
            printf("\n");
        CloseHandle(h);
    }
    return part && !found;
}

static int magic(int drive)
{
    static BYTE l[1 << 16];
    DRIVE_LAYOUT_INFORMATION_EX *layout = (void *)l;
    wchar_t path[32];
    HANDLE h;
    DWORD n;

    swprintf(path, 32, L"\\\\.\\PhysicalDrive%d", drive);
    h = open_source(path, GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE || !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, layout, sizeof(l), &n, NULL) ||
        !layout->PartitionCount || !SetFilePointerEx(h, layout->PartitionEntry[0].StartingOffset, NULL, FILE_BEGIN) ||
        !ReadFile(h, buf, 8192, &n, NULL) || n != 8192) {
        printf("disksum: %ls: error %lu\n", path, GetLastError());
        return 1;
    }
    printf("superblocks: %08lx %08lx\n", *(DWORD *)(buf + 1024), *(DWORD *)(buf + 4096 + 1024));
    return *(DWORD *)(buf + 1024) != 0xF2F52010 || *(DWORD *)(buf + 5120) != 0xF2F52010;
}

/*
 * Fill the disk, tell it that nobody needs MiB 16 to 32 and one block at 40 MiB + 12 KiB, and read it again: everything else is
 * as it was. Whether what was trimmed reads differently shows if the request got through to the flash.
 */
static int trim(HANDLE h, const wchar_t *path)
{
    struct { DEVICE_MANAGE_DATA_SET_ATTRIBUTES a; DEVICE_DATA_SET_RANGE range[2]; } d = { 0 };
    const ULONGLONG gone[2][2] = { { 16ull << 20, 32ull << 20 }, { (40ull << 20) + 12288, (40ull << 20) + 16384 } };
    ULONGLONG wrong = 0, differs = 0, size, x = 0x9E3779B97F4A7C15ull;
    GET_LENGTH_INFORMATION len;
    DWORD n;

    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n, NULL)) {
        printf("disksum: %ls: error %lu\n", path, GetLastError());
        return 1;
    }
    size = (ULONGLONG)len.Length.QuadPart;
    if (size % CHUNK || size < 41ull << 20) {
        printf("disksum: %ls: trim needs whole MiB, and 41 of them\n", path);
        return 1;
    }
    for (int pass = 0; pass < 2; pass++) {
        LARGE_INTEGER zero = { 0 };

        SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
        x = 0x9E3779B97F4A7C15ull;
        for (ULONGLONG at = 0; at < size; at += 1 << 20) {
            static ULONGLONG want[(1 << 20) / 8];

            for (int i = 0; i < (1 << 20) / 8; i++) {
                x ^= x << 13, x ^= x >> 7, x ^= x << 17;
                want[i] = x;
            }
            if (!pass)
                memcpy(buf, want, 1 << 20);
            if (!(pass ? ReadFile(h, buf, 1 << 20, &n, NULL) : WriteFile(h, buf, 1 << 20, &n, NULL)) || n != 1 << 20) {
                printf("disksum: %s at %llu: error %lu\n", pass ? "read" : "write", at, GetLastError());
                return 1;
            }
            for (int i = 0; pass && i < (1 << 20) / 8; i++) {
                ULONGLONG o = at + (ULONGLONG)i * 8;
                BOOL trimmed = (o >= gone[0][0] && o < gone[0][1]) || (o >= gone[1][0] && o < gone[1][1]);

                if (((ULONGLONG *)buf)[i] != want[i])
                    trimmed ? differs++ : wrong++;
            }
        }
        if (pass)
            break;
        if (!FlushFileBuffers(h)) {
            printf("disksum: flush error %lu\n", GetLastError());
            return 1;
        }
        d.a.Size = sizeof(d.a);
        d.a.Action = DeviceDsmAction_Trim;
        d.a.Flags = DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED;
        d.a.DataSetRangesOffset = (DWORD)((BYTE *)d.range - (BYTE *)&d);
        d.a.DataSetRangesLength = sizeof(d.range);
        for (int i = 0; i < 2; i++) {
            d.range[i].StartingOffset = (LONGLONG)gone[i][0];
            d.range[i].LengthInBytes = gone[i][1] - gone[i][0];
        }
        if (!DeviceIoControl(h, IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, &d, sizeof(d), NULL, 0, &n, NULL)) {
            printf("FAIL trim: error %lu\n", GetLastError());
            return 1;
        }
    }
    printf("%s trim: %llu bytes wrong, %llu of %llu trimmed bytes read differently\n", wrong ? "FAIL" : "ok", wrong * 8, differs * 8,
           (16ull << 20) + 4096);
    return wrong != 0;
}

/* How long a flush takes after 4 KiB were written again */
static int flushes(HANDLE h, int count)
{
    LARGE_INTEGER f, a, b, at = { 0 };
    DWORD n;
    void *block = VirtualAlloc(NULL, 4096, MEM_COMMIT, PAGE_READWRITE);
    double all = 0, least = 1e9, most = 0;

    if (!block || !SetFilePointerEx(h, at, NULL, FILE_BEGIN) || !ReadFile(h, block, 4096, &n, NULL) || n != 4096)
        return printf("disksum: sync: error %lu\n", GetLastError()), 1;
    QueryPerformanceFrequency(&f);
    for (int i = 0; i < count; i++) {
        double us;

        if (!SetFilePointerEx(h, at, NULL, FILE_BEGIN) || !WriteFile(h, block, 4096, &n, NULL) || n != 4096)
            return printf("disksum: sync: write error %lu\n", GetLastError()), 1;
        QueryPerformanceCounter(&a);
        if (!FlushFileBuffers(h))
            return printf("disksum: sync: flush error %lu\n", GetLastError()), 1;
        QueryPerformanceCounter(&b);
        us = (double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart;
        all += us;
        least = us < least ? us : least;
        most = us > most ? us : most;
    }
    printf("SYNC %d flushes: %.0f us each, %.0f to %.0f\n", count, all / count, least, most);
    return 0;
}

static int range(int drive, ULONGLONG start, ULONGLONG len)
{
    static BYTE l[1 << 16];
    DRIVE_LAYOUT_INFORMATION_EX *layout = (void *)l;
    BCRYPT_HASH_HANDLE hash = NULL;
    BYTE digest[32];
    LARGE_INTEGER at;
    wchar_t path[32];
    HANDLE h;
    DWORD n;

    swprintf(path, 32, L"\\\\.\\PhysicalDrive%d", drive);
    h = open_source(path, GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE || !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, layout, sizeof(l), &n, NULL) ||
        !layout->PartitionCount) {
        printf("disksum: %ls: error %lu\n", path, GetLastError());
        return 1;
    }
    at.QuadPart = layout->PartitionEntry[0].StartingOffset.QuadPart + (start << 20);
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0)) {
        printf("disksum: no SHA-256\n");
        return 1;
    }
    if (!SetFilePointerEx(h, at, NULL, FILE_BEGIN)) {
        printf("disksum: %ls: seek error %lu, MiB %llu\n", path, GetLastError(), start);
        return 1;
    }
    for (ULONGLONG i = 0; i < len; i++) {
        if (!ReadFile(h, buf, CHUNK, &n, NULL) || n != CHUNK) {
            printf("disksum: %ls: read error %lu, MiB %llu\n", path, GetLastError(), start + i);
            return 1;
        }
        if (BCryptHashData(hash, buf, n, 0)) {
            printf("disksum: %ls: SHA-256 failed, MiB %llu\n", path, start + i);
            return 1;
        }
    }
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0)) {
        printf("disksum: %ls: SHA-256 failed\n", path);
        return 1;
    }
    for (int b = 0; b < 32; b++)
        printf("%02x", digest[b]);
    printf("\n");
    return 0;
}

static BOOL online(HANDLE h)
{
    SET_DISK_ATTRIBUTES a = { sizeof(a) };
    DWORD n;

    a.AttributesMask = DISK_ATTRIBUTE_OFFLINE | DISK_ATTRIBUTE_READ_ONLY;
    return DeviceIoControl(h, IOCTL_DISK_SET_DISK_ATTRIBUTES, &a, sizeof(a), NULL, 0, &n, NULL) &&
           DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &n, NULL);
}

/* Windows dismounts every volume of a disk that is offline, and mounts none. TRUE only if the disk says that it is offline. */
static BOOL offline(HANDLE h)
{
    SET_DISK_ATTRIBUTES a = { sizeof(a) };
    GET_DISK_ATTRIBUTES now = { sizeof(now) };
    DWORD n;

    a.Attributes = DISK_ATTRIBUTE_OFFLINE;
    a.AttributesMask = DISK_ATTRIBUTE_OFFLINE;
    return DeviceIoControl(h, IOCTL_DISK_SET_DISK_ATTRIBUTES, &a, sizeof(a), NULL, 0, &n, NULL) &&
           DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &n, NULL) &&
           DeviceIoControl(h, IOCTL_DISK_GET_DISK_ATTRIBUTES, NULL, 0, &now, sizeof(now), &n, NULL) &&
           (now.Attributes & DISK_ATTRIBUTE_OFFLINE);
}

#define VOLUMES 32          /* \Device\HarddiskVolume1 to one below this are looked at */

/*
 * Write out, lock and dismount every volume of the drive with that number, so that each file system closes what it has open.
 * The handles stay in held, and with them the locks: nothing mounts a volume again while they are open. FALSE: one of them
 * cannot be had.
 */
static BOOL dismount(DWORD drive, HANDLE held[VOLUMES], int *count)
{
    for (int i = 1; i < VOLUMES; i++) {
        VOLUME_DISK_EXTENTS e;
        wchar_t name[64];
        BOOL ours, locked = FALSE;
        HANDLE v;
        DWORD n;

        swprintf(name, 64, L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolume%d", i);
        v = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (v == INVALID_HANDLE_VALUE)
            continue;
        ours = DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof(e), &n, NULL) &&
               e.NumberOfDiskExtents == 1 && e.Extents[0].DiskNumber == drive;
        CloseHandle(v);
        if (!ours)
            continue;
        v = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        for (int tries = 0; v != INVALID_HANDLE_VALUE && !locked && tries < 40; tries++) {
            if (tries)
                Sleep(250);
            locked = DeviceIoControl(v, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &n, NULL);
        }
        if (!locked || !DeviceIoControl(v, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &n, NULL)) {
            printf("disksum: volume %d: cannot be locked and dismounted, error %lu\n", i, GetLastError());
            return FALSE;
        }
        printf("dismounted volume %d of drive %lu\n", i, drive);
        held[(*count)++] = v;
    }
    return TRUE;
}

/* The volumes of the disk on h dismounted, then the disk offline, with them still locked. */
static int take_offline(HANDLE h, const wchar_t *id)
{
    STORAGE_DEVICE_NUMBER number;
    HANDLE held[VOLUMES];
    int count = 0;
    BOOL good;
    DWORD n;

    good = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), &n, NULL) &&
           dismount(number.DeviceNumber, held, &count) && offline(h);
    if (!good)
        printf("disksum: disk %ls: offline error %lu\n", id, GetLastError());
    for (int i = 0; i < count; i++)
        CloseHandle(held[i]);
    return !good;
}

/* One basic data partition on a GPT; h: from open_ours */
static int gpt(HANDLE h, const wchar_t *id)
{
    static const GUID basic = { 0xEBD0A0A2, 0xB9E5, 0x4433, { 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 } };
    static BYTE l[1 << 16];
    DRIVE_LAYOUT_INFORMATION_EX *layout = (void *)l;
    PARTITION_INFORMATION_EX *p = &layout->PartitionEntry[0];
    CREATE_DISK c = { PARTITION_STYLE_GPT };
    ULONGLONG end;
    DWORD n;

    c.Gpt.MaxPartitionCount = 128;
    if (!online(h) || BCryptGenRandom(NULL, (PUCHAR)&c.Gpt.DiskId, sizeof(GUID), BCRYPT_USE_SYSTEM_PREFERRED_RNG) ||
        !DeviceIoControl(h, IOCTL_DISK_CREATE_DISK, &c, sizeof(c), NULL, 0, &n, NULL) ||
        !DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &n, NULL) ||
        !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, layout, sizeof(l), &n, NULL))
        goto failed;
    end = layout->Gpt.StartingUsableOffset.QuadPart + layout->Gpt.UsableLength.QuadPart;
    layout->PartitionCount = 1;
    memset(p, 0, sizeof(*p));
    p->PartitionStyle = PARTITION_STYLE_GPT;
    p->StartingOffset.QuadPart = CHUNK;
    p->PartitionLength.QuadPart = (end - CHUNK) / CHUNK * CHUNK;
    p->PartitionNumber = 1;
    p->RewritePartition = TRUE;
    p->Gpt.PartitionType = basic;
    if (BCryptGenRandom(NULL, (PUCHAR)&p->Gpt.PartitionId, sizeof(GUID), BCRYPT_USE_SYSTEM_PREFERRED_RNG) ||
        !DeviceIoControl(h, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, layout, sizeof(*layout), NULL, 0, &n, NULL) ||
        !DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &n, NULL))
        goto failed;
    return 0;
failed:
    printf("disksum: disk %ls: gpt error %lu\n", id, GetLastError());
    return 1;
}

/* Is the volume (\\?\Volume{...}\) on the drive with this serial, in one piece? */
static BOOL volume_on(const wchar_t *volume, const char *serial)
{
    VOLUME_DISK_EXTENTS e;
    wchar_t name[64], path[32];
    size_t end = wcslen(volume);
    HANDLE h;
    DWORD n;
    BOOL yes;

    if (!end || end >= 64 || volume[end - 1] != L'\\')
        return FALSE;
    wcscpy(name, volume);
    name[end - 1] = 0;
    h = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    yes = DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof(e), &n, NULL) && e.NumberOfDiskExtents == 1;
    CloseHandle(h);
    if (!yes)
        return FALSE;
    swprintf(path, 32, L"\\\\.\\PhysicalDrive%lu", e.Extents[0].DiskNumber);
    h = open_source(path, GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    yes = has_serial(h, serial);
    CloseHandle(h);
    if (yes)                            /* which partition, for the record */
        printf("on drive %lu at %lld, %lld bytes\n", e.Extents[0].DiskNumber, e.Extents[0].StartingOffset.QuadPart,
               e.Extents[0].ExtentLength.QuadPart);
    return yes;
}

/*
 * Is the volume (\\?\Volume{...}\) the partition that gpt() made: on a disk with this serial and size, from its first MiB on?
 * The volume and the drive under it are both asked.
 */
static BOOL on_disk(const wchar_t *volume, const char *serial, ULONGLONG size)
{
    VOLUME_DISK_EXTENTS e;
    GET_LENGTH_INFORMATION len = { 0 };
    wchar_t name[64], path[32];
    size_t end = wcslen(volume);
    HANDLE h;
    DWORD n;
    BOOL yes;

    if (!end || end >= 64 || volume[end - 1] != L'\\')
        return FALSE;
    wcscpy(name, volume);
    name[end - 1] = 0;                      /* it opens without the last backslash */
    h = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    yes = has_serial(h, serial) &&
          DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof(e), &n, NULL) &&
          e.NumberOfDiskExtents == 1 && e.Extents[0].StartingOffset.QuadPart == (LONGLONG)CHUNK;
    CloseHandle(h);
    if (!yes)
        return FALSE;
    swprintf(path, 32, L"\\\\.\\PhysicalDrive%lu", e.Extents[0].DiskNumber);
    h = open_source(path, GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    yes = has_serial(h, serial) &&
          DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n, NULL) &&
          (ULONGLONG)len.Length.QuadPart == size;
    CloseHandle(h);
    return yes;
}

/* The name of that volume, waiting for it */
static int find_volume(const wchar_t *id, const char *serial, ULONGLONG size)
{
    wchar_t name[64];

    for (int tries = 0; tries < 60; tries++) {
        HANDLE list = FindFirstVolumeW(name, 64);
        BOOL found = FALSE;

        while (list != INVALID_HANDLE_VALUE && !found) {
            found = on_disk(name, serial, size);
            if (!found && !FindNextVolumeW(list, name, 64))
                break;
        }
        if (list != INVALID_HANDLE_VALUE)
            FindVolumeClose(list);
        if (found) {
            printf("%ls\n", name);
            return 0;
        }
        Sleep(500);
    }
    fprintf(stderr, "disksum: disk %ls: no volume of it\n", id);     /* a script reads what is on stdout */
    return 1;
}

/* Is at (W:\) the volume of that name? */
static BOOL is_at(const wchar_t *at, const wchar_t *volume)
{
    wchar_t name[64];

    return GetVolumeNameForVolumeMountPointW(at, name, 64) && !_wcsicmp(name, volume);
}

/* at for the volume, waiting for it. A letter is never taken from anything, this volume included. */
static int letter(const wchar_t *id, const char *serial, ULONGLONG size, const wchar_t *volume, const wchar_t *at)
{
    DWORD error = 0;

    for (int tries = 0; tries < 60; tries++) {
        if (on_disk(volume, serial, size)) {
            if (is_at(at, volume))
                return 0;
            if (GetDriveTypeW(at) != DRIVE_NO_ROOT_DIR) {
                printf("disksum: %ls is in use and is not disk %ls: left as it is\n", at, id);
                return 1;
            }
            if (SetVolumeMountPointW(at, volume) && is_at(at, volume))
                return 0;
            error = GetLastError();
        }
        Sleep(500);
    }
    printf("disksum: disk %ls: its volume did not get %ls (error %lu)\n", id, at, error);
    return 1;
}

/*
 * For scripts, which cannot read the tools of Windows in every language: the disks that programs list by their interface, and
 * those that they find by trying one number after the other. The last lines are the totals; without them nothing is known.
 */
static int drives(void)
{
    static const GUID disks = { 0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };
    HDEVINFO set = SetupDiGetClassDevsW(&disks, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA data = { sizeof(data) };
    int interfaces = 0, opened = 0, refused = 0, other = 0;

    if (set == INVALID_HANDLE_VALUE) {
        printf("disksum: drives: error %lu\n", GetLastError());
        return 1;
    }
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &disks, i, &data); i++)
        interfaces += (data.Flags & SPINT_ACTIVE) != 0;
    if (GetLastError() != ERROR_NO_MORE_ITEMS) {
        printf("disksum: drives: enumeration error %lu\n", GetLastError());
        return 1;
    }
    SetupDiDestroyDeviceInfoList(set);
    for (int i = 0; i < 32; i++) {
        wchar_t path[32];
        HANDLE h;

        swprintf(path, 32, L"\\\\.\\PhysicalDrive%d", i);
        h = open_source(path, GENERIC_READ);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            printf("drive %d: opened\n", i);
            opened++;
        } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
            const DWORD error = GetLastError();

            printf("drive %d: error %lu\n", i, error);
            if (error == ERROR_ACCESS_DENIED)
                refused++;
            else
                other++;
        }
    }
    printf("interfaces %d\nopened %d\nrefused %d\nother %d\n", interfaces, opened, refused, other);
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    int failed = argc < 2;

    buf = VirtualAlloc(NULL, CHUNK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf)
        return 1;
    if (argc == 2 && !wcscmp(argv[1], L"userdata"))
        return find(0);
    if (argc == 2 && !wcscmp(argv[1], L"list"))
        return partitions(NULL);
    if (argc == 2 && !wcscmp(argv[1], L"drives"))
        return drives();
    if (argc == 5 && !wcscmp(argv[1], L"range"))
        return range(_wtoi(argv[2]), _wtoi(argv[3]), _wtoi(argv[4]));
    if (argc > 1 && (!wcscmp(argv[1], L"write") || !wcscmp(argv[1], L"sync") || !wcscmp(argv[1], L"trim") ||
                     !wcscmp(argv[1], L"gpt"))) {
        const int wanted = *argv[1] == 'w' ? 7 : *argv[1] == 's' ? 6 : 5;
        HANDLE h;

        if (argc != wanted) {
            printf("disksum: %ls: wrong number of arguments\n", argv[1]);
            return 1;
        }
        h = open_ours(argv[2], argv[3], argv[4], FILE_FLAG_NO_BUFFERING);
        if (h == INVALID_HANDLE_VALUE)
            return 1;
        if (*argv[1] == 'g')
            return gpt(h, argv[2]);
        if (*argv[1] == 'w')
            return scribble(h, argv[2], _wcstoui64(argv[5], NULL, 10), _wtoi(argv[6]));
        return *argv[1] == 's' ? flushes(h, _wtoi(argv[5])) : trim(h, argv[2]);
    }
    if (argc == 3 && (!wcscmp(argv[1], L"online") || !wcscmp(argv[1], L"offline"))) {
        char serial[16];
        HANDLE h = open_serial(argv[2], 0, serial);

        if (h == INVALID_HANDLE_VALUE)
            return 1;
        if (!wcscmp(argv[1], L"offline"))
            return take_offline(h, argv[2]);
        if (!online(h)) {
            printf("disksum: disk %ls: online error %lu\n", argv[2], GetLastError());
            return 1;
        }
        return 0;
    }
    if (argc == 4 && (!wcscmp(argv[1], L"dos") || !wcscmp(argv[1], L"undos"))) {
        const wchar_t name[] = { argv[2][0], L':', 0 }, root[] = { argv[2][0], L':', L'\\', 0 };
        wchar_t target[64];
        const BOOL add = !wcscmp(argv[1], L"dos");

        if (!iswalpha(argv[2][0]) || argv[2][1]) {
            fprintf(stderr, "disksum: %ls: wrong arguments\n", argv[1]);
            return 1;
        }
        swprintf(target, 64, L"\\Device\\HarddiskVolume%d", _wtoi(argv[3]));
        if (add && GetDriveTypeW(root) != DRIVE_NO_ROOT_DIR) {
            printf("disksum: %ls is in use\n", name);
            return 1;
        }
        if (!DefineDosDeviceW(add ? DDD_RAW_TARGET_PATH : DDD_REMOVE_DEFINITION | DDD_RAW_TARGET_PATH | DDD_EXACT_MATCH_ON_REMOVE,
                              name, target)) {
            printf("disksum: %ls %ls: error %lu\n", argv[1], name, GetLastError());
            return 1;
        }
        return 0;
    }
    if (argc > 1 && (!wcscmp(argv[1], L"volume") || !wcscmp(argv[1], L"isvolume") || !wcscmp(argv[1], L"letter") ||
                     !wcscmp(argv[1], L"isletter") || !wcscmp(argv[1], L"unletter"))) {
        const int wanted = !wcscmp(argv[1], L"volume") ? 4 : !wcscmp(argv[1], L"isvolume") ? 5 : 6;
        const wchar_t w = argc == 6 ? argv[5][0] : 0;
        const wchar_t at[] = { w, L':', L'\\', 0 };
        ULONGLONG size;
        char serial[16];
        HANDLE h;

        if (argc != wanted || (wanted == 6 && (!iswalpha(w) || argv[5][1]))) {
            fprintf(stderr, "disksum: %ls: wrong arguments\n", argv[1]);
            return 1;
        }
        size = _wcstoui64(argv[3], NULL, 10);
        h = open_serial(argv[2], 0, serial);    /* there is such a disk */
        if (h == INVALID_HANDLE_VALUE)
            return 1;
        CloseHandle(h);
        if (wanted == 4)
            return find_volume(argv[2], serial, size);
        if (!wcscmp(argv[1], L"letter"))
            return letter(argv[2], serial, size, argv[4], at);
        if (!on_disk(argv[4], serial, size) || (wanted == 6 && !is_at(at, argv[4]))) {
            /* Windows takes a disk that ran out of space offline: the volume is gone, and its letter with it. */
            if (!wcscmp(argv[1], L"unletter") && GetDriveTypeW(at) == DRIVE_NO_ROOT_DIR) {
                printf("disksum: nothing is at %ls any more\n", at);
                return 0;
            }
            printf("disksum: %ls is not the volume of disk %ls, or not where it was\n", argv[4], argv[2]);
            return 1;
        }
        if (!wcscmp(argv[1], L"unletter") && !DeleteVolumeMountPointW(at)) {
            printf("disksum: %ls: unletter error %lu\n", at, GetLastError());
            return 1;
        }
        return 0;
    }
    if (argc == 4 && !wcscmp(argv[1], L"ondisk")) {
        char serial[16];
        HANDLE h = open_serial(argv[2], 0, serial);

        if (h == INVALID_HANDLE_VALUE)
            return 1;
        CloseHandle(h);
        return !volume_on(argv[3], serial);
    }
    if (argc == 3 && !wcscmp(argv[1], L"flush")) {      /* \\.\W: - all that Windows still has of the volume in memory */
        HANDLE h = CreateFileW(argv[2], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);

        if (h == INVALID_HANDLE_VALUE || !FlushFileBuffers(h)) {
            printf("disksum: %ls: flush error %lu\n", argv[2], GetLastError());
            return 1;
        }
        return 0;
    }
    if (argc == 3 && !wcscmp(argv[1], L"magic"))
        return magic(_wtoi(argv[2]));
    if (argc == 3 && !wcscmp(argv[1], L"part"))
        return partitions(argv[2]);
    if (argc == 3 && !wcscmp(argv[1], L"find"))
        return find(wcstoul(argv[2], NULL, 10));
    for (int i = 1; i < argc; i++) {
        HANDLE h = open_source(argv[i], GENERIC_READ);

        failed |= sum(h, argv[i], NULL);
        CloseHandle(h);
    }
    return failed;
}
