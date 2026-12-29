/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The little of a C library that the file systems use, for the kernel of Windows. core/plat_km.c has the rest. */
#include <stdarg.h>
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void *wvd_alloc(size_t size);                   /* zeros; whole pages from 4 KiB on */
void wvd_free(void *p);
void wvd_clock(int64_t *seconds, uint32_t *nanoseconds);
void wvd_uptime(int64_t *seconds, uint32_t *nanoseconds);
_Noreturn void wvd_fatal(void);
void wvd_vlog(const char *fmt, va_list ap);

int wvd_errno;

/* The size is kept in front. Long buffers begin with a page, as the disk wants them. */
#define LONG_BUFFER 65536u
#define PAGE 4096u
#define SMALL 16u

void *malloc(size_t n)
{
    size_t front = n >= LONG_BUFFER ? PAGE : SMALL;
    uint8_t *p = n > (size_t)1 << 40 ? NULL : wvd_alloc(n + front);

    if (!p)
        return NULL;
    ((size_t *)(p + front))[-1] = n;
    return p + front;
}

void *calloc(size_t n, size_t size)
{
    return size && n > SIZE_MAX / size ? NULL : malloc(n * size);
}

void free(void *q)
{
    if (q)
        wvd_free((uint8_t *)q - (((size_t *)q)[-1] >= LONG_BUFFER ? PAGE : SMALL));
}

void *realloc(void *q, size_t n)
{
    void *p = malloc(n);

    if (p && q) {
        size_t old = ((size_t *)q)[-1];

        memcpy(p, q, old < n ? old : n);
        free(q);
    }
    return p;
}

void abort(void) { wvd_fatal(); }

int kernel_clock_gettime(int clock, struct timespec *t)
{
    int64_t s;
    uint32_t ns;

    if (clock == CLOCK_MONOTONIC)
        wvd_uptime(&s, &ns);
    else
        wvd_clock(&s, &ns);
    t->tv_sec = s;
    t->tv_nsec = ns;
    return 0;
}

void wvd_shim_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    wvd_vlog(fmt, ap);
    va_end(ap);
}

void *memchr(const void *p, int c, size_t n)
{
    for (const uint8_t *s = p; n; s++, n--)
        if (*s == (uint8_t)c)
            return (void *)s;
    return NULL;
}
void explicit_bzero(void *p, size_t n)
{
    memset(p, 0, n);
    __asm__ volatile("" : : "r"(p) : "memory");
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strncmp(const char *a, const char *b, size_t n)
{
    for (; n && *a && *a == *b; n--)
        a++, b++;
    return n ? (uint8_t)*a - (uint8_t)*b : 0;
}
int strcmp(const char *a, const char *b) { return strncmp(a, b, SIZE_MAX); }
char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c)
            return (char *)s;
        if (!*s)
            return NULL;
    }
}
char *strrchr(const char *s, int c)
{
    const char *at = NULL;

    for (;; s++) {
        if (*s == (char)c)
            at = s;
        if (!*s)
            return (char *)at;
    }
}
char *strcpy(char *to, const char *from) { memcpy(to, from, strlen(from) + 1); return to; }
char *strncpy(char *to, const char *from, size_t n)
{
    size_t i = 0;

    for (; i < n && from[i]; i++)
        to[i] = from[i];
    for (; i < n; i++)
        to[i] = 0;
    return to;
}
size_t strlcpy(char *to, const char *from, size_t n)
{
    size_t len = strlen(from), some = n && len >= n ? n - 1 : len;

    if (n) {
        memcpy(to, from, some);
        to[some] = 0;
    }
    return len;
}
char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);

    return p ? memcpy(p, s, n) : NULL;
}
char *strtok_r(char *s, const char *between, char **state)
{
    char *start;

    if (!s)
        s = *state;
    while (*s && strchr(between, *s))
        s++;
    if (!*s) {
        *state = s;
        return NULL;
    }
    start = s;
    while (*s && !strchr(between, *s))
        s++;
    if (*s)
        *s++ = 0;
    *state = s;
    return start;
}
const char *strerror(int e)
{
    static const char *const names[] = { [0] = "ok", [EIO] = "EIO", [ENOMEM] = "ENOMEM", [EINVAL] = "EINVAL", [ENOSPC] = "ENOSPC", [EROFS] = "EROFS",
                                         [ENOENT] = "ENOENT", [EEXIST] = "EEXIST", [ENOTSUP] = "ENOTSUP", [EUCLEAN] = "EUCLEAN", [ENOKEY] = "ENOKEY" };

    return e >= 0 && e < (int)(sizeof(names) / sizeof(names[0])) && names[e] ? names[e] : "error";
}
