/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef KM_STDLIB_H
#define KM_STDLIB_H
#include <stddef.h>
#define malloc wfs_malloc
#define calloc wfs_calloc
#define realloc wfs_realloc
#define free wfs_free
#define abort wfs_abort
void *malloc(size_t);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void free(void *);
_Noreturn void abort(void);
#endif
