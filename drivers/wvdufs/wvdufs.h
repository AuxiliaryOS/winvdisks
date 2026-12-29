/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What wvdufs.sys has beside winufs. uke_ufs_storport.c and uke_ufs_hwinit.c in this folder are the files of winufs with
 * the changes for that; all others are compiled from external/winufs.
 */
#pragma once
#include "../../external/winufs/src/uke_ufs.h"

/* write.c: writing to userdata, and the disk that shows it */
VOID WvdUfsConsumeHandoff(_In_ PUKE_UFS_EXTENSION Ext, _In_ PPORT_CONFIGURATION_INFORMATION ConfigInfo);
void WvdUfsEncodeCommand(UKE_UFS_UCD_SLOT *slot, uint8_t tag, uint8_t lun, uint32_t direction, uint32_t len, const uint8_t *cdb,
                         uint8_t cdb_len);
BOOLEAN WvdHideLuns(void);
void WvdLunInquiry(_In_ UCHAR Lun, _In_reads_(6) const UCHAR *Cdb, _Inout_updates_bytes_(Len) UCHAR *Data, _In_ ULONG Len);
int WvdVlunInquiry(const UKE_VLUN *v, const uint8_t *cdb, uint8_t *out, uint32_t alloc);
int WvdVlunReadCapacity16(const UKE_VLUN *v, uint8_t *out, uint32_t alloc);
int WvdVlunUnmap(const UKE_VLUN *v, const UKE_WRITE_LIST *list, const uint8_t *cdb, uint8_t *payload, uint32_t len);

/* rpmb.c */
VOID WvdRpmbReadConfig(_In_ PUKE_UFS_EXTENSION Ext);
BOOLEAN WvdInitController(_In_ PUKE_UFS_EXTENSION Ext, _In_ BOOLEAN Passive);
BOOLEAN WvdRpmbLun(_In_ PUKE_UFS_EXTENSION Ext, _In_ UCHAR Lun);
BOOLEAN WvdRpmbAllowed(_In_ PUKE_UFS_EXTENSION Ext, _In_ const UCHAR *Cdb, _In_ ULONG Bytes, _In_opt_ const UCHAR *Frames);
void WvdCacheWrite(UKE_UFS_CACHE *cache, uint8_t lun);

/* uke_ufs_hwinit.c: static in winufs, here for rpmb.c, too */
BOOLEAN UkeUfsReadDescriptorRuntime(_In_ PUKE_UFS_EXTENSION Ext, _In_ UCHAR Idn, _In_ UCHAR Index, _Out_writes_bytes_(MaxLen) PUCHAR OutBuf,
                                    _In_ ULONG MaxLen, _Out_ PULONG OutActualLen);
VOID UkeUfsRpmbClearUnitAttention(_In_ PUKE_UFS_EXTENSION Ext);
