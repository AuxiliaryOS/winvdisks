/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef KM_STRING_H
#define KM_STRING_H
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
#define explicit_bzero wfs_explicit_bzero
void explicit_bzero(void *, size_t);
/* Names of our own: the kernel has some of these, too. */
#define memchr wfs_memchr
#define strlen wfs_strlen
#define strcmp wfs_strcmp
#define strncmp wfs_strncmp
#define strchr wfs_strchr
#define strrchr wfs_strrchr
#define strcpy wfs_strcpy
#define strncpy wfs_strncpy
#define strlcpy wfs_strlcpy
#define strdup wfs_strdup
#define strtok_r wfs_strtok_r
#define strerror wfs_strerror
void *memchr(const void *, int, size_t);
size_t strlen(const char *);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strchr(const char *, int);
char *strrchr(const char *, int);
char *strcpy(char *, const char *);
char *strncpy(char *, const char *, size_t);
size_t strlcpy(char *, const char *, size_t);
char *strdup(const char *);
char *strtok_r(char *, const char *, char **);
const char *strerror(int);
#endif
