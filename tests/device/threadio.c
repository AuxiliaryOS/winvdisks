/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Which thread the requests name that a driver sends to the disk below. Whoever traces the completion of a request looks at
 * that thread, so it has to be one that is there until then: the driver's own, never the one that happened to run, such as
 * the thread of who started the read, which may end at any time. That ends in a bug check only if the memory of the thread
 * is gone by then, which is chance; the disk events say which thread a request named every time.
 *
 * threadio fill ID SIZE                 write the new winvdisks disk ID of SIZE bytes, all of it, in 64 KiB blocks in a
 *                                       scattered order, so that an image that grows has it in as many pieces
 * threadio read N [REQUESTS [SECONDS]]  trace disk events and read \\.\PhysicalDriveN from threads that end at once, until
 *                                       REQUESTS (20000) were started or SECONDS (60) have passed. Then no read of another
 *                                       disk may name one of those threads; there must be such reads, and reads of disk N
 *                                       that do name them, or nothing was checked. Nothing is written to a disk.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "disk.h"
#include <evntrace.h>
#include <evntcons.h>
#include <stddef.h>
#include <stdlib.h>

#define BLOCK (64u << 10)
#define LARGEST 15                      /* blocks: with one more, a read has more pieces than the driver sends down at once */
#define SLOTS 128
#define PER_THREAD 4

typedef struct slot {
    OVERLAPPED o;
    BYTE *data;
    DWORD len;
} slot;

typedef struct job {
    slot *s[PER_THREAD];
    ULONGLONG random;
} job;

static HANDLE disk, port, free_slots;
static ULONGLONG blocks;
static CRITICAL_SECTION lock;
static slot *unused[SLOTS];
static int n_unused;
static volatile LONG errors, done;

static void put_back(slot *s)
{
    EnterCriticalSection(&lock);
    unused[n_unused++] = s;
    LeaveCriticalSection(&lock);
    ReleaseSemaphore(free_slots, 1, NULL);
}

static ULONGLONG next(ULONGLONG *x)
{
    *x = *x * 6364136223846793005ull + 1442695040888963407ull;
    return *x >> 16;
}

/* Starts its reads and ends; they complete later. */
static DWORD WINAPI issue(void *arg)
{
    job *j = arg;

    for (int i = 0; i < PER_THREAD; i++) {
        slot *s = j->s[i];
        ULONGLONG n = 1 + next(&j->random) % LARGEST, at = next(&j->random) % (blocks - n + 1) * BLOCK;

        memset(&s->o, 0, sizeof(s->o));
        s->o.Offset = (DWORD)at;
        s->o.OffsetHigh = (DWORD)(at >> 32);
        s->len = (DWORD)n * BLOCK;
        if (!ReadFile(disk, s->data, s->len, NULL, &s->o) && GetLastError() != ERROR_IO_PENDING) {
            printf("threadio: read error %lu at %llu\n", GetLastError(), at);
            InterlockedIncrement(&errors);
            put_back(s);
        }
    }
    free(j);
    return 0;
}

static DWORD WINAPI collect(void *arg)
{
    (void)arg;
    for (;;) {
        DWORD n = 0;
        ULONG_PTR key = 0;
        OVERLAPPED *o = NULL;
        BOOL ok = GetQueuedCompletionStatus(port, &n, &key, &o, INFINITE);
        slot *s;

        if (!o)
            return 0;
        s = CONTAINING_RECORD(o, slot, o);
        if (!ok || n != s->len) {
            if (InterlockedIncrement(&errors) <= 20)
                printf("threadio: a read ended with error %lu and %lu of %lu bytes\n", ok ? 0 : GetLastError(), n, s->len);
        }
        InterlockedIncrement(&done);
        put_back(s);
    }
}

/* The NT Kernel Logger, into a small file that goes round: what is in it does not matter, only that the events are made. */
static const GUID kernel_logger = { 0x9e814aad, 0x3204, 0x11d2, { 0x9a, 0x82, 0x00, 0x60, 0x08, 0xa8, 0x69, 0x39 } };
static struct {
    EVENT_TRACE_PROPERTIES p;
    wchar_t name[64];
    wchar_t file[MAX_PATH];
} trace;

static void trace_properties(void)
{
    memset(&trace, 0, sizeof(trace));
    trace.p.Wnode.BufferSize = sizeof(trace);
    trace.p.Wnode.Guid = kernel_logger;
    trace.p.Wnode.ClientContext = 1;
    trace.p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    trace.p.LogFileMode = EVENT_TRACE_FILE_MODE_CIRCULAR;
    trace.p.MaximumFileSize = 4;        /* MiB */
    trace.p.EnableFlags = EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_DISK_IO_INIT;
    trace.p.LoggerNameOffset = offsetof(__typeof__(trace), name);
    trace.p.LogFileNameOffset = offsetof(__typeof__(trace), file);
}

