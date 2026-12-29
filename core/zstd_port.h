/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Included ahead of every zstd file: its memory comes from wvd_alloc, in user mode and in the kernel. */
#ifndef WVD_ZSTD_PORT_H
#define WVD_ZSTD_PORT_H

#include <stddef.h>

void *wvd_alloc(size_t size);
void wvd_free(void *p);

#define ZSTD_DEPS_MALLOC
#define ZSTD_malloc(s) wvd_alloc(s)
#define ZSTD_calloc(n, s) wvd_alloc((n) * (s))
#define ZSTD_free(p) wvd_free(p)

#endif
