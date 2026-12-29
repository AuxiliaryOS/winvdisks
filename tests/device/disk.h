/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A disk that a test may overwrite, for disksum.c and bench.c. */
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>

/* The numbers of the physical drives that are looked at: \\.\PhysicalDrive0 to one below this */
#define DRIVES 64

/* Also for a handle without FILE_FLAG_OVERLAPPED */
static BOOL read_at(HANDLE h, ULONGLONG at, void *to, DWORD len, HANDLE event)
{
    OVERLAPPED o = { 0 };
    DWORD n = 0;

    o.Offset = (DWORD)at;
    o.OffsetHigh = (DWORD)(at >> 32);
    o.hEvent = event;
    if (!ReadFile(h, to, len, NULL, &o) && GetLastError() != ERROR_IO_PENDING)
        return FALSE;
    return GetOverlappedResult(h, &o, &n, TRUE) && n == len;
}

/* DeviceIoControl that is done on return, for a handle with or without FILE_FLAG_OVERLAPPED; nothing else runs on it here */
static BOOL control(HANDLE h, DWORD code, void *in, DWORD in_len, void *out, DWORD out_len, DWORD *n)
{
    OVERLAPPED o = { 0 };

    if (!DeviceIoControl(h, code, in, in_len, out, out_len, NULL, &o) && GetLastError() != ERROR_IO_PENDING)
        return FALSE;
    return GetOverlappedResult(h, &o, n, TRUE);
}

static BOOL has_serial(HANDLE h, const char *want)
{
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
    char d[1024] = { 0 };
    STORAGE_DEVICE_DESCRIPTOR *desc = (void *)d;
    DWORD n = 0;

    return control(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), d, sizeof(d) - 1, &n) &&
           desc->SerialNumberOffset && desc->SerialNumberOffset < n && !strcmp(d + desc->SerialNumberOffset, want);
}

/*
 * A handle for reading and writing to disk id of winvdisks, found by its serial, which is put into serial and is checked on that
 * handle. INVALID_HANDLE_VALUE: it said why.
 */
static HANDLE open_serial(const wchar_t *id, DWORD flags, char serial[16])
{
    wchar_t path[32], *end;
    unsigned long number = wcstoul(id, &end, 10);
    HANDLE h = INVALID_HANDLE_VALUE;
    BOOL same;

    if (*id < '0' || *id > '9' || *end || !number) {
        printf("%ls is not the number of a disk of winvdisks\n", id);
        return INVALID_HANDLE_VALUE;
    }
    sprintf_s(serial, 16, "WVD%08lX", number);
    for (int i = 0; i < DRIVES && h == INVALID_HANDLE_VALUE; i++) {
        swprintf_s(path, 32, L"\\\\.\\PhysicalDrive%d", i);
        h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        same = has_serial(h, serial);
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        if (!same)
            continue;
        h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, flags, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            printf("disk %ls: open error %lu\n", id, GetLastError());
            return h;
        }
        if (!has_serial(h, serial)) {           /* another one by now */
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
    if (h == INVALID_HANDLE_VALUE)
        printf("disk %ls: there is no such disk\n", id);
    return h;
}

/*
 * Disk id of winvdisks, to be written to: only if it has size bytes, and content is their SHA-256, or "zeros". All of that is
 * checked with the handle that this returns, and whatever is written has to go through it: the number of a drive may be another
 * disk's by the time it is opened again. INVALID_HANDLE_VALUE: it said why.
 */
static HANDLE open_ours(const wchar_t *id, const wchar_t *content, const wchar_t *size, DWORD flags)
{
    const DWORD chunk = 1 << 20;
    wchar_t digits[65], *end;
    char serial[16];
    BOOL zeros = !wcscmp(content, L"zeros"), same;
    ULONGLONG want;
    GET_LENGTH_INFORMATION len = { 0 };
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE h, event;
    BYTE digest[32], *data;
    DWORD n;

    want = _wcstoui64(size, &end, 10);
    if (*size < '0' || *size > '9' || *end || !want || (!zeros && wcslen(content) != 64)) {
        printf("disk %ls: no SHA-256 and size to check it with\n", id);
        return INVALID_HANDLE_VALUE;
    }
    h = open_serial(id, flags, serial);
    if (h == INVALID_HANDLE_VALUE)
        return h;
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    data = VirtualAlloc(NULL, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!event || !data || BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0)) {
        printf("disk %ls: no memory to check it\n", id);
        goto refuse;
    }
    if (!control(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n) || (ULONGLONG)len.Length.QuadPart != want) {
        printf("disk %ls: it has %llu bytes, not %llu: nothing is written\n", id, len.Length.QuadPart, want);
        goto refuse;
    }
    same = TRUE;
    for (ULONGLONG at = 0; at < want && same; at += n) {
        n = (DWORD)min(want - at, chunk);
        if (!read_at(h, at, data, n, event)) {
            printf("disk %ls: read error %lu at %llu: nothing is written\n", id, GetLastError(), at);
            goto refuse;
        }
        if (zeros)
            same = !data[0] && !memcmp(data, data + 1, n - 1);
        else if (BCryptHashData(hash, data, n, 0))
            same = FALSE;
    }
    if (!zeros && same) {
        same = !BCryptFinishHash(hash, digest, sizeof(digest), 0);
        for (int i = 0; i < 32; i++)
            swprintf_s(digits + i * 2, 3, L"%02x", digest[i]);
        same = same && !_wcsicmp(digits, content);
    }
    if (!same) {
        printf("disk %ls: it does not have the expected content: nothing is written\n", id);
        goto refuse;
    }
    BCryptDestroyHash(hash);
    VirtualFree(data, 0, MEM_RELEASE);
    CloseHandle(event);
    return h;
refuse:
    if (hash)
        BCryptDestroyHash(hash);
    if (data)
        VirtualFree(data, 0, MEM_RELEASE);
    if (event)
        CloseHandle(event);
    CloseHandle(h);
    return INVALID_HANDLE_VALUE;
}
