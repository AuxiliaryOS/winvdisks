/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bench TARGET MIB [SECONDS]: how fast TARGET is, without any cache of the system: sequential 1 MiB and random 4 KiB, reading
 * and writing, with 1 and with many requests at a time (a thread each). The same program for Android (a file) and for
 * Windows, so that both do the same. It overwrites the first MIB of TARGET.
 * Windows: bench ID MIB SECONDS SHA SIZE, a disk of winvdisks and what it has to contain, see disk.h.
 */
#ifdef _WIN32
#include "disk.h"
typedef HANDLE thread;
typedef CRITICAL_SECTION lock;
static HANDLE target;
static double now(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (double)t.QuadPart / (double)f.QuadPart; }
static int open_checked(int argc, char **argv)
{
    static const int from[3] = { 1, 4, 5 };
    wchar_t arg[3][80];

    if (argc != 6)
        return 0;
    for (int i = 0; i < 3; i++)
        if (_snwprintf_s(arg[i], 80, _TRUNCATE, L"%hs", argv[from[i]]) < 0)
            return 0;
    target = open_ours(arg[0], arg[1], arg[2], FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED);
    return target != INVALID_HANDLE_VALUE;
}
#define open_target() open_checked(argc, argv)
static int io(int write, unsigned long long at, void *buf, unsigned len, void *event)
{
    OVERLAPPED o = { 0 };
    DWORD n = 0;

    o.Offset = (DWORD)at;
    o.OffsetHigh = (DWORD)(at >> 32);
    o.hEvent = event;
    if (!(write ? WriteFile(target, buf, len, NULL, &o) : ReadFile(target, buf, len, NULL, &o)) && GetLastError() != ERROR_IO_PENDING)
        return 0;
    return GetOverlappedResult(target, &o, &n, TRUE) && n == len;
}
#define new_event() CreateEvent(NULL, TRUE, FALSE, NULL)
#define page_alloc(n) VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)
#define add64(p, n) (InterlockedExchangeAdd64((volatile LONG64 *)(p), (n)))
#define flush() (FlushFileBuffers(target) != 0)
#define THREAD DWORD WINAPI
#define start(t, f, a) (*(t) = CreateThread(NULL, 0, f, a, 0, NULL))
#define join(t) (WaitForSingleObject(t, INFINITE), CloseHandle(t))
#else
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
typedef pthread_t thread;
static int target;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
#define open_target() (argc > 2 && (target = open(argv[1], O_RDWR | O_DIRECT)) >= 0)
static int io(int write, unsigned long long at, void *buf, unsigned len, void *event)
{
    (void)event;
    return (write ? pwrite(target, buf, len, (off_t)at) : pread(target, buf, len, (off_t)at)) == (ssize_t)len;
}
#define new_event() NULL
#define page_alloc(n) mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
#define add64(p, n) __atomic_fetch_add(p, n, __ATOMIC_RELAXED)
#define flush() (fdatasync(target) == 0)
#define THREAD void *
#define start(t, f, a) pthread_create(t, NULL, f, a)
#define join(t) pthread_join(t, NULL)
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long long size, next, done;
static unsigned len;
static int writing, randomly;
static volatile int failed;
static double stop;

static THREAD worker(void *arg)
{
    unsigned long long x = 88172645463325252ull ^ ((unsigned long long)(size_t)arg * 0x9E3779B97F4A7C15ull);
    unsigned char *buf = page_alloc(len);
    void *event = new_event();

    for (unsigned i = 0; i < len; i += 8) {     /* nothing that a device could make smaller */
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        memcpy(buf + i, &x, 8);
    }
    while (!failed && now() < stop) {
        unsigned long long at;

        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        at = randomly ? x % (size / len) * len : (unsigned long long)add64(&next, len) % size;
        if (!io(writing, at, buf, len, event))
            failed = 1;
        add64(&done, 1);
    }
    return 0;
}

int main(int argc, char **argv)
{
    static const struct { const char *name; unsigned len, depth; int random, write; } test[] = {
        { "seq read 1M qd1", 1 << 20, 1, 0, 0 }, { "seq read 1M qd8", 1 << 20, 8, 0, 0 },
        { "seq write 1M qd1", 1 << 20, 1, 0, 1 }, { "seq write 1M qd8", 1 << 20, 8, 0, 1 },
        { "rand read 4K qd1", 4096, 1, 1, 0 }, { "rand read 4K qd32", 4096, 32, 1, 0 },
        { "rand write 4K qd1", 4096, 1, 1, 1 }, { "rand write 4K qd32", 4096, 32, 1, 1 },
    };
    double seconds = argc > 3 ? atof(argv[3]) : 5;

    if (!open_target()) {
        printf("BENCH cannot open\n");
        return 2;                           /* not an I/O error of the measurement: bench.cmd stops */
    }
    size = strtoull(argv[2], NULL, 0) << 20;
    for (unsigned t = 0; t < sizeof(test) / sizeof(test[0]) && !failed; t++) {
        thread th[32];
        double begin = now(), took;

        len = test[t].len;
        randomly = test[t].random;
        writing = test[t].write;
        next = done = 0;
        stop = begin + seconds;
        for (unsigned i = 0; i < test[t].depth; i++)
            start(&th[i], worker, (void *)(size_t)(i + 1 + t * 64));
        for (unsigned i = 0; i < test[t].depth; i++)
            join(th[i]);
        if (writing && !flush())
            failed = 1;
        took = now() - begin;
        printf("BENCH %-18s %8.1f MiB/s %9.0f IOPS\n", test[t].name, (double)done * len / took / 1048576, (double)done / took);
        fflush(stdout);
    }
    if (failed)
        printf("BENCH an I/O error\n");
    return failed;
}
