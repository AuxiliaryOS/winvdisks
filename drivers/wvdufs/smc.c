/* SPDX-License-Identifier: GPL-2.0-only AND MIT */
/*
 * In place of external/winufs/src/uke_ufs_smc.c, whose SMC is clang assembly: here it is in smc_arm64.asm.
 * The other functions are copied from there (MIT).
 */
#include "../../external/winufs/src/uke_ufs.h"

void UkeUfsScmSleepMs(void *ctx, uint32_t ms)
{
    (void)ctx;
    StorPortStallExecution(ms * 1000u);
}

uint32_t UkeUfsIceRead(void *ctx, uint32_t offset)
{
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)ctx;

    return StorPortReadRegisterUlong(ext, (PULONG)((PUCHAR)ext->MmioBase + UKE_ICE_OFFSET_IN_UFS + offset));
}

void UkeUfsIceWrite(void *ctx, uint32_t offset, uint32_t value)
{
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)ctx;

    StorPortWriteRegisterUlong(ext, (PULONG)((PUCHAR)ext->MmioBase + UKE_ICE_OFFSET_IN_UFS + offset), value);
}

void UkeUfsIceDelayUs(void *ctx, uint32_t us)
{
    (void)ctx;
    StorPortStallExecution(us);
}
