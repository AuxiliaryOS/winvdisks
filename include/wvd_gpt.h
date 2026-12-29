/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Finding one partition by its GUID in a GPT that nobody else reads for us: on a disk that wvdhide.sys keeps from Windows,
 * partmgr.sys is above the filter. core/gpt.c has no kernel types, so that the host test can give it any table.
 */
#ifndef WVD_GPT_H
#define WVD_GPT_H

#include <stdint.h>

#define WVD_GPT_SECTOR_MOST 4096u
#define WVD_GPT_ENTRIES (128u * 1024u)  /* bytes of an entry array, at most */
/* What work must hold, aligned to WVD_GPT_SECTOR_MOST: one header sector and the entries of both copies */
#define WVD_GPT_WORK (WVD_GPT_SECTOR_MOST + 2u * WVD_GPT_ENTRIES)

#define WVD_GPT_CORRUPT 1               /* no table that can be used */

/* notes */
#define WVD_GPT_BACKUP_UNUSABLE 1u      /* the primary is used */
#define WVD_GPT_PRIMARY_UNUSABLE 2u     /* the backup is used */
#define WVD_GPT_DIFFER 4u               /* two whole copies that differ: neither is used */

/*
 * len bytes at offset into buf, all of them. offset and len are multiples of the sector size, len is at least one sector, and
 * buf is aligned to it. 0, or a negative error of the caller, which is handed on.
 */
typedef int (*wvd_gpt_read)(void *ctx, uint64_t offset, void *buf, uint32_t len);

typedef struct wvd_gpt_found {
    uint32_t count;                     /* how often the GUID is there */
    uint64_t start, size;               /* bytes, of the first */
    uint32_t notes;
    int primary, backup;                /* what became of each copy: 0, WVD_GPT_CORRUPT or the error of the read */
} wvd_gpt_found;

/*
 * sector and length of the disk as it says itself. A copy counts when signature, revision, sizes, header CRC, its own LBA, the
 * bounds within the disk and the CRC of the entries fit. The primary if it counts, else the backup at the last sector; two
 * that count and differ are not used. 0 and *out filled, WVD_GPT_CORRUPT, or the error of the read of the primary.
 */
int wvd_gpt_find(wvd_gpt_read read, void *ctx, uint32_t sector, uint64_t length, const uint8_t guid[16], void *work,
                 wvd_gpt_found *out);

#endif