/* The threads that have started reads, and what the reads in the trace name. */
static DWORD *ids;
static ULONG n_ids, traced_drive;
static ULONG top, top_ours, below, below_ours, strange;

static int by_id(const void *a, const void *b)
{
    DWORD x = *(const DWORD *)a, y = *(const DWORD *)b;

    return x < y ? -1 : x > y;
}

/* A read in the disk events, version 3 of a 64-bit system: the disk at 0, the thread that the request named at 48 */
static VOID WINAPI event(EVENT_RECORD *e)
{
    static const GUID disk_io = { 0x3d6fa8d4, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
    const BYTE *d = e->UserData;
    DWORD number, id;
    BOOL ours;

    if (memcmp(&e->EventHeader.ProviderId, &disk_io, sizeof(disk_io)) || e->EventHeader.EventDescriptor.Opcode != 10)
        return;
    if (e->EventHeader.EventDescriptor.Version != 3 || e->UserDataLength != 52) {
        if (!strange++)
            printf("threadio: a read event of version %u with %u bytes, not the expected 3 with 52\n",
                   e->EventHeader.EventDescriptor.Version, e->UserDataLength);
        return;
    }
    memcpy(&number, d, sizeof(number));
    memcpy(&id, d + 48, sizeof(id));
    ours = bsearch(&id, ids, n_ids, sizeof(*ids), by_id) != NULL;
    if (number == traced_drive) {
        top++;
        top_ours += ours;
    } else {
        below++;
        below_ours += ours;
    }
}

/* Read the trace back and judge what it names; 0: as it has to be */
static int judge(void)
{
    EVENT_TRACE_LOGFILEW log = { 0 };
    TRACEHANDLE h;
    ULONG status;

    qsort(ids, n_ids, sizeof(*ids), by_id);
    log.LogFileName = trace.file;
    log.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD;
    log.EventRecordCallback = event;
    h = OpenTraceW(&log);
    if (h == INVALID_PROCESSTRACE_HANDLE) {
        printf("threadio: cannot open the trace, error %lu\n", GetLastError());
        return 1;
    }
    status = ProcessTrace(&h, 1, NULL, NULL);
    CloseTrace(h);
    if (status) {
        printf("threadio: cannot read the trace, error %lu\n", status);
        return 1;
    }
    printf("THREADIO disk %lu: %lu reads in the trace, %lu name a thread that read; disks below: %lu reads, %lu name one\n",
           traced_drive, top, top_ours, below, below_ours);
    if (strange)
        printf("threadio: %lu read events are not as expected\n", strange);
    if (!top_ours)
        printf("threadio: no read of the disk itself names a thread that read: the check does not work\n");
    if (!below)
        printf("threadio: no read of a disk below is in the trace: nothing was checked\n");
    if (below_ours)
        printf("threadio: requests to the disk below name threads that only happened to run\n");
    return strange || !top_ours || !below || below_ours;
}

static int reads(int drive, ULONG requests, ULONG seconds)
{
    wchar_t path[32];
    GET_LENGTH_INFORMATION len = { 0 };
    TRACEHANDLE session = 0;
    HANDLE collector;
    ULONG started = 0, threads = 0, status;
    ULONGLONG begin;
    DWORD n;

    swprintf_s(path, 32, L"\\\\.\\PhysicalDrive%d", drive);
    disk = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                       FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
    if (disk == INVALID_HANDLE_VALUE || !control(disk, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &n)) {
        printf("threadio: %ls: error %lu\n", path, GetLastError());
        return 1;
    }
    blocks = (ULONGLONG)len.Length.QuadPart / BLOCK;
    if (blocks < LARGEST) {
        printf("threadio: %ls is too small\n", path);
        return 1;
    }
    /* Bound to a port, a read is not cancelled when the thread that started it ends. */
    port = CreateIoCompletionPort(disk, NULL, 0, 1);
    free_slots = CreateSemaphoreW(NULL, 0, SLOTS, NULL);
    InitializeCriticalSection(&lock);
    for (int i = 0; port && free_slots && i < SLOTS; i++) {
        slot *s = calloc(1, sizeof(*s));

        if (s)
            s->data = VirtualAlloc(NULL, LARGEST * BLOCK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!s || !s->data) {
            printf("threadio: no memory\n");
            return 1;
        }
        put_back(s);
    }
    collector = port && free_slots ? CreateThread(NULL, 0, collect, NULL, 0, NULL) : NULL;
    ids = calloc(requests / PER_THREAD + 1, sizeof(*ids));
    traced_drive = (ULONG)drive;
    if (!collector || !ids) {
        printf("threadio: error %lu\n", GetLastError());
        return 1;
    }
    trace_properties();
    if (!GetFullPathNameW(L"threadio.etl", MAX_PATH, trace.file, NULL))
        return 1;
    status = StartTraceW(&session, KERNEL_LOGGER_NAMEW, &trace.p);
    if (status) {
        printf("threadio: the kernel logger does not start, error %lu\n", status);
        return 1;
    }
    printf("THREADIO start: %ls, %llu MiB\n", path, (ULONGLONG)len.Length.QuadPart >> 20);
    fflush(stdout);
    begin = GetTickCount64();
    while (started < requests && GetTickCount64() - begin < seconds * 1000ull) {
        job *j = malloc(sizeof(*j));
        HANDLE t;

        if (!j) {
            InterlockedIncrement(&errors);
            break;
        }
        j->random = threads + 1;
        for (int i = 0; i < PER_THREAD; i++) {
            if (WaitForSingleObject(free_slots, 300000) != WAIT_OBJECT_0) {
                printf("threadio: reads do not complete\n");
                return 1;
            }
            EnterCriticalSection(&lock);
            j->s[i] = unused[--n_unused];
            LeaveCriticalSection(&lock);
        }
        t = CreateThread(NULL, 0, issue, j, 0, &ids[n_ids++]);
        if (!t) {
            printf("threadio: no thread, error %lu\n", GetLastError());
            return 1;
        }
        CloseHandle(t);
        threads++;
        started += PER_THREAD;
        if (!(started % 20000)) {
            printf("THREADIO %lu started, %ld done\n", started, done);
            fflush(stdout);
        }
    }
    for (int i = 0; i < SLOTS; i++)     /* all are back: nothing is under way */
        if (WaitForSingleObject(free_slots, 300000) != WAIT_OBJECT_0) {
            printf("threadio: reads do not complete\n");
            return 1;
        }
    status = ControlTraceW(session, NULL, &trace.p, EVENT_TRACE_CONTROL_STOP);
    PostQueuedCompletionStatus(port, 0, 0, NULL);
    WaitForSingleObject(collector, INFINITE);
    printf("THREADIO requests=%lu done=%ld errors=%ld threads=%lu trace-buffers=%lu lost=%lu stop=%lu seconds=%llu\n", started, done,
           errors, threads, trace.p.BuffersWritten, trace.p.EventsLost, status, (GetTickCount64() - begin) / 1000);
    fflush(stdout);
    return judge() || errors || status || !done;
}

static int fill(const wchar_t *id, const wchar_t *size)
{
    ULONGLONG n = _wcstoui64(size, NULL, 10) / BLOCK, step, a, b;
    BYTE *data = VirtualAlloc(NULL, BLOCK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    HANDLE h = open_ours(id, L"zeros", size, 0);

    if (h == INVALID_HANDLE_VALUE)
        return 1;
    if (!data || !n) {
        printf("threadio: no memory\n");
        return 1;
    }
    /* A step that has no divisor with n goes to every block once. */
    for (step = n * 5 / 13 | 1;; step += 2) {
        for (a = step, b = n; b;) {
            ULONGLONG r = a % b;

            a = b;
            b = r;
        }
        if (a == 1)
            break;
    }
    for (ULONGLONG i = 0; i < n; i++) {
        ULONGLONG at = i * step % n * BLOCK;
        OVERLAPPED o = { 0 };
        DWORD wrote = 0;

        o.Offset = (DWORD)at;
        o.OffsetHigh = (DWORD)(at >> 32);
        memset(data, (int)(i % 255) + 1, BLOCK);
        if (!WriteFile(h, data, BLOCK, &wrote, &o) || wrote != BLOCK) {
            printf("threadio: write error %lu at %llu\n", GetLastError(), at);
            return 1;
        }
    }
    if (!FlushFileBuffers(h)) {
        printf("threadio: flush error %lu\n", GetLastError());
        return 1;
    }
    CloseHandle(h);
    printf("filled %llu blocks\n", n);
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc == 4 && !wcscmp(argv[1], L"fill"))
        return fill(argv[2], argv[3]);
    if (argc >= 3 && argc <= 5 && !wcscmp(argv[1], L"read") && *argv[2] >= '0' && *argv[2] <= '9')
        return reads(_wtoi(argv[2]), argc > 3 ? wcstoul(argv[3], NULL, 10) : 20000, argc > 4 ? wcstoul(argv[4], NULL, 10) : 60);
    printf("threadio fill ID SIZE\nthreadio read N [REQUESTS [SECONDS]]\n");
    return 2;
}
