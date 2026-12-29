/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Nonpaged, because images on the boot disk are read on the way to the page file. */
#include <ntddk.h>
#include "wvd_int.h"

#define WVD_TAG 'dvWw'

void *wvd_alloc(size_t size)
{
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, WVD_TAG);
}

void wvd_random(void *buf, size_t len)
{
    UCHAR *p = buf;

    while (len) {
        size_t n = min(len, sizeof(UUID));
        UUID id;

        if (!NT_SUCCESS(ExUuidCreate(&id)))     /* still unique on this machine */
            *(LARGE_INTEGER *)&id = KeQueryPerformanceCounter(NULL);
        RtlCopyMemory(p, &id, n);
        p += n;
        len -= n;
    }
}

void wvd_free(void *p)
{
    if (p)
        ExFreePoolWithTag(p, WVD_TAG);
}

typedef struct large_stack {
    int (*fn)(void *arg);
    void *arg;
    int result;
} large_stack;

static VOID on_large_stack(PVOID ctx)
{
    large_stack *l = ctx;

    l->result = l->fn(l->arg);
}

int wvd_on_large_stack(int (*fn)(void *arg), void *arg)
{
    large_stack l = { fn, arg, WVD_ENOMEM };

    /* TRUE: when there is no memory for the stack now, wait for it. */
    return NT_SUCCESS(KeExpandKernelStackAndCalloutEx(on_large_stack, &l, MAXIMUM_EXPANSION_SIZE, TRUE, NULL)) ? l.result : WVD_ENOMEM;
}

/* For fs/km/km.c: */
void wvd_clock(int64_t *seconds, uint32_t *nanoseconds);
void wvd_uptime(int64_t *seconds, uint32_t *nanoseconds);
void wvd_fatal(void);
void wvd_vlog(const char *fmt, va_list ap);

/* Since the start of the system */
void wvd_uptime(int64_t *seconds, uint32_t *nanoseconds)
{
    ULONGLONG t = KeQueryInterruptTime();

    *seconds = t / 10000000;
    *nanoseconds = (uint32_t)(t % 10000000) * 100;
}

/* Since 1970 */
void wvd_clock(int64_t *seconds, uint32_t *nanoseconds)
{
    LARGE_INTEGER t;

    KeQuerySystemTimePrecise(&t);
    t.QuadPart -= 116444736000000000ll;
    *seconds = t.QuadPart / 10000000;
    *nanoseconds = (uint32_t)(t.QuadPart % 10000000) * 100;
}

/* A bug in a file system: going on might damage it. */
void wvd_fatal(void)
{
    RtlFailFast(FAST_FAIL_FATAL_APP_EXIT);
}

void wvd_vlog(const char *fmt, va_list ap)
{
    vDbgPrintExWithPrefix("winvdisks: ", DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, fmt, ap);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "\n");
}
