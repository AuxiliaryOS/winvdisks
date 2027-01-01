// SPDX-License-Identifier: MIT
/*
 * src/uke_ufs_storport.c of winufs, changed for wvdufs.sys: calls to write.c and rpmb.c (Wvd...), UNMAP on the disk with
 * the decrypted userdata, and requests for the RPMB. After a new version of winufs, bring its changes over by hand.
 */
#include "wvdufs.h"
#include <ntddscsi.h>

ULONG DriverEntry(_In_ PVOID DriverObject, _In_ PVOID RegistryPath);
HW_FIND_ADAPTER UkeUfsFindAdapter;
HW_INITIALIZE UkeUfsHwInitialize;
HW_PASSIVE_INITIALIZE_ROUTINE UkeUfsPassiveInitialize;
HW_BUILDIO UkeUfsBuildIo;
HW_STARTIO UkeUfsStartIo;
HW_INTERRUPT UkeUfsInterrupt;
HW_RESET_BUS UkeUfsResetBus;
HW_ADAPTER_CONTROL UkeUfsAdapterControl;

static INTERFACE_TYPE WvdMapBusForRange(
    _In_ PUKE_UFS_EXTENSION Ext,
    _In_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ ACCESS_RANGE r,
    _Out_ PVOID *OutMapped
) {
    static const INTERFACE_TYPE fallbacks[2] = { (INTERFACE_TYPE)15 /* PNPBus */, (INTERFACE_TYPE)0 /* Internal */ };
    INTERFACE_TYPE bus = ConfigInfo->AdapterInterfaceType;
    PVOID mapped = StorPortGetDeviceBase(
        Ext,
        bus,
        ConfigInfo->SystemIoBusNumber,
        r.RangeStart,
        r.RangeLength,
        FALSE
    );
    if (mapped != NULL) {
        *OutMapped = mapped;
        return bus;
    }
    for (ULONG j = 0; j < 2u; ++j) {
        if (fallbacks[j] == bus) continue;
        mapped = StorPortGetDeviceBase(
            Ext,
            fallbacks[j],
            ConfigInfo->SystemIoBusNumber,
            r.RangeStart,
            r.RangeLength,
            FALSE
        );
        if (mapped != NULL) {
            *OutMapped = mapped;
            return fallbacks[j];
        }
    }
    *OutMapped = NULL;
    return bus;
}

static BOOLEAN UkeUfsMapRange(
    _In_ PUKE_UFS_EXTENSION Ext,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _Out_ INTERFACE_TYPE *OutMapBus
) {
    ULONG i;
    ULONG count = ConfigInfo->NumberOfAccessRanges;
    *OutMapBus = ConfigInfo->AdapterInterfaceType;
    if (ConfigInfo->AccessRanges == NULL) {
        return FALSE;
    }
    for (i = 0; i < count; ++i) {
        ACCESS_RANGE r = (*ConfigInfo->AccessRanges)[i];
        if (r.RangeInMemory && r.RangeLength >= SM8750_BAR_MIN &&
            r.RangeStart.QuadPart == SM8750_UFS_BASE) {
            PVOID mapped = NULL;
            INTERFACE_TYPE mapBus = WvdMapBusForRange(Ext, ConfigInfo, r, &mapped);
            if (mapped != NULL) {
                Ext->MmioBase = mapped;
                Ext->MmioLength = r.RangeLength;
                if (Sm8750Supported(UkeUfsRegRead(Ext, UFS_REG_VER),
                                    UkeUfsRegRead(Ext, UFS_QCOM_REG_HW_VERSION),
                                    UkeUfsRegRead(Ext, UFS_REG_CAP))) {
                    *OutMapBus = mapBus;
                    return TRUE;
                }
                StorPortFreeDeviceBase(Ext, mapped);
                Ext->MmioBase = NULL;
                Ext->MmioLength = 0u;
            }
        }
    }
    return FALSE;
}

static BOOLEAN UkeUfsAllocatePool(
    _In_ PUKE_UFS_EXTENSION Ext,
    _In_ PPORT_CONFIGURATION_INFORMATION ConfigInfo
) {
    ULONG poolBytes = Ext->PoolBytes;
    ULONG cap = UkeUfsRegRead(Ext, UFS_REG_CAP);
    PVOID raw;
    STOR_PHYSICAL_ADDRESS phys;
    ULONG physLen = 0u;
    ULONG_PTR rawVirt;
    ULONG_PTR alignDelta;

    if (Ext->DumpMode != 0u && ConfigInfo->DumpRegion.VirtualBase != NULL &&
        ConfigInfo->DumpRegion.Length >= poolBytes) {
        raw = ConfigInfo->DumpRegion.VirtualBase;
        phys = ConfigInfo->DumpRegion.PhysicalBase;
        physLen = ConfigInfo->DumpRegion.Length;
    } else {
        raw = StorPortGetUncachedExtension(Ext, ConfigInfo, poolBytes);
        if (raw == NULL) {
            return FALSE;
        }
        phys = StorPortGetPhysicalAddress(Ext, NULL, raw, &physLen);
    }
    if (phys.QuadPart == 0 || physLen < poolBytes ||
        !UkeUfsDmaRangeValid((uint64_t)phys.QuadPart, poolBytes, cap)) {
        return FALSE;
    }
    rawVirt = (ULONG_PTR)raw;
    /* Align the DMA address. The CPU only needs DWORD alignment for these buffers. */
    alignDelta = (ULONG_PTR)((0ull - (uint64_t)phys.QuadPart) & 4095ull);
    if (((rawVirt + alignDelta) & 3u) != 0u) {
        return FALSE;
    }
    Ext->RawUncachedBase = raw;
    Ext->PoolVirt = (PUCHAR)(rawVirt + alignDelta);
    Ext->PoolPhys.QuadPart = phys.QuadPart + (LONGLONG)alignDelta;
    UkeUfsMemZero(Ext->PoolVirt, poolBytes - (ULONG)alignDelta);

    Ext->Utrl = (UKE_UFSHCI_UTRD*)Ext->PoolVirt;
    Ext->Utmrl = (UKE_UFSHCI_UTMRD*)(Ext->PoolVirt + 1024u);
    Ext->Ucds = (UKE_UFS_UCD_SLOT*)(Ext->PoolVirt + 4096u);
    Ext->UcdsPhysBase = (UINT64)Ext->PoolPhys.QuadPart + 4096ull;
    if (Ext->DumpMode == 0u) {
        ULONG rpmbOff = 4096u + (UFS_MAX_TRD_SLOTS * UFS_UCD_SLOT_STRIDE_BYTES);
        Ext->RpmbBounceVirt = Ext->PoolVirt + rpmbOff;
        Ext->RpmbBouncePhys = (UINT64)Ext->PoolPhys.QuadPart + (UINT64)rpmbOff;
        Ext->ScmShm.Virt = Ext->PoolVirt + rpmbOff + UFS_RPMB_BOUNCE_BYTES;
        Ext->ScmShm.Phys = (UINT64)Ext->PoolPhys.QuadPart + rpmbOff + UFS_RPMB_BOUNCE_BYTES;
        Ext->ScmShm.Retained = 0u;
    } else {
        Ext->DumpBounceVirt = (PUCHAR)Ext->Ucds + UFS_UCD_SLOT_STRIDE_BYTES;
        Ext->DumpBouncePhys = Ext->UcdsPhysBase + UFS_UCD_SLOT_STRIDE_BYTES;
    }
    return TRUE;
}

static PUKE_UFS_SRB_EXT UkeUfsRequestContext(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Srb) {
    return Ext->DumpMode != 0u ? &Ext->DumpSrb : (PUKE_UFS_SRB_EXT)SrbGetMiniportContext(Srb);
}

static PVOID UkeUfsRequestBuffer(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Srb) {
    PVOID buffer = NULL;
    if (StorPortGetSystemAddress(Ext, (PSCSI_REQUEST_BLOCK)Srb, &buffer) == STOR_STATUS_SUCCESS &&
        buffer != NULL) {
        return buffer;
    }
    /*
     * With STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE (dump port, or a key handoff) DataBuffer is a system
     * address; StorPort's own enumeration requests (REPORT LUNS) have no MDL for StorPortGetSystemAddress.
     */
    return (Ext->DumpMode != 0u || Ext->Handoff.Valid) ? SrbGetDataBuffer(Srb) : NULL;
}

static VOID UkeUfsCompleteWithSense(
    _In_ PUKE_UFS_EXTENSION Ext,
    _In_ PVOID Srb,
    _In_ UCHAR SrbStatus,
    _In_ UCHAR ScsiStatus,
    _In_ UCHAR SenseKey,
    _In_ UCHAR Asc,
    _In_ UCHAR Ascq
) {
    UCHAR* sense = (UCHAR*)SrbGetSenseInfoBuffer(Srb);
    UCHAR senseLen = SrbGetSenseInfoBufferLength(Srb);
    if (sense != NULL && senseLen >= 14u) {
        UkeUfsMemZero(sense, senseLen);
        sense[0] = 0x70u;
        sense[2] = SenseKey;
        sense[7] = 10u;
        sense[12] = Asc;
        sense[13] = Ascq;
        SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
    }
    SrbSetScsiStatus(Srb, ScsiStatus);
    SrbSetSrbStatus(Srb, SrbStatus);
    StorPortNotification(RequestComplete, Ext, Srb);
}

/* One power SRB can cover several real LUNs. Keep its slot until the last barrier completes. */
static VOID UkeUfsPrepareFlush(_In_ PUKE_UFS_EXTENSION Ext, _In_ ULONG Slot, _In_ UCHAR Mask) {
    UCHAR lun = UkeUfsPopLun(&Mask);   /* Mask is nonzero */
    Ext->FlushRemaining[Slot] = Mask;
    UkeUfsEncodeFlush(&Ext->Ucds[Slot], (uint8_t)Slot, lun);
    UkeUfsEncodeUtrd(&Ext->Utrl[Slot], Ext->UcdsPhysBase + (uint64_t)Slot * UFS_UCD_SLOT_STRIDE_BYTES,
                     UFS_TRD_DD_NONE, UFS_UCD_RESP_OFFSET_BYTES, UFS_UCD_RESP_MAX_BYTES,
                     UFS_UCD_PRDT_OFFSET_BYTES, 0u);
}

/* Serialize marking writes with handing the descriptor to the controller and with its completion. */
static VOID UkeUfsRingSlot(_In_ PUKE_UFS_EXTENSION Ext, _In_ ULONG Slot) {
    const UKE_UFSHCI_COMMAND_UPIU* cmd = (const UKE_UFSHCI_COMMAND_UPIU*)Ext->Ucds[Slot].ReqBytes;
    UCHAR lun = cmd->Hdr.Lun;
    if (cmd->Cdb[0] == 0x35u) {
        Ext->FlushThrough[Slot] = Ext->Cache.Writes[lun];
    } else if (cmd->Hdr.Flags & UFS_UPIU_CMD_FLAG_WRITE) {
        WvdCacheWrite(&Ext->Cache, lun);
    }
    UkeUfsMemBarrier();
    UkeUfsRegWrite(Ext, UFS_REG_UTRLDBR, 1u << Slot);
}

static VOID UkeUfsCompleteSlot(
    _In_ PUKE_UFS_EXTENSION Ext,
    _In_ ULONG Slot,
    _In_ BOOLEAN Fatal
) {
    PVOID srb = Ext->SlotSrbs[Slot];
    const UKE_UFSHCI_COMMAND_UPIU* cmd = (const UKE_UFSHCI_COMMAND_UPIU*)Ext->Ucds[Slot].ReqBytes;
    PUKE_UFS_SRB_EXT srbExt;
    UKE_UFS_DECODED_RESULT res;
    UCHAR srbStatus = SRB_STATUS_ERROR;

    if (srb == NULL) {
        Ext->ActiveSlotMask &= ~(1u << Slot);
        return;
    }

    srbExt = UkeUfsRequestContext(Ext, srb);
    UkeUfsDecodeResponse(&Ext->Utrl[Slot], &Ext->Ucds[Slot], &res);
    if (cmd->Cdb[0] == 0x35u) {
        BOOLEAN scsi = SrbGetSrbFunction(srb) == SRB_FUNCTION_EXECUTE_SCSI;
        if (!Fatal && UkeUfsFlushSucceeded(&res)) {
            UCHAR remaining = Ext->FlushRemaining[Slot];
            UkeUfsCacheFlushed(&Ext->Cache, cmd->Hdr.Lun, Ext->FlushThrough[Slot]);
            if (remaining != 0u) {
                /* The interrupt lock is already held. The same SRB still owns the slot. */
                if (remaining & Ext->ResetLuns) {
                    /* Do not start a new command on a unit being reset. Leave its writes dirty. */
                    srbStatus = SRB_STATUS_BUS_RESET;
                    goto Complete;
                }
                if (!Ext->AdapterReady || Ext->InReset || Ext->ControllerStopped ||
                    (UkeUfsRegRead(Ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS) != 0u) goto Complete;
                UkeUfsPrepareFlush(Ext, Slot, remaining);
                UkeUfsRingSlot(Ext, Slot);
                return;
            }
            if (scsi) SrbSetScsiStatus(srb, SCSISTAT_GOOD);
            srbStatus = SRB_STATUS_SUCCESS;
            goto Complete;
        }
        /* Power and flush SRBs have no CDB or SCSI sense buffer. */
        if (!scsi || Fatal || (res.ScsiStatus == SCSISTAT_GOOD)) goto Complete;
    }
    if (Fatal || res.Ocs != UFS_TRD_OCS_SUCCESS || res.UpiuTransType != UFS_UPIU_TX_RESPONSE) {
        SrbSetScsiStatus(srb, 0u);
        srbStatus = SRB_STATUS_INTERNAL_ERROR;
        goto Complete;
    }

    if ((res.UpiuFlags & UFS_UPIU_RSP_FLAG_OVERFLOW) != 0u) {
        SrbSetScsiStatus(srb, res.ScsiStatus);
        srbStatus = SRB_STATUS_DATA_OVERRUN;
        goto Complete;
    }
    if ((res.UpiuFlags & UFS_UPIU_RSP_FLAG_UNDERFLOW) != 0u) {
        if (res.ResidualCount > SrbGetDataTransferLength(srb)) {
            SrbSetScsiStatus(srb, 0u);
            srbStatus = SRB_STATUS_INTERNAL_ERROR;
            goto Complete;
        }
        if (res.ResidualCount != 0u) {
            SrbSetDataTransferLength(srb, SrbGetDataTransferLength(srb) - res.ResidualCount);
        }
    }

    if (res.ScsiStatus == SCSISTAT_GOOD && res.UpiuResponse == 0u && srbExt != NULL) {
        ULONG xferLen = SrbGetDataTransferLength(srb);
        PVOID dataBuf = srbExt->MappedBuffer;
        if (srbExt->UsedBounce && (SrbGetSrbFlags(srb) & SRB_FLAGS_DATA_IN) != 0u) {
            if (dataBuf == NULL) {
                srbStatus = SRB_STATUS_INTERNAL_ERROR;
                goto Complete;
            }
            if (xferLen != 0u) {
                StorPortCopyMemory(dataBuf, Ext->DumpMode != 0u ? Ext->DumpBounceVirt :
                                   Ext->Ucds[Slot].TailPad, xferLen);
            }
        }
        if (srbExt->CdbOpcode == 0x12u && dataBuf != NULL && xferLen != 0u) {
            WvdLunInquiry(srbExt->Lun, (const UCHAR *)SrbGetCdb(srb), (PUCHAR)dataBuf, xferLen);
        }
        if (srbExt->CdbOpcode == 0xA0u) {
            Ext->VlunDiag[0]++;
            if (dataBuf == NULL) Ext->VlunDiag[1]++;
        }
        if (srbExt->CdbOpcode == 0xA0u && Ext->Vlun.Enabled && dataBuf != NULL) {
            /* REPORT LUNS: list the virtual userdata LUN too */
            int n = UkeVlunPatchReportLuns(Ext->Vlun.Lun, (uint8_t*)dataBuf, xferLen, srbExt->AllocLength);
            Ext->VlunDiag[2] = (ULONG)n;
            if (n < 0) {
                Ext->Vlun.Enabled = 0u;     /* the device uses that LUN number itself */
            } else if ((ULONG)n > xferLen) {
                SrbSetDataTransferLength(srb, (ULONG)n);
            }
        }
        if (!UkeUfsCanWriteLun(Ext, srbExt->Lun) &&
            (srbExt->CdbOpcode == 0x1Au || srbExt->CdbOpcode == 0x5Au)) {
            if (dataBuf != NULL) {
                if (srbExt->CdbOpcode == 0x1Au && xferLen >= 4u) {
                    ((UCHAR*)dataBuf)[2] |= 0x80u; /* MODE SENSE(6) WP */
                } else if (srbExt->CdbOpcode == 0x5Au && xferLen >= 8u) {
                    ((UCHAR*)dataBuf)[3] |= 0x80u; /* MODE SENSE(10) WP */
                }
            }
        }
    }

    SrbSetScsiStatus(srb, res.ScsiStatus);
    if (res.UpiuResponse == 0u && res.ScsiStatus == 0u) {
        srbStatus = (res.ResidualCount != 0u &&
                     (Ext->DumpMode != 0u || (SrbGetSrbFlags(srb) & SRB_FLAGS_DATA_OUT) != 0u))
                        ? SRB_STATUS_DATA_OVERRUN : SRB_STATUS_SUCCESS;
    } else if (res.ScsiStatus == SCSISTAT_CHECK_CONDITION) {
        UCHAR* senseBuf = (UCHAR*)SrbGetSenseInfoBuffer(srb);
        UCHAR senseMax = SrbGetSenseInfoBufferLength(srb);
        srbStatus = SRB_STATUS_ERROR;
        if (senseBuf != NULL && senseMax > 0u && res.SenseLength > 0u) {
            ULONG copy = (res.SenseLength < senseMax) ? res.SenseLength : senseMax;
            StorPortCopyMemory(senseBuf, res.SenseData, copy);
            srbStatus |= SRB_STATUS_AUTOSENSE_VALID;
        }
    } else if (res.ScsiStatus == SCSISTAT_BUSY || res.ScsiStatus == SCSISTAT_QUEUE_FULL) {
        srbStatus = SRB_STATUS_BUSY;
    }

Complete:
    SrbSetSrbStatus(srb, srbStatus);
    if (srbExt != NULL) {
        srbExt->Active = FALSE;
    }
    UkeUfsMemBarrier();
    Ext->SlotSrbs[Slot] = NULL;
    Ext->ActiveSlotMask &= ~(1u << Slot);
    StorPortNotification(RequestComplete, Ext, srb);
}

typedef struct _UKE_UFS_SUBMIT_CTX {
    ULONG Slot;
    PVOID Srb;
} UKE_UFS_SUBMIT_CTX, *PUKE_UFS_SUBMIT_CTX;

static STOR_SYNCHRONIZED_ACCESS UkeUfsSubmitSlotSynced;
static BOOLEAN UkeUfsSubmitSlotSynced(_In_ PVOID HwDeviceExtension, _In_ PVOID Context) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)HwDeviceExtension;
    PUKE_UFS_SUBMIT_CTX ctx = (PUKE_UFS_SUBMIT_CTX)Context;
    ULONG bit = (1u << ctx->Slot);
    if (!ext->AdapterReady || ext->ControllerStopped || ext->InReset ||
        (ext->ActiveSlotMask & bit) != 0u ||
        (UkeUfsRegRead(ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS) != 0u) {
        return FALSE;
    }
    ext->SlotSrbs[ctx->Slot] = ctx->Srb;
    ext->ActiveSlotMask |= bit;
    UkeUfsRingSlot(ext, ctx->Slot);
    return TRUE;
}

static BOOLEAN UkeUfsPollDumpSlot(_In_ PUKE_UFS_EXTENSION Ext, _In_ ULONG Slot, _In_ ULONG TimeoutUs) {
    ULONG bit = 1u << Slot;

    if ((UkeUfsRegRead(Ext, UFS_REG_UTRLDBR) & bit) == 0u &&
        (UkeUfsRegRead(Ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS) == 0u) {
        UkeUfsRegWrite(Ext, UFS_REG_IS, UFS_IE_RUNTIME_MASK);
        UkeUfsRingSlot(Ext, Slot);
        if (UkeUfsWaitDoorbell(Ext, bit, TimeoutUs) &&
            (UkeUfsRegRead(Ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS) == 0u) {
            UkeUfsRegWrite(Ext, UFS_REG_IS, UFS_IE_RUNTIME_MASK);
            return TRUE;
        }
    }
    /* A timeout or fatal controller error must prevent descriptor reuse. */
    Ext->AdapterReady = FALSE;
    UkeUfsRegWrite(Ext, UFS_REG_UTRLCLR, ~bit);
    (VOID)UkeUfsStopController(Ext);
    return FALSE;
}

/* Storport serializes StartIo. In half duplex it also holds InterruptLock. */
static BOOLEAN UkeUfsSyncStartIo(_In_ PUKE_UFS_EXTENSION Ext, _In_ PSTOR_SYNCHRONIZED_ACCESS Routine,
                                 _In_opt_ PVOID Context) {
    return Ext->FullDuplex ? StorPortSynchronizeAccess(Ext, Routine, Context) : Routine(Ext, Context);
}

static VOID UkeUfsSubmitSlot(_In_ PUKE_UFS_EXTENSION Ext, _In_ ULONG Slot, _In_ PVOID Srb) {
    UKE_UFS_SUBMIT_CTX ctx;
    ULONG bit = 1u << Slot;
    ctx.Slot = Slot;
    ctx.Srb = Srb;
    if (Ext->DumpMode == 0u) {
        if (!UkeUfsSyncStartIo(Ext, UkeUfsSubmitSlotSynced, &ctx)) {
            PUKE_UFS_SRB_EXT srbExt = UkeUfsRequestContext(Ext, Srb);
            if (srbExt != NULL) {
                srbExt->Active = FALSE;
            }
            SrbSetSrbStatus(Srb, SRB_STATUS_ERROR);
            StorPortNotification(RequestComplete, Ext, Srb);
        }
        return;
    }

    /* Dump port cannot rely on a delivered interrupt. Consume slot 0 before returning. */
    if (UkeUfsPollDumpSlot(Ext, Slot, UFS_DUMP_IO_TIMEOUT_US)) {
        Ext->SlotSrbs[Slot] = Srb;
        Ext->ActiveSlotMask |= bit;
        UkeUfsCompleteSlot(Ext, Slot, FALSE);
    } else {
        Ext->DumpSrb.Active = FALSE;
        SrbSetDataTransferLength(Srb, 0u);
        SrbSetScsiStatus(Srb, 0u);
        SrbSetSrbStatus(Srb, SRB_STATUS_ERROR);
        StorPortNotification(RequestComplete, Ext, Srb);
    }
}

static BOOLEAN UkeUfsSubmitDumpBounce(
    _In_ PUKE_UFS_EXTENSION Ext, _In_ ULONG Slot, _In_ PVOID Srb,
    _In_reads_(CdbLen) const UCHAR* Cdb, _In_ UCHAR CdbLen, _In_ ULONG Direction
) {
    UCHAR lun = SrbGetLun(Srb);
    ULONG total = SrbGetDataTransferLength(Srb);
    ULONG offset = 0u;
    UCHAR chunkCdb[16];
    PUCHAR buffer = NULL;
    UCHAR status = SRB_STATUS_INVALID_REQUEST;
    UCHAR scsiStatus = 0u;
    UKE_UFS_UCD_SLOT* ucd = &Ext->Ucds[Slot];
    UKE_UFSHCI_UTRD* utrd = &Ext->Utrl[Slot];
    uint64_t ucdPhys = Ext->UcdsPhysBase + (uint64_t)Slot * UFS_UCD_SLOT_STRIDE_BYTES;

    if (lun == UFS_UKE_WINDOWS_LUN && Ext->WriteGeometryValid) {
        buffer = UkeUfsRequestBuffer(Ext, Srb);
    }
    /* StartIo has already checked the complete write range and the CDB byte count. */
    while (buffer != NULL && offset < total) {
        UKE_UFS_DECODED_RESULT res;
        ULONG bytes = UkeUfsBuildDumpRwChunk(Cdb, CdbLen, total, offset, Direction, chunkCdb);
        if (bytes == 0u) {
            break;
        }
        if (Direction == UFS_TRD_DD_WRITE) {
            StorPortCopyMemory(Ext->DumpBounceVirt, buffer + offset, bytes);
        }
        WvdUfsEncodeCommand(ucd, (uint8_t)Slot, lun, Direction, bytes, chunkCdb, CdbLen);
        UkeUfsEncodeUtrd(utrd, ucdPhys, Direction, UFS_UCD_RESP_OFFSET_BYTES, UFS_UCD_RESP_MAX_BYTES,
                         UFS_UCD_PRDT_OFFSET_BYTES,
                         UkeUfsAppendPrdtSegment(ucd->Prdt, 1u, 0u, Ext->DumpBouncePhys, bytes));
        status = SRB_STATUS_ERROR;
        if (!UkeUfsPollDumpSlot(Ext, Slot, UFS_DUMP_IO_TIMEOUT_US)) {
            break;
        }
        UkeUfsDecodeResponse(utrd, ucd, &res);
        if (res.Ocs != UFS_TRD_OCS_SUCCESS || res.UpiuTransType != UFS_UPIU_TX_RESPONSE) {
            break;
        }
        scsiStatus = res.ScsiStatus;
        if (res.UpiuResponse != 0u || scsiStatus != SCSISTAT_GOOD || res.ResidualCount != 0u) {
            break;
        }
        if (Direction == UFS_TRD_DD_READ) {
            StorPortCopyMemory(buffer + offset, Ext->DumpBounceVirt, bytes);
        }
        offset += bytes;
    }

    Ext->DumpSrb.Active = FALSE;
    SrbSetDataTransferLength(Srb, offset);
    SrbSetScsiStatus(Srb, scsiStatus);
    SrbSetSrbStatus(Srb, offset == total ? SRB_STATUS_SUCCESS : status);
    StorPortNotification(RequestComplete, Ext, Srb);
    return TRUE;
}

typedef struct _UKE_UFS_CAPTURE {
    PVOID Srbs[UFS_MAX_SCSI_SLOTS];
    ULONG Count;
} UKE_UFS_CAPTURE, *PUKE_UFS_CAPTURE;

/* Under InterruptLock, only after the selected DMA has stopped. */
static VOID UkeUfsCaptureSlots(_In_ PUKE_UFS_EXTENSION Ext, _In_ ULONG Mask, _Out_ PUKE_UFS_CAPTURE Captured) {
    Captured->Count = 0u;
    for (ULONG slot = 0u; slot < Ext->MaxScsiSlots; ++slot) {
        if ((Mask & (1u << slot)) != 0u && Ext->SlotSrbs[slot] != NULL) {
            Captured->Srbs[Captured->Count++] = Ext->SlotSrbs[slot];
            Ext->SlotSrbs[slot] = NULL;
        }
    }
    Ext->ActiveSlotMask &= ~Mask;
    Ext->TaskSlots = 0u;
    Ext->ResetLuns = 0u;
}

static VOID UkeUfsCompleteCaptured(_In_ PUKE_UFS_EXTENSION Ext, _In_ const UKE_UFS_CAPTURE* Captured,
                                    _In_ UCHAR Status) {
    for (ULONG i = 0u; i < Captured->Count; ++i) {
        PVOID srb = Captured->Srbs[i];
        PUKE_UFS_SRB_EXT ctx = UkeUfsRequestContext(Ext, srb);
        if (ctx != NULL) ctx->Active = FALSE;
        SrbSetSrbStatus(srb, Status);
        StorPortNotification(RequestComplete, Ext, srb);
    }
}

static BOOLEAN UkeUfsStopAndCapture(_In_ PUKE_UFS_EXTENSION Ext, _Out_ PUKE_UFS_CAPTURE Captured) {
    if (!UkeUfsStopController(Ext)) {
        /* Keep every SRB and descriptor pinned until a later stop succeeds. */
        Ext->InReset = TRUE;
        Ext->StopFailed = TRUE;
        return FALSE;
    }
    UkeUfsMemBarrier();
    UkeUfsCaptureSlots(Ext, UINT32_MAX, Captured);
    return TRUE;
}

static STOR_SYNCHRONIZED_ACCESS UkeUfsBeginResetSynced;
static BOOLEAN UkeUfsBeginResetSynced(_In_ PVOID HwDeviceExtension, _In_ PVOID Context) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)HwDeviceExtension;
    if (ext->BusResetting || ext->MmioBase == NULL) return FALSE;
    /* Mask UFS_REG_IE BEFORE setting InReset so level-triggered GIC SPIs cannot storm. */
    UkeUfsRegWrite(ext, UFS_REG_IE, 0u);
    (VOID)UkeUfsRegRead(ext, UFS_REG_IE);
    UkeUfsMemBarrier();
    ext->InReset = TRUE;
    ext->AdapterReady = FALSE;
    if (!UkeUfsStopAndCapture(ext, (PUKE_UFS_CAPTURE)Context)) return FALSE;
    ext->BusResetting = TRUE;
    return TRUE;
}

static STOR_SYNCHRONIZED_ACCESS UkeUfsFinishResetSynced;
static BOOLEAN UkeUfsFinishResetSynced(_In_ PVOID HwDeviceExtension, _In_opt_ PVOID Context) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)HwDeviceExtension;
    UNREFERENCED_PARAMETER(Context);
    ext->InReset = FALSE;
    ext->BusResetting = FALSE;
    return ext->AdapterReady;
}

static BOOLEAN UkeUfsResetBusFromStartIo(_In_ PUKE_UFS_EXTENSION Ext) {
    UKE_UFS_CAPTURE captured;
    /* Microsoft boot-drive restriction: disregard bus reset requests in dump/hiber mode. */
    if (Ext->DumpMode != 0u) return Ext->AdapterReady;
    if (!UkeUfsSyncStartIo(Ext, UkeUfsBeginResetSynced, &captured)) return FALSE;
    UkeUfsCompleteCaptured(Ext, &captured, SRB_STATUS_BUS_RESET);
    Ext->AdapterReady = WvdInitController(Ext, FALSE);
    if (Ext->AdapterReady && Ext->Handoff.Valid) {
        UkeUfsActivateMetadataKey(Ext, FALSE);  /* the reset dropped the keyslots */
        Ext->KeyReloads++;
    }
    return UkeUfsSyncStartIo(Ext, UkeUfsFinishResetSynced, NULL);
}

static ULONG UkeUfsAllocSlot(_In_ PUKE_UFS_EXTENSION Ext) {
    ULONG slot;
    for (slot = 0u; slot < Ext->MaxScsiSlots; ++slot) {
        if ((Ext->ActiveSlotMask & (1u << slot)) == 0u && Ext->SlotSrbs[slot] == NULL &&
            (UkeUfsRegRead(Ext, UFS_REG_UTRLDBR) & (1u << slot)) == 0u) {
            return slot;
        }
    }
    return UFS_MAX_TRD_SLOTS;
}

/* Only routing information crosses into dump mode. Never recreate a writable virtual disk there. */
static UKE_UFS_FLUSH_MAP UkeUfsFlushMap(_In_ PUKE_UFS_EXTENSION Ext) {
    UKE_UFS_FLUSH_MAP map = {0};
    if (Ext->DumpMode != 0u) return Ext->DumpData.Flush;
    if (Ext->Vlun.Enabled) {
        map.Enabled = 1u;
        map.Lun = Ext->Vlun.Lun;
        map.RealLun = Ext->Vlun.RealLun;
        map.Writable = (Ext->Crypto.Writable != NULL || Ext->Writable.Count != 0u) ? 1u : 0u;
    }
    return map;
}

typedef struct _UKE_UFS_TASK {
    PVOID Target;
    UCHAR Function;
    UCHAR Lun;
    UCHAR Tag;
    BOOLEAN AlreadyDone;
    ULONG Slots;
    UKE_UFS_CAPTURE Captured;
} UKE_UFS_TASK, *PUKE_UFS_TASK;

/* The ISR can advance a power SRB to another LUN on the same slot. Pin its
 * current command, not the first LUN remembered in the request context. */
static STOR_SYNCHRONIZED_ACCESS UkeUfsBeginTaskSynced;
static BOOLEAN UkeUfsBeginTaskSynced(_In_ PVOID HwDeviceExtension, _In_ PVOID Context) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)HwDeviceExtension;
    PUKE_UFS_TASK task = (PUKE_UFS_TASK)Context;
    if (!ext->AdapterReady || ext->ControllerStopped || ext->InReset ||
        ext->BusResetting || ext->TaskSlots || ext->ResetLuns) return FALSE;

    if (task->Function == UFS_TM_FUNC_ABORT_TASK) {
        ULONG slot;
        const UKE_UFSHCI_COMMAND_UPIU* cmd;
        if (!task->Target) return FALSE;
        for (slot = 0u; slot < ext->MaxScsiSlots; ++slot) {
            if (ext->SlotSrbs[slot] == task->Target) break;
        }
        if (slot == ext->MaxScsiSlots || !(ext->ActiveSlotMask & (1u << slot))) return FALSE;
        if (!(UkeUfsRegRead(ext, UFS_REG_UTRLDBR) & (1u << slot)) &&
            !(UkeUfsRegRead(ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS)) {
            /* The device completed it before the abort acquired InterruptLock. */
            UkeUfsMemBarrier();
            UkeUfsCompleteSlot(ext, slot, FALSE);
            if (ext->SlotSrbs[slot] != task->Target) {
                task->AlreadyDone = TRUE;
                return TRUE;
            }
        }
        cmd = (const UKE_UFSHCI_COMMAND_UPIU*)ext->Ucds[slot].ReqBytes;
        if (cmd->Hdr.Lun >= 8u || cmd->Hdr.TaskTag != slot) return FALSE;
        task->Lun = cmd->Hdr.Lun;
        task->Tag = cmd->Hdr.TaskTag;
        task->Slots = 1u << slot;
    } else {
        UKE_UFS_FLUSH_MAP map = UkeUfsFlushMap(ext);
        int real = UkeUfsTaskLun(&map, task->Lun);
        if (real < 0) return FALSE;
        task->Slots = UkeUfsLunSlots(ext->Ucds, ext->ActiveSlotMask, (UCHAR)real);
        /* REPORT LUNS can disable an alias. Refuse an ambiguous reset if an
         * older request for this address was submitted on a different unit. */
        for (ULONG slot = 0u; slot < ext->MaxScsiSlots; ++slot) {
            PVOID srb = ext->SlotSrbs[slot];
            if (srb && !(task->Slots & (1u << slot)) && SrbGetSrbFunction(srb) != SRB_FUNCTION_POWER &&
                SrbGetLun(srb) == task->Lun) return FALSE;
        }
        task->Lun = (UCHAR)real;
        ext->ResetLuns = (UCHAR)(1u << task->Lun);
    }
    ext->TaskSlots = task->Slots;
    return TRUE;
}

static STOR_SYNCHRONIZED_ACCESS UkeUfsFinishTaskSynced;
static BOOLEAN UkeUfsFinishTaskSynced(_In_ PVOID HwDeviceExtension, _In_ PVOID Context) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)HwDeviceExtension;
    PUKE_UFS_TASK task = (PUKE_UFS_TASK)Context;
    if (!ext->AdapterReady || ext->InReset || ext->ControllerStopped ||
        ext->TaskSlots != task->Slots || (ext->ActiveSlotMask & task->Slots) != task->Slots ||
        (UkeUfsRegRead(ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS)) return FALSE;
    if (task->Function == UFS_TM_FUNC_ABORT_TASK) {
        const UKE_UFSHCI_COMMAND_UPIU* cmd = (const UKE_UFSHCI_COMMAND_UPIU*)ext->Ucds[task->Tag].ReqBytes;
        if (ext->SlotSrbs[task->Tag] != task->Target || cmd->Hdr.Lun != task->Lun ||
            cmd->Hdr.TaskTag != task->Tag) return FALSE;
    } else if (ext->ResetLuns != (1u << task->Lun) ||
               UkeUfsLunSlots(ext->Ucds, ext->ActiveSlotMask, task->Lun) != task->Slots) {
        return FALSE;
    }
    if (task->Slots) {
        UkeUfsRegWrite(ext, UFS_REG_UTRLCLR, ~task->Slots);
        if (!UkeUfsWaitDoorbell(ext, task->Slots, 1000u) ||
            (UkeUfsRegRead(ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS)) return FALSE;
    }
    UkeUfsCaptureSlots(ext, task->Slots, &task->Captured);
    return TRUE;
}

static UCHAR UkeUfsManageTask(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Req, _In_ BOOLEAN Abort) {
    UKE_UFS_TASK task;
    UCHAR failure = Abort ? SRB_STATUS_ABORT_FAILED : SRB_STATUS_ERROR;
    if (Ext->DumpMode != 0u) return !Abort && Ext->AdapterReady ? SRB_STATUS_SUCCESS : failure;
    if (SrbGetPathId(Req) != 0u || SrbGetTargetId(Req) != 0u) return SRB_STATUS_NO_DEVICE;

    task.Function = Abort ? UFS_TM_FUNC_ABORT_TASK : UFS_TM_FUNC_LOGICAL_UNIT_RESET;
    task.Target = Abort ? SrbGetNextSrb(Req) : NULL;
    task.Lun = SrbGetLun(Req);
    task.Tag = 0u;
    task.AlreadyDone = FALSE;
    if (!UkeUfsSyncStartIo(Ext, UkeUfsBeginTaskSynced, &task)) return failure;
    if (task.AlreadyDone) return SRB_STATUS_SUCCESS;
    /* StartIo stays serialized, but full-duplex interrupts can still complete
     * other slots during the TM poll. Only a confirmed stop may unpin on error. */
    if (!UkeUfsSendTaskMgmt(Ext, task.Lun, task.Function, task.Tag) ||
        !UkeUfsSyncStartIo(Ext, UkeUfsFinishTaskSynced, &task)) {
        return UkeUfsResetBusFromStartIo(Ext) ? SRB_STATUS_SUCCESS : failure;
    }
    UkeUfsCompleteCaptured(Ext, &task.Captured, Abort ? SRB_STATUS_ABORTED : SRB_STATUS_BUS_RESET);
    return SRB_STATUS_SUCCESS;
}

_Use_decl_annotations_
ULONG UkeUfsFindAdapter(
    PVOID DeviceExtension,
    PVOID HwContext,
    PVOID BusInformation,
    PCHAR ArgumentString,
    PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    PBOOLEAN Again
) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    UCHAR argDumpMode;
    BOOLEAN dumpConfigValid = FALSE;
    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    *Again = FALSE;

    UkeUfsMemZero(ext, sizeof(*ext));

    /*
     * Detect crash-dump / hibernation / mark-memory / resume mode via BOTH
     * ConfigInfo->DumpMode and HwStorFindAdapter ArgumentString ("dump=1", "hiber=1", etc.).
     */
    if (ConfigInfo->DumpMode != 0u) {
        ext->DumpMode = ConfigInfo->DumpMode;
    } else {
        argDumpMode = UkeUfsParseDumpArgumentString((const char*)ArgumentString);
        ext->DumpMode = argDumpMode;
        if (ext->DumpMode == 0u && ConfigInfo->MiniportDumpData != NULL) {
            ext->DumpMode = DUMP_MODE_CRASH;
        }
    }

    if (ext->DumpMode != 0u) {
        /* Dump/Hiber mode: NEVER access registry; cap pool <= 32 KiB and use single slot 0. */
        ext->MaxScsiSlots = UFS_DUMP_MAX_SCSI_SLOTS;
        ext->InternalSlot = UFS_DUMP_INTERNAL_SLOT;
        ext->PoolBytes = UFS_DUMP_UNCACHED_POOL_BYTES;
        ext->MaxTransferLength = UFS_DUMP_MAX_XFER_BYTES;

        UkeUfsInitDefaultConfig(ext, TRUE);
        dumpConfigValid = UkeUfsCopyDumpConfig(
            (const UKE_UFS_DUMP_PRIVATE_DATA*)ConfigInfo->MiniportDumpData, &ext->Config) != 0;
        if (dumpConfigValid) {
            ext->DumpData = *(const UKE_UFS_DUMP_PRIVATE_DATA*)ConfigInfo->MiniportDumpData;
            UkeUfsSanitizeConfig(ext);
        }
    } else {
        ext->MaxScsiSlots = UFS_MAX_SCSI_SLOTS;
        ext->InternalSlot = UFS_MAX_INTERNAL_SLOT;
        ext->PoolBytes = UFS_UNCACHED_POOL_BYTES;
        ext->MaxTransferLength = UFS_MAX_XFER_BYTES;
        UkeUfsReadConfig(ext);

        ext->DumpData.Magic = UKE_UFS_DUMP_DATA_MAGIC;
        ext->DumpData.Version = UKE_UFS_DUMP_DATA_VERSION;
        ext->DumpData.Size = sizeof(UKE_UFS_DUMP_PRIVATE_DATA);
        ext->DumpData.Config = ext->Config;
    }

    {
        INTERFACE_TYPE mapBus = ConfigInfo->AdapterInterfaceType;
        PORT_CONFIGURATION_INFORMATION handoffCfg;
        if (!UkeUfsMapRange(ext, ConfigInfo, &mapBus)) {
            return SP_RETURN_NOT_FOUND;
        }
        handoffCfg = *ConfigInfo;
        handoffCfg.AdapterInterfaceType = mapBus;
        WvdUfsConsumeHandoff(ext, &handoffCfg);
    }

    ConfigInfo->MaximumTransferLength = ext->MaxTransferLength;
    ConfigInfo->NumberOfPhysicalBreaks =
        (ext->DumpMode != 0u) ? UFS_DUMP_MAX_PRDT_BREAKS : (UFS_MAX_PRDT_ENTRIES - 1u);
    ConfigInfo->AlignmentMask = 3u; /* DWORD alignment for UFSHCI PRDT */
    ConfigInfo->NumberOfBuses = 1u;
    ConfigInfo->InitiatorBusId[0] = 0xFFu;
    ConfigInfo->MaximumNumberOfTargets = 1u;
    ConfigInfo->MaximumNumberOfLogicalUnits = 8u;
    /* Windows 11 Build 26300 storport.sys returns STATUS_NO_MEMORY for IOCTL_STORAGE_RPMB_COMMAND
     * when SrbType == SRB_TYPE_STORAGE_REQUEST_BLOCK (1). Match storufs.sys and use legacy SRB. */
    ConfigInfo->SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
    ConfigInfo->MaxNumberOfIO = ext->MaxScsiSlots;
    ConfigInfo->MaxIOsPerLun = ext->MaxScsiSlots;
    ConfigInfo->InitialLunQueueDepth = (USHORT)ext->MaxScsiSlots;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->Master = TRUE;
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->MultipleRequestPerLu = (ext->DumpMode == 0u) ? TRUE : FALSE;
    ConfigInfo->TaggedQueuing = (ext->DumpMode == 0u) ? TRUE : FALSE;
    /* the virtual userdata LUN fills read buffers itself (synthesized GPT blocks, emulated replies) */
    ConfigInfo->MapBuffers = (ext->DumpMode != 0u || ext->Handoff.Valid) ? STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE :
                                                                         STOR_MAP_NON_READ_WRITE_BUFFERS;
    if ((UkeUfsRegRead(ext, UFS_REG_CAP) & UFS_CAP_64AS) != 0u) {
        ConfigInfo->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;
    }
    ConfigInfo->SynchronizationModel = (ext->DumpMode == 0u && ext->FullDuplex) ? StorSynchronizeFullDuplex :
                                                                                StorSynchronizeHalfDuplex;

    ConfigInfo->RequestedDumpBufferSize = UFS_DUMP_UNCACHED_POOL_BYTES;
    if (!UkeUfsAllocatePool(ext, ConfigInfo)) {
        StorPortFreeDeviceBase(ext, ext->MmioBase);
        ext->MmioBase = NULL;
        return SP_RETURN_ERROR;
    }

    if (ext->DumpMode == DUMP_MODE_MARK_MEMORY || ext->DumpMode == DUMP_MODE_HIBER) {
        /* Storport owns these mappings. Mark the ranges touched by the dump miniport. */
        (VOID)StorPortMarkDumpMemory(ext, ext->RawUncachedBase, ext->PoolBytes, 0u);
        if (dumpConfigValid) {
            (VOID)StorPortMarkDumpMemory(ext, ConfigInfo->MiniportDumpData, sizeof(ext->DumpData), 0u);
        }
    }

    return SP_RETURN_FOUND;
}

/*
 * One GIC SPI delivers every completion to the same CPU; with DPC redirection Storport runs the completion DPCs
 * (class driver, file system, I/O completion) on the CPU that issued each request instead of piling them there.
 */
static VOID UkeUfsInitPerfOpts(_In_ PUKE_UFS_EXTENSION Ext) {
    PERF_CONFIGURATION_DATA perf;
    ULONG want = STOR_PERF_DPC_REDIRECTION;

    UkeUfsMemZero(&perf, sizeof(perf));
    perf.Version = STOR_PERF_VERSION_3;
    perf.Size = sizeof(perf);
    if (StorPortInitializePerfOpts(Ext, TRUE, &perf) != STOR_STATUS_SUCCESS) {
        Ext->PerfOptsResult = 0u;
        return;
    }
    want &= perf.Flags;
    perf.Flags = want;
    Ext->PerfOptsResult = want;
    if (want != 0u && StorPortInitializePerfOpts(Ext, FALSE, &perf) == STOR_STATUS_SUCCESS) {
        Ext->PerfOptsResult |= 0x80000000u;
    }
}

_Use_decl_annotations_
BOOLEAN UkeUfsHwInitialize(PVOID DeviceExtension) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    /*
     * Microsoft boot-drive restriction: in dump/hiber mode the boot device MUST be
     * completely accessible before HwStorInitialize returns (do not defer to PassiveInit).
     */
    if (ext->DumpMode == DUMP_MODE_MARK_MEMORY) {
        /* This pass only tells the dump stack which mappings it must retain. */
        return TRUE;
    }
    if (ext->DumpMode != 0u) {
        if (ext->DumpMode == DUMP_MODE_HIBER && ext->Config.ReadOnlyMode != 0u) {
            return FALSE;
        }
        ext->AdapterReady = UkeUfsInitController(ext, FALSE);
        return ext->AdapterReady;
    }
    UkeUfsInitPerfOpts(ext);
    if (!StorPortEnablePassiveInitialization(ext, UkeUfsPassiveInitialize)) {
        ext->AdapterReady = UkeUfsInitController(ext, FALSE);
        return ext->AdapterReady;
    }
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN UkeUfsPassiveInitialize(PVOID DeviceExtension) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    BOOLEAN ok = WvdInitController(ext, TRUE);
    ext->AdapterReady = ok;
    if (ok) {
        if (ext->Handoff.Valid) {
            UkeUfsActivateMetadataKey(ext, TRUE);    /* the probe would re-run the ICE init under the programmed key */
        } else {
            UkeUfsCryptoProbe(ext);
        }
    }
    return ok;
}

_Use_decl_annotations_
BOOLEAN UkeUfsBuildIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb) {
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(Srb);
    return TRUE;
}

static BOOLEAN UkeUfsStartFlush(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Req, _In_ BOOLEAN All);

/* Normal power-down runs on the interrupt-driven queue, not the polled management slot.
 * Storport owns the actual controller stop/restart. */
static BOOLEAN UkeUfsHandlePowerSrb(_In_ PUKE_UFS_EXTENSION Ext, _In_ PSCSI_REQUEST_BLOCK Srb) {
    STOR_DEVICE_POWER_STATE state;
    STOR_POWER_ACTION action;
    if (Srb->Function == SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        PSRBEX_DATA_POWER power = (PSRBEX_DATA_POWER)SrbGetPrimarySrbExData((PSTORAGE_REQUEST_BLOCK)Srb);
        if (!power || power->Length < SRBEX_DATA_POWER_LENGTH) {
            SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
            StorPortNotification(RequestComplete, Ext, Srb);
            return TRUE;
        }
        state = power->DevicePowerState;
        action = power->PowerAction;
    } else {
        PSCSI_POWER_REQUEST_BLOCK power = (PSCSI_POWER_REQUEST_BLOCK)Srb;
        state = power->DevicePowerState;
        action = power->PowerAction;
    }
    if (state != StorPowerDeviceD0 &&
        (state != StorPowerDeviceUnspecified || action >= StorPowerActionSleep)) {
        return UkeUfsStartFlush(Ext, (PVOID)Srb, TRUE);
    }
    SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
    StorPortNotification(RequestComplete, Ext, Srb);
    return TRUE;
}

/* Complete a request on the virtual userdata LUN that never reaches the device */
static VOID UkeUfsVlunComplete(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Req, _In_ int Bytes) {
    if (Bytes < 0) {
        UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                SCSI_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
        return;
    }
    SrbSetDataTransferLength(Req, (ULONG)Bytes);
    SrbSetScsiStatus(Req, SCSISTAT_GOOD);
    SrbSetSrbStatus(Req, SRB_STATUS_SUCCESS);
    StorPortNotification(RequestComplete, Ext, Req);
}

/* A write the virtual LUN refuses: counted, the first LBA kept for VPD page 0xC2 */
static VOID UkeUfsVlunRefuseWrite(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Req, _In_ const UCHAR* Cdb,
                                  _In_ UCHAR CdbLen) {
    uint64_t lba = 0u;
    uint32_t blocks = 0u;
    Ext->WriteStats.Refused++;
    if (Ext->WriteStats.FirstRefused == ~0ull) {
        Ext->WriteStats.FirstRefused = UkeUfsCdbRwRange(Cdb, CdbLen, &lba, &blocks) ? lba : ~0ull - 1u;
    }
    UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                            SCSI_SENSE_DATA_PROTECT, 0x27u, 0x00u);
}

/*
 * Requests on the virtual LUN: TRUE when completed here, FALSE with *Cdb / *CdbLen / *Lun rewritten to a
 * READ(16) on the real LUN for blocks inside userdata (the metadata key then applies as for LUN 0), or to a
 * WRITE(16) with *VlunWrite set for a write inside the handed-over writable ranges. Cache requests are
 * handled before this function, including those from the dump port.
 */
static BOOLEAN UkeUfsVlunStart(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Req, _Inout_ const UCHAR** Cdb,
                               _Inout_ UCHAR* CdbLen, _Inout_ UCHAR* Lun, _In_ ULONG XferLen,
                               _Out_writes_(16) UCHAR* Rewritten, _Out_ int* FbeCrypt, _Out_ uint8_t* FbeCci,
                               _Out_ uint64_t* FbeDun, _Out_ BOOLEAN* VlunWrite) {
    const UCHAR* cdb = *Cdb;
    PUCHAR buf = (XferLen != 0u) ? (PUCHAR)UkeUfsRequestBuffer(Ext, Req) : NULL;
    uint64_t lba = 0u, real = 0u;
    uint32_t blocks = 0u;
    int kind;

    *FbeCrypt = 0;
    *VlunWrite = FALSE;
    Ext->VlunDiag[3]++;
    Ext->VlunDiag[5] = cdb[0];
    if (XferLen != 0u && buf == NULL) {
        Ext->VlunDiag[4]++;
        SrbSetSrbStatus(Req, SRB_STATUS_INTERNAL_ERROR);
        StorPortNotification(RequestComplete, Ext, Req);
        return TRUE;
    }
    if (cdb[0] == 0x42u && Ext->Crypto.Writable != NULL && (SrbGetSrbFlags(Req) & SRB_FLAGS_DATA_OUT) != 0u) {
        *Lun = Ext->Vlun.RealLun;
        *VlunWrite = TRUE;
        return FALSE;   /* WvdVlunUnmap looks at the ranges */
    }
    kind = UkeUfsCdbRwRange(cdb, *CdbLen, &lba, &blocks);
    if (kind == 2 || UkeUfsIsWriteCommand(cdb[0]) || cdb[0] == 0x42u) {
        /* WRITE(10/16) inside one writable range only; UNMAP, WRITE SAME, FORMAT, ... never */
        uint8_t cci = 0u;
        uint64_t dun = 0u;
        if (Ext->Crypto.Writable == NULL || (SrbGetSrbFlags(Req) & SRB_FLAGS_DATA_OUT) == 0u ||
            !UkeVlunCheckWrite(&Ext->Vlun, Ext->Crypto.Writable, cdb, *CdbLen, XferLen, &real, &blocks)) {
            UkeUfsVlunRefuseWrite(Ext, Req, cdb, *CdbLen);
            return TRUE;
        }
        kind = UkeUfsCryptoMetadataFor(&Ext->Crypto, Ext->Vlun.RealLun, real, blocks, 1, &cci, &dun);
        if (kind == UKE_UFS_CRYPTO_ENOTREADY) {
            UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                    SCSI_SENSE_NOT_READY, 0x04u, 0x01u);   /* key not loaded yet */
            return TRUE;
        }
        if (kind != 1) {
            UkeUfsVlunRefuseWrite(Ext, Req, cdb, *CdbLen);
            return TRUE;
        }
        UkeVlunWriteCdb(real, blocks, (cdb[1] & 0x08u) != 0u, Rewritten);
        Rewritten[1] |= cdb[1] & 0x10u;   /* DPO */
        Ext->WriteStats.Accepted++;
        *Cdb = Rewritten;
        *CdbLen = 16u;
        *Lun = Ext->Vlun.RealLun;
        *VlunWrite = TRUE;
        return FALSE;
    }
    if (kind == 1) {
        int m = ((uint64_t)blocks * UKE_VLUN_BLOCK != XferLen) ? UKE_VLUN_EINVAL :
                UkeVlunMap(&Ext->Vlun, lba, blocks, &real);
        if (m == UKE_VLUN_MAPPED) {
            uint8_t cci = 0u;
            uint64_t dun = 0u;
            /* never hand out the encrypted blocks: wait until the metadata key is bound and loaded */
            if (UkeUfsCryptoMetadataFor(&Ext->Crypto, Ext->Vlun.RealLun, real, blocks, 0, &cci, &dun) != 1) {
                UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                        SCSI_SENSE_NOT_READY, 0x04u, 0x01u);   /* becoming ready */
                return TRUE;
            }
            UkeVlunReadCdb(real, blocks, Rewritten);
            /* READ(6) has address bits here, not DPO/FUA. */
            if (cdb[0] != 0x08u) Rewritten[1] = cdb[1] & 0x18u;
            *Cdb = Rewritten;
            *CdbLen = 16u;
            *Lun = Ext->Vlun.RealLun;
            return FALSE;
        }
        if (m == UKE_VLUN_SYNTH) {
            for (uint32_t i = 0u; i < blocks; ++i) {
                UkeVlunSynthBlock(&Ext->Vlun, lba + i, buf + (SIZE_T)i * UKE_VLUN_BLOCK);
            }
            UkeUfsVlunComplete(Ext, Req, (int)XferLen);
            return TRUE;
        }
        UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                SCSI_SENSE_ILLEGAL_REQUEST, 0x21u, 0x00u);   /* LBA out of range */
        return TRUE;
    }
    switch (cdb[0]) {
    case 0x00u: case 0x1Bu: case 0x1Eu:   /* TUR, START STOP, PREVENT */
        UkeUfsVlunComplete(Ext, Req, 0);
        break;
    case 0x12u:
        UkeUfsVlunComplete(Ext, Req, ((cdb[1] & 1u) && cdb[2] == UKE_VLUN_VPD_KEYS) ?
                                         UkeVlunKeysPage(Ext->FbeKeys, Ext->FbeCount, buf, XferLen) :
                                     ((cdb[1] & 1u) && cdb[2] == UKE_VLUN_VPD_WRITABLE) ?
                                         UkeVlunWritablePage(Ext->Crypto.Writable, &Ext->WriteStats, buf, XferLen) :
                                         WvdVlunInquiry(&Ext->Vlun, cdb, buf, XferLen));
        break;
    case UKE_VLUN_OP_FBE_READ: {
        UKE_VLUN_FBE_READ fr;
        uint8_t cci = 0u;
        int r;
        if (UkeVlunParseFbeRead(&Ext->Vlun, cdb, *CdbLen, &fr) != 0 || fr.KeyIndex >= Ext->FbeCount ||
            (uint64_t)fr.Blocks * UKE_VLUN_BLOCK != XferLen || (SrbGetSrbFlags(Req) & SRB_FLAGS_DATA_IN) == 0u) {
            UkeUfsVlunComplete(Ext, Req, -1);
            break;
        }
        r = UkeUfsCryptoCheckFbeRead(&Ext->Crypto, Ext->FbeHandle[fr.KeyIndex], Ext->Vlun.RealLun,
                                     Ext->Vlun.RealStart + fr.Block, fr.Blocks, fr.Dun, 0, &cci);
        if (r == UKE_UFS_CRYPTO_ENOTREADY || r == UKE_UFS_CRYPTO_ESTALE) {
            UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                    SCSI_SENSE_NOT_READY, 0x04u, 0x01u);
            break;
        }
        if (r != UKE_UFS_CRYPTO_OK) {
            UkeUfsVlunComplete(Ext, Req, -1);
            break;
        }
        UkeVlunReadCdb(Ext->Vlun.RealStart + fr.Block, fr.Blocks, Rewritten);
        *Cdb = Rewritten;
        *CdbLen = 16u;
        *Lun = Ext->Vlun.RealLun;
        *FbeCrypt = 1;
        *FbeCci = cci;
        *FbeDun = fr.Dun;
        return FALSE;
    }
    case 0x25u:
        UkeUfsVlunComplete(Ext, Req, UkeVlunReadCapacity10(&Ext->Vlun, buf, XferLen));
        break;
    case 0x9Eu:
        UkeUfsVlunComplete(Ext, Req, (cdb[1] & 0x1Fu) == 0x10u ? WvdVlunReadCapacity16(&Ext->Vlun, buf, XferLen) : -1);
        break;
    case 0x1Au: case 0x5Au:
        if (*CdbLen != (cdb[0] == 0x1Au ? 6u : 10u) ||
            (XferLen != 0u && (SrbGetSrbFlags(Req) & (SRB_FLAGS_DATA_IN | SRB_FLAGS_DATA_OUT)) != SRB_FLAGS_DATA_IN)) {
            UkeUfsVlunComplete(Ext, Req, -1);
        } else if ((cdb[2] >> 6) == 3u) {
            UkeUfsCompleteWithSense(Ext, Req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                    SCSI_SENSE_ILLEGAL_REQUEST, 0x39u, 0u);  /* saving parameters not supported */
        } else {
            UkeUfsVlunComplete(Ext, Req, UkeVlunModeSense(cdb, Ext->Crypto.Writable != NULL, buf, XferLen));
        }
        break;
    default:
        UkeUfsVlunComplete(Ext, Req, -1);
        break;
    }
    return TRUE;
}

typedef struct _UKE_UFS_FLUSH_SNAPSHOT {
    UKE_UFS_FLUSH_MAP Map;
    UCHAR Dirty;
} UKE_UFS_FLUSH_SNAPSHOT;

/* REPORT LUNS can withdraw an alias and a completed barrier can retire a
 * dirty generation in the ISR. Take both fields under the same lock. */
static STOR_SYNCHRONIZED_ACCESS UkeUfsSnapshotFlushSynced;
static BOOLEAN UkeUfsSnapshotFlushSynced(_In_ PVOID HwDeviceExtension, _In_ PVOID Context) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)HwDeviceExtension;
    UKE_UFS_FLUSH_SNAPSHOT* snapshot = (UKE_UFS_FLUSH_SNAPSHOT*)Context;
    snapshot->Map = UkeUfsFlushMap(ext);
    snapshot->Dirty = ext->Cache.Dirty;
    return TRUE;
}

/* Both SRB and SCSI barriers cover the entire backing LUN. Completion of an asynchronous
 * barrier is reported by UkeUfsCompleteSlot, never when we ring the doorbell. */
static BOOLEAN UkeUfsStartFlush(_In_ PUKE_UFS_EXTENSION Ext, _In_ PVOID Req, _In_ BOOLEAN All) {
    UKE_UFS_FLUSH_SNAPSHOT snapshot;
    int targets;
    UCHAR mask;
    UCHAR status;
    ULONG slot;

    if (!Ext->AdapterReady || Ext->ControllerStopped || Ext->InReset) {
        status = SRB_STATUS_NO_DEVICE;
        goto Complete;
    }
    if (Ext->DumpMode != 0u && Ext->DumpData.Version != UKE_UFS_DUMP_DATA_VERSION) {
        /* Without the dump mapping we cannot assume that the disk was read-only. */
        status = SRB_STATUS_ERROR;
        goto Complete;
    }

    if (Ext->DumpMode != 0u) {
        UkeUfsSnapshotFlushSynced(Ext, &snapshot);
    } else if (!UkeUfsSyncStartIo(Ext, UkeUfsSnapshotFlushSynced, &snapshot)) {
        status = SRB_STATUS_ERROR;
        goto Complete;
    }
    if (All) {
        UCHAR writable = 0u;
        for (UCHAR lun = 0; lun < 8u; ++lun) {
            if (UkeUfsCanWriteLun(Ext, lun)) writable |= (UCHAR)(1u << lun);
        }
        targets = UkeUfsFlushAllMask(&snapshot.Map, writable, snapshot.Dirty);
    } else {
        UCHAR requested = SrbGetLun(Req);
        if (SrbGetPathId(Req) != 0u || SrbGetTargetId(Req) != 0u || requested >= 8u) {
            status = SRB_STATUS_NO_DEVICE;
            goto Complete;
        }
        targets = UkeUfsFlushLunMask(&snapshot.Map, requested, UkeUfsCanWriteLun(Ext, requested), snapshot.Dirty);
    }
    if (targets < 0) {
        status = All ? SRB_STATUS_ERROR : SRB_STATUS_INVALID_REQUEST;
        goto Complete;
    }
    mask = (UCHAR)targets;

    if (!mask) {
        status = SRB_STATUS_SUCCESS;
    } else if (Ext->DumpMode != 0u) {
        status = SRB_STATUS_SUCCESS;
        while (mask) {
            UCHAR lun = UkeUfsPopLun(&mask);
            if (!UkeUfsSyncCacheLun(Ext, lun, UFS_DUMP_FLUSH_TIMEOUT_MS)) {
                Ext->AdapterReady = FALSE;
                Ext->StopFailed = TRUE;
                (VOID)UkeUfsStopController(Ext);
                status = SRB_STATUS_ERROR;
                break;
            }
            Ext->Cache.Dirty &= (UCHAR)~(1u << lun);
        }
    } else if ((slot = UkeUfsAllocSlot(Ext)) >= Ext->MaxScsiSlots) {
        status = SRB_STATUS_BUSY;
    } else {
        PUKE_UFS_SRB_EXT context = UkeUfsRequestContext(Ext, Req);
        UkeUfsPrepareFlush(Ext, slot, mask);
        if (context != NULL) {
            UkeUfsMemZero(context, sizeof(*context));
            context->Slot = (UCHAR)slot;
            context->Active = TRUE;
            context->CdbOpcode = 0x35u;
            context->Lun = ((UKE_UFSHCI_COMMAND_UPIU*)Ext->Ucds[slot].ReqBytes)->Hdr.Lun;
        }
        UkeUfsSubmitSlot(Ext, slot, Req);
        return TRUE;
    }

Complete:
    if (SrbGetSrbFunction(Req) == SRB_FUNCTION_EXECUTE_SCSI) {
        if (status == SRB_STATUS_ERROR) {
            UkeUfsCompleteWithSense(Ext, Req, status, SCSISTAT_CHECK_CONDITION,
                                    SCSI_SENSE_HARDWARE_ERROR, 0x44u, 0u);
            return TRUE;
        }
        if (status == SRB_STATUS_SUCCESS) SrbSetScsiStatus(Req, SCSISTAT_GOOD);
    }
    SrbSetSrbStatus(Req, status);
    StorPortNotification(RequestComplete, Ext, Req);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN UkeUfsStartIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    PVOID req = (PVOID)Srb;
    ULONG func = SrbGetSrbFunction(req);
    UCHAR pathId = SrbGetPathId(req);
    UCHAR targetId = SrbGetTargetId(req);
    UCHAR lun = SrbGetLun(req);
    PUKE_UFS_SRB_EXT srbExt;
    ULONG slot;
    ULONG srbFlags;
    ULONG xferLen;
    uint32_t dd = UFS_TRD_DD_NONE;
    uint16_t prdtCount = 0u;
    int crypt = 0;
    uint8_t cryptCci = 0u;
    uint64_t cryptDun = 0u;
    UKE_UFS_UCD_SLOT* ucd;
    uint64_t ucdPhys;
    const UCHAR* cdb;
    UCHAR cdbLen;
    UCHAR vlunCdb[16];
    int fbeCrypt = 0;
    BOOLEAN vlunWrite = FALSE;
    uint8_t fbeCci = 0u;
    uint64_t fbeDun = 0u;

    if (func == SRB_FUNCTION_DUMP_POINTERS) {
        PMINIPORT_DUMP_POINTERS dp = (PMINIPORT_DUMP_POINTERS)SrbGetDataBuffer(req);
        ULONG dpLen = SrbGetDataTransferLength(req);
        if (ext->DumpMode == 0u && dp != NULL && dpLen >= sizeof(*dp)) {
            /* Storport supplies DriverName, AdapterObject and resource mappings.
             * Version 1 is the MINIPORT_DUMP_POINTERS layout in the 26100 WDK. */
            dp->Version = DUMP_MINIPORT_VERSION_1;
            dp->Size = sizeof(*dp);
            dp->MappedRegisterBase = ext->MmioBase;
            ext->DumpData.Flush = UkeUfsFlushMap(ext);
            dp->MiniportPrivateDumpData = &ext->DumpData;
            dp->CommonBufferSize = UFS_DUMP_UNCACHED_POOL_BYTES;
            dp->MaximumTransferLength = UFS_DUMP_MAX_XFER_BYTES;
            dp->NumberOfPhysicalBreaks = UFS_DUMP_MAX_PRDT_BREAKS;
            dp->AlignmentMask = 3u;
            dp->NumberOfBuses = 1u;
            dp->MaximumNumberOfTargets = 1u;
            dp->Master = TRUE;
            dp->MapBuffers = TRUE;
            SrbSetSrbStatus(req, SRB_STATUS_SUCCESS);
        } else {
            SrbSetSrbStatus(req, SRB_STATUS_INVALID_REQUEST);
        }
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }
    if (func == SRB_FUNCTION_FREE_DUMP_POINTERS) {
        SrbSetSrbStatus(req, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }
    /* ScsiAdapterPower is only delivered after PoFx opt-in. Handle legacy
     * and SRBEX power requests in addition to Storport's Stop/Restart. */
    if (func == SRB_FUNCTION_POWER) return UkeUfsHandlePowerSrb(ext, Srb);
    if (func == SRB_FUNCTION_PNP) {
        SrbSetSrbStatus(req, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }
    if (func == SRB_FUNCTION_FLUSH || func == SRB_FUNCTION_SHUTDOWN) {
        return UkeUfsStartFlush(ext, req, FALSE);
    }
    if (func == SRB_FUNCTION_ABORT_COMMAND || func == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
        UCHAR status = UkeUfsManageTask(ext, req, func == SRB_FUNCTION_ABORT_COMMAND);
        SrbSetSrbStatus(req, status);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }
    if (func == SRB_FUNCTION_RESET_BUS || func == SRB_FUNCTION_RESET_DEVICE) {
        BOOLEAN ok = UkeUfsResetBusFromStartIo(ext);
        SrbSetSrbStatus(req, ok ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }
    if (func == SRB_FUNCTION_IO_CONTROL && ext->DumpMode == 0u) {
        PVOID dataBuf = NULL;
        ULONG bufLen = SrbGetDataTransferLength(req);
        PSRB_IO_CONTROL sic;
        UCHAR srbSt = SRB_STATUS_INVALID_REQUEST;

        if (StorPortGetSystemAddress(ext, (PSCSI_REQUEST_BLOCK)req, &dataBuf) != STOR_STATUS_SUCCESS ||
            dataBuf == NULL) {
            dataBuf = SrbGetDataBuffer(req);
        }
        if (dataBuf != NULL && bufLen >= sizeof(SRB_IO_CONTROL)) {
            sic = (PSRB_IO_CONTROL)dataBuf;
            if (sic->HeaderLength >= sizeof(SRB_IO_CONTROL) && sic->HeaderLength <= bufLen &&
                sic->Signature[0] == 'U' && sic->Signature[1] == 'K' &&
                sic->Signature[2] == 'E' && sic->Signature[3] == 'R' &&
                sic->Signature[4] == 'P' && sic->Signature[5] == 'M' &&
                sic->Signature[6] == 'B' && sic->Signature[7] == '0') {
                ULONG hdrLen = sic->HeaderLength;
                ULONG payloadAvail = (bufLen >= hdrLen) ? (bufLen - hdrLen) : 0u;
                PUCHAR payload = (PUCHAR)dataBuf + hdrLen;
                if (sic->ControlCode == UKE_UFS_RPMB_CTL_GET_INFO &&
                    payloadAvail >= sizeof(UKE_UFS_RPMB_INFO_DATA)) {
                    sic->ReturnCode = UkeUfsRpmbGetInfo(ext, (UKE_UFS_RPMB_INFO_DATA*)payload);
                    srbSt = SRB_STATUS_SUCCESS;
                } else if (sic->ControlCode == UKE_UFS_RPMB_CTL_READ_FRAMES &&
                           payloadAvail >= sizeof(UKE_UFS_RPMB_READ_HDR)) {
                    UKE_UFS_RPMB_READ_HDR* rh = (UKE_UFS_RPMB_READ_HDR*)payload;
                    PUCHAR rspPtr = payload + sizeof(UKE_UFS_RPMB_READ_HDR);
                    ULONG rspCap = payloadAvail - (ULONG)sizeof(UKE_UFS_RPMB_READ_HDR);
                    sic->ReturnCode = UkeUfsRpmbReadFrames(ext, rh, rspPtr, rspCap);
                    srbSt = SRB_STATUS_SUCCESS;
                } else {
                    sic->ReturnCode = UKE_UFS_RPMB_ERR_INVALID;
                    srbSt = SRB_STATUS_SUCCESS;
                }
            } else if (sic->HeaderLength >= sizeof(SRB_IO_CONTROL) && sic->HeaderLength <= bufLen &&
                       sic->Signature[0] == 'U' && sic->Signature[1] == 'K' &&
                       sic->Signature[2] == 'E' && sic->Signature[3] == 'G' &&
                       sic->Signature[4] == 'P' && sic->Signature[5] == 'T' &&
                       sic->Signature[6] == '0' && sic->Signature[7] == '0') {
                ULONG hdrLen = sic->HeaderLength;
                ULONG payloadAvail = (bufLen >= hdrLen) ? (bufLen - hdrLen) : 0u;
                PUCHAR payload = (PUCHAR)dataBuf + hdrLen;
                if (sic->ControlCode == UKE_UFS_GPT_CTL_WRITE_LBA &&
                    payloadAvail >= sizeof(UKE_UFS_GPT_WRITE_HDR)) {
                    UKE_UFS_GPT_WRITE_HDR* gh = (UKE_UFS_GPT_WRITE_HDR*)payload;
                    const UCHAR* dataPtr = payload + sizeof(UKE_UFS_GPT_WRITE_HDR);
                    ULONG dataLen = payloadAvail - (ULONG)sizeof(UKE_UFS_GPT_WRITE_HDR);
                    sic->ReturnCode = UkeUfsGptWriteLbas(ext, gh, dataPtr, dataLen);
                    srbSt = SRB_STATUS_SUCCESS;
                } else if (sic->ControlCode == UKE_UFS_GPT_CTL_SET_BOOT_LUN &&
                           payloadAvail >= sizeof(UKE_UFS_GPT_BOOTLUN_REQ)) {
                    UKE_UFS_GPT_BOOTLUN_REQ* br = (UKE_UFS_GPT_BOOTLUN_REQ*)payload;
                    sic->ReturnCode = UkeUfsSetBootLunEn(ext, br->BootLunEn);
                    srbSt = SRB_STATUS_SUCCESS;
                } else {
                    sic->ReturnCode = UKE_UFS_GPT_ERR_INVALID;
                    srbSt = SRB_STATUS_SUCCESS;
                }
            } else if (sic->HeaderLength >= sizeof(SRB_IO_CONTROL) && sic->HeaderLength <= bufLen &&
                       sic->Signature[0] == 'U' && sic->Signature[1] == 'K' &&
                       sic->Signature[2] == 'E' && sic->Signature[3] == 'D' &&
                       sic->Signature[4] == 'I' && sic->Signature[5] == 'A' &&
                       sic->Signature[6] == 'G' && sic->Signature[7] == '0') {
                /* read-only diagnostics of the key handoff and the virtual LUN, no key material */
                ULONG hdrLen = sic->HeaderLength;
                ULONG avail = bufLen - hdrLen;
                ULONG d[24];
                UkeUfsMemZero(d, sizeof(d));
                d[0] = 0x47414944u;  /* 'DIAG' */
                d[1] = (ULONG)ext->HandoffResult;
                d[2] = (ULONG)ext->IceEnableResult;
                d[3] = (ULONG)ext->MetaBindResult;
                d[4] = (ULONG)ext->MetaProgramResult;
                d[5] = ext->CryptoEngaged ? 1u : 0u;
                d[6] = ext->Vlun.Enabled;
                d[7] = (ULONG)ext->Vlun.Total;
                d[8] = ext->KeyReloads;
                d[9] = ext->VlunDiag[0];   /* REPORT LUNS completions seen */
                d[10] = ext->VlunDiag[1];  /* ... of them without a mapped buffer */
                d[11] = ext->VlunDiag[2];  /* last patch result */
                d[12] = ext->VlunDiag[3];  /* requests to the virtual LUN */
                d[13] = ext->VlunDiag[4];  /* virtual LUN requests without a mapped buffer */
                d[14] = ext->VlunDiag[5];  /* last virtual LUN opcode */
                d[15] = ext->Handoff.Valid;
                d[16] = ext->FbeCount;
                for (ULONG i = 0u; i < UKE_VLUN_MAX_FBE; ++i) {
                    d[17 + i] = (ULONG)ext->FbeResult[i];
                }
                d[21] = ext->FbeDerived ? 1u : 0u;
                d[22] = (ULONG)ext->WriteBoosterResult;
                d[23] = ext->PerfOptsResult | (ext->FullDuplex ? 0x40000000u : 0u);
                StorPortCopyMemory((PUCHAR)dataBuf + hdrLen, d, avail < sizeof(d) ? avail : sizeof(d));
                sic->ReturnCode = 0u;
                srbSt = SRB_STATUS_SUCCESS;
            }
        }
        SrbSetSrbStatus(req, srbSt);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }
    if (func != SRB_FUNCTION_EXECUTE_SCSI) {
        SrbSetSrbStatus(req, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }

    if (!ext->AdapterReady || pathId != 0u || targetId != 0u || (lun >= 8u && !WvdRpmbLun(ext, lun))) {
        SrbSetSrbStatus(req, SRB_STATUS_NO_DEVICE);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }

    cdb = (const UCHAR*)SrbGetCdb(req);
    cdbLen = SrbGetCdbLength(req);
    if (cdb == NULL || cdbLen == 0u || cdbLen > 16u) {
        SrbSetSrbStatus(req, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }

    srbFlags = SrbGetSrbFlags(req);
    xferLen = SrbGetDataTransferLength(req);
    if (xferLen > 0u) {
        ULONG direction = srbFlags & (SRB_FLAGS_DATA_OUT | SRB_FLAGS_DATA_IN);
        if (direction == SRB_FLAGS_DATA_OUT) {
            dd = UFS_TRD_DD_WRITE;
        } else if (direction == SRB_FLAGS_DATA_IN) {
            dd = UFS_TRD_DD_READ;
        }
    }

    if (xferLen > ext->MaxTransferLength || (xferLen != 0u && dd == UFS_TRD_DD_NONE)) {
        SrbSetSrbStatus(req, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }

    if (cdb[0] == 0x35u || cdb[0] == 0x91u) {
        /* Validate the incoming command before translating it. An invalid command must never
         * be turned into a successful no-op, even on a read-only device. */
        if (cdbLen != (cdb[0] == 0x35u ? 10u : 16u) || xferLen != 0u) {
            SrbSetSrbStatus(req, SRB_STATUS_INVALID_REQUEST);
            StorPortNotification(RequestComplete, ext, req);
            return TRUE;
        }
        return UkeUfsStartFlush(ext, req, FALSE);
    }
    if (cdb[0] == 0x1Bu && ext->Vlun.Enabled && lun == ext->Vlun.Lun) {
        if (cdbLen != 6u || xferLen != 0u) {
            UkeUfsVlunComplete(ext, req, -1);
            return TRUE;
        }
        /* START STOP UNIT: with START and NO_FLUSH clear, drain without stopping the shared disk. */
        if ((cdb[4] & 0x05u) == 0u) return UkeUfsStartFlush(ext, req, FALSE);
    }

    if (ext->Vlun.Enabled && lun == ext->Vlun.Lun && ext->DumpMode == 0u &&
        UkeUfsVlunStart(ext, req, &cdb, &cdbLen, &lun, xferLen, vlunCdb, &fbeCrypt, &fbeCci, &fbeDun,
                        &vlunWrite)) {
        return TRUE;
    }

    if (vlunWrite) {
        /* a virtual LUN write checked against the ranges: WRITE(16) of exactly its blocks, data out */
        if (cdb[0] != 0x42u && (cdb[0] != 0x8Au || !UkeUfsValidateWriteTransfer(cdb, cdbLen, xferLen, dd))) {
            UkeUfsCompleteWithSense(ext, req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                    SCSI_SENSE_DATA_PROTECT, 0x27u, 0x00u);
            return TRUE;
        }
    } else if (WvdRpmbLun(ext, lun)) {
        if (!WvdRpmbAllowed(ext, cdb, xferLen, dd == UFS_TRD_DD_WRITE ? (const UCHAR*)UkeUfsRequestBuffer(ext, req) : NULL)) {
            UkeUfsCompleteWithSense(ext, req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                    SCSI_SENSE_DATA_PROTECT, 0x27u, 0x00u);
            return TRUE;
        }
    } else if (cdb[0] != 0x42u &&
               (!UkeUfsIsWriteAllowed((uint8_t)ext->Config.ReadOnlyMode, lun, cdb, cdbLen,
                                     (uint8_t)ext->Config.WriteAllowLun, ext->Config.WriteAllowStartLba,
                                     ext->Config.WriteAllowEndLba) ||
                (UkeUfsIsWriteCommand(cdb[0]) ?
                    (!UkeUfsCanWriteLun(ext, lun) || !UkeUfsValidateWriteTransfer(cdb, cdbLen, xferLen, dd)) :
                    dd == UFS_TRD_DD_WRITE))) {
        UkeUfsCompleteWithSense(ext, req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                SCSI_SENSE_DATA_PROTECT, 0x27u, 0x00u);
        return TRUE;
    }

    /*
     * Inline crypto: reads inside a bound metadata partition are decrypted with its slot and DUN; anything
     * else touching it (writes, partial data units, keys not reprogrammed after a reset) is refused.
     */
    crypt = ext->DumpMode != 0u ? 0 :
            UkeUfsCryptoForCdb(&ext->Crypto, lun, cdb, cdbLen, xferLen, &cryptCci, &cryptDun);
    if (fbeCrypt) {
        /* file contents: the FBE key alone (dm-default-key leaves blocks with an fscrypt context alone) */
        crypt = 1;
        cryptCci = fbeCci;
        cryptDun = fbeDun;
    }
    /* never plaintext into userdata: a virtual LUN write must get the metadata key too */
    if (crypt < 0 || (crypt > 0 && dd != (vlunWrite ? UFS_TRD_DD_WRITE : UFS_TRD_DD_READ)) ||
        (vlunWrite && cdb[0] == 0x8Au && (crypt != 1 || fbeCrypt))) {
        UkeUfsCompleteWithSense(ext, req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                                SCSI_SENSE_DATA_PROTECT, 0x27u, 0x00u);
        return TRUE;
    }

    slot = UkeUfsAllocSlot(ext);
    if (slot >= ext->MaxScsiSlots) {
        SrbSetSrbStatus(req, SRB_STATUS_BUSY);
        StorPortNotification(RequestComplete, ext, req);
        return TRUE;
    }

    ucd = &ext->Ucds[slot];
    ucdPhys = ext->UcdsPhysBase + (uint64_t)slot * UFS_UCD_SLOT_STRIDE_BYTES;
    srbExt = UkeUfsRequestContext(ext, req);
    if (srbExt != NULL) {
        srbExt->Slot = (UCHAR)slot;
        srbExt->Active = TRUE;
        srbExt->UsedBounce = FALSE;
        srbExt->CdbOpcode = cdb[0];
        srbExt->Lun = lun;
        srbExt->AllocLength = xferLen;
        srbExt->MappedBuffer = (cdb[0] == 0x1Au || cdb[0] == 0x5Au || (cdb[0] == 0xA0u && ext->Vlun.Enabled) ||
                                (cdb[0] == 0x12u && WvdHideLuns())) ?
                               UkeUfsRequestBuffer(ext, req) : NULL;
    }

    WvdUfsEncodeCommand(ucd, (uint8_t)slot, lun, dd, xferLen, cdb, cdbLen);

    if (xferLen != 0u || cdb[0] == 0x42u) {
        ULONG cap = ext->Telemetry.Cap;
        uint16_t maxPrdt = ext->DumpMode != 0u ? UFS_DUMP_MAX_PRDT_ENTRIES : UFS_MAX_PRDT_ENTRIES;
        ULONG bounceCapacity = ext->DumpMode != 0u ? UFS_DUMP_BOUNCE_BYTES : (ULONG)sizeof(ucd->TailPad);
        PUCHAR bounce = ext->DumpMode != 0u ? ext->DumpBounceVirt : ucd->TailPad;
        uint64_t bouncePhys = ext->DumpMode != 0u ? ext->DumpBouncePhys :
                              ucdPhys + offsetof(UKE_UFS_UCD_SLOT, TailPad);
        PVOID buffer = NULL;

        /* Validate UNMAP on the exact immutable bytes that will reach the device. */
        if (cdb[0] == 0x42u) {
            buffer = UkeUfsRequestBuffer(ext, req);
            if ((!vlunWrite && !UkeUfsCanWriteLun(ext, lun)) || dd != UFS_TRD_DD_WRITE ||
                buffer == NULL || xferLen > bounceCapacity ||
                xferLen < 8u) {
                goto WriteProtected;
            }
            StorPortCopyMemory(bounce, buffer, xferLen);
            if (vlunWrite ? !WvdVlunUnmap(&ext->Vlun, ext->Crypto.Writable, cdb, bounce, xferLen) : !UkeUfsIsUnmapPayloadAllowed((uint8_t)ext->Config.ReadOnlyMode, lun, cdb, cdbLen,
                                            bounce, xferLen, (uint8_t)ext->Config.WriteAllowLun,
                                            ext->Config.WriteAllowStartLba, ext->Config.WriteAllowEndLba)) {
                goto WriteProtected;
            }
            prdtCount = UkeUfsAppendPrdtSegment(ucd->Prdt, maxPrdt, 0u, bouncePhys, xferLen);
        } else {
            PSTOR_SCATTER_GATHER_LIST sgl = StorPortGetScatterGatherList(ext, (PSCSI_REQUEST_BLOCK)req);
            if (sgl != NULL && sgl->NumberOfElements <= maxPrdt) {
                ULONG remaining = xferLen;
                ULONG k;
                for (k = 0u; k < sgl->NumberOfElements; ++k) {
                    uint64_t pa = (uint64_t)sgl->List[k].PhysicalAddress.QuadPart;
                    ULONG len = sgl->List[k].Length;
                    if (len > remaining || !UkeUfsDmaRangeValid(pa, len, cap)) {
                        prdtCount = 0u;
                        break;
                    }
                    prdtCount = UkeUfsAppendPrdtSegment(ucd->Prdt, maxPrdt, prdtCount, pa, len);
                    if (prdtCount == 0u) {
                        break;
                    }
                    remaining -= len;
                }
                if (remaining != 0u) {
                    prdtCount = 0u;
                }
            }

            if (prdtCount == 0u && srbExt != NULL) {
                ULONG dmaBytes = (xferLen + 3u) & ~3u;
                if (ext->DumpMode != 0u && dmaBytes > bounceCapacity) {
                    return UkeUfsSubmitDumpBounce(ext, slot, req, cdb, cdbLen, dd);
                }
                if (dmaBytes <= bounceCapacity) {
                    buffer = UkeUfsRequestBuffer(ext, req);
                    if (buffer != NULL) {
                        UkeUfsMemZero(bounce, dmaBytes);
                        if (dd == UFS_TRD_DD_WRITE) {
                            StorPortCopyMemory(bounce, buffer, xferLen);
                        }
                        prdtCount = UkeUfsAppendPrdtSegment(ucd->Prdt, maxPrdt, 0u, bouncePhys, dmaBytes);
                        srbExt->UsedBounce = prdtCount != 0u;
                        srbExt->MappedBuffer = buffer;
                    }
                }
            }
        }

        if (prdtCount == 0u) {
            if (srbExt != NULL) {
                srbExt->Active = FALSE;
            }
            SrbSetSrbStatus(req, SRB_STATUS_INVALID_REQUEST);
            StorPortNotification(RequestComplete, ext, req);
            return TRUE;
        }
    }

    UkeUfsEncodeUtrd(
        &ext->Utrl[slot],
        ucdPhys,
        dd,
        UFS_UCD_RESP_OFFSET_BYTES,
        UFS_UCD_RESP_MAX_BYTES,
        UFS_UCD_PRDT_OFFSET_BYTES,
        prdtCount
    );
    if (crypt > 0) {
        UkeUfsEncodeUtrdCrypto(&ext->Utrl[slot], cryptCci, cryptDun);
    }

    UkeUfsSubmitSlot(ext, slot, req);
    return TRUE;

WriteProtected:
    if (srbExt != NULL) {
        srbExt->Active = FALSE;
    }
    UkeUfsCompleteWithSense(ext, req, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION,
                            SCSI_SENSE_DATA_PROTECT, 0x27u, 0x00u);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN UkeUfsInterrupt(PVOID DeviceExtension) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    BOOLEAN handled = FALSE;
    ULONG fatalMask = 0u;
    ULONG pass;
    ULONG slot;

    if (ext->DumpMode != 0u || ext->ControllerStopped || ext->InReset) {
        return FALSE;
    }
    for (pass = 0u; pass < 8u; ++pass) {
        ULONG isVal = UkeUfsRegRead(ext, UFS_REG_IS);
        ULONG runtimeIs = isVal & UFS_IE_RUNTIME_MASK;
        ULONG active;
        ULONG dbr;
        ULONG completed;

        if (runtimeIs != 0u) {
            /* Clear interrupt status (W1C) BEFORE sampling UTRLDBR so completions
             * arriving concurrently cannot have their newly asserted UTRCS wiped
             * without being observed in UTRLDBR on this or the next pass. */
            UkeUfsRegWrite(ext, UFS_REG_IS, runtimeIs);
            UkeUfsMemBarrier();
            handled = TRUE;
            fatalMask |= (isVal & UFS_IS_FATAL_ERRORS);
        }

        if (fatalMask && (ext->TaskSlots || ext->ResetLuns)) ext->AdapterReady = FALSE;
        active = ext->ActiveSlotMask & ~ext->TaskSlots & ((1u << ext->MaxScsiSlots) - 1u);
        dbr = UkeUfsRegRead(ext, UFS_REG_UTRLDBR);
        completed = active & ~dbr;
        if (completed == 0u) {
            break;
        }

        handled = TRUE;
        UkeUfsMemBarrier();
        for (slot = 0u; slot < ext->MaxScsiSlots; ++slot) {
            if ((completed & (1u << slot)) != 0u) {
                UkeUfsCompleteSlot(ext, slot, fatalMask != 0u);
            }
        }
    }

    if (fatalMask != 0u) {
        StorPortNotification(ResetDetected, ext, 0);
    }
    return handled;
}

_Use_decl_annotations_
BOOLEAN UkeUfsResetBus(PVOID DeviceExtension, ULONG PathId) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    UNREFERENCED_PARAMETER(PathId);
    /* HwStorResetBus uses the same serialization model as StartIo. */
    return UkeUfsResetBusFromStartIo(ext);
}

/* ScsiStopAdapter runs at DIRQL with InterruptLock held. The asynchronous power
 * SRB normally leaves no work here. Split a single budget across any LUNs written
 * since their last barrier. Never wait for an interrupt or reuse a timed-out slot. */
static BOOLEAN UkeUfsFlushBeforeStop(_In_ PUKE_UFS_EXTENSION Ext) {
    UCHAR mask = Ext->Cache.Dirty;
    ULONG count = 0u;
    for (UCHAR bits = mask; bits; bits >>= 1) count += bits & 1u;
    while (mask) {
        UCHAR lun = UkeUfsPopLun(&mask);
        if (!UkeUfsSyncCacheLun(Ext, lun, UFS_STOP_FLUSH_BUDGET_MS / count)) return FALSE;
        Ext->Cache.Dirty &= (UCHAR)~(1u << lun);
    }
    return TRUE;
}

_Use_decl_annotations_
SCSI_ADAPTER_CONTROL_STATUS UkeUfsAdapterControl(
    PVOID DeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType,
    PVOID Parameters
) {
    PUKE_UFS_EXTENSION ext = (PUKE_UFS_EXTENSION)DeviceExtension;
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST ctlList;

    /* Do not interrupt a task poll or a bus reset between synchronized phases.
     * A failed hardware stop instead leaves InReset set and may be retried. */
    if ((ControlType == ScsiStopAdapter || ControlType == ScsiRestartAdapter) &&
        (ext->BusResetting || ((ext->TaskSlots || ext->ResetLuns) && !ext->InReset))) {
        return ScsiAdapterControlUnsuccessful;
    }

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
        ctlList = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (ctlList->MaxControlType > ScsiQuerySupportedControlTypes) {
            ctlList->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }
        if (ctlList->MaxControlType > ScsiStopAdapter) {
            ctlList->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (ctlList->MaxControlType > ScsiRestartAdapter) {
            ctlList->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        return ScsiAdapterControlSuccess;

    case ScsiStopAdapter:
        if (ext->DumpMode == DUMP_MODE_MARK_MEMORY) {
            return ScsiAdapterControlSuccess;
        }
        if (ext->ControllerStopped || ext->MmioBase == NULL) {
            if (ext->Cache.Dirty) return ScsiAdapterControlUnsuccessful;
            return ext->StopFailed ? ScsiAdapterControlUnsuccessful : ScsiAdapterControlSuccess;
        }
        if (!ext->AdapterReady && !ext->ActiveSlotMask && !ext->InternalSlotBusy &&
            !ext->Cache.Dirty && !ext->StopFailed && !ext->InReset) {
            /* Initialization did not reach I/O. No write could be pending. */
            return ScsiAdapterControlSuccess;
        }
        {
            BOOLEAN wasReady = ext->AdapterReady;
            BOOLEAN drained;
            BOOLEAN flushed = FALSE;
            BOOLEAN stopped;
            UKE_UFS_CAPTURE captured;
            ULONG slot;

            ext->AdapterReady = FALSE;
            UkeUfsRegWrite(ext, UFS_REG_IE, 0u);
            drained = !ext->InReset && UkeUfsWaitDoorbell(ext, UINT32_MAX, 20000u) &&
                      UkeUfsRegRead(ext, UFS_REG_UTMRLDBR) == 0u &&
                      (UkeUfsRegRead(ext, UFS_REG_IS) & UFS_IS_FATAL_ERRORS) == 0u;
            if (drained) {
                UkeUfsMemBarrier();
                for (slot = 0u; slot < ext->MaxScsiSlots; ++slot) {
                    if (ext->SlotSrbs[slot] != NULL) {
                        UkeUfsCompleteSlot(ext, slot, FALSE);
                    }
                }
                /* Leave AHIT enabled until the final command wakes the link. */
                flushed = !ext->Cache.Dirty || (wasReady && UkeUfsFlushBeforeStop(ext));
            }
            /* Never release a request whose DMA may still be in progress. */
            stopped = UkeUfsStopAndCapture(ext, &captured);
            if (stopped) {
                ext->InReset = FALSE;
                UkeUfsCompleteCaptured(ext, &captured, SRB_STATUS_BUS_RESET);
            }
            ext->StopFailed = !flushed || !stopped;
            return ext->StopFailed ? ScsiAdapterControlUnsuccessful : ScsiAdapterControlSuccess;
        }

    case ScsiRestartAdapter:
        if (ext->DumpMode == DUMP_MODE_MARK_MEMORY || ext->AdapterReady) {
            return ScsiAdapterControlSuccess;
        }
        /* ScsiRestartAdapter runs at DIRQL with InterruptLock. An earlier
         * failed stop may still own live descriptors. Retire them first. */
        if (ext->InReset || ext->TaskSlots || ext->ResetLuns || ext->ActiveSlotMask) {
            UKE_UFS_CAPTURE captured;
            if (!ext->InReset || !ext->MmioBase || !UkeUfsStopAndCapture(ext, &captured)) {
                return ScsiAdapterControlUnsuccessful;
            }
            UkeUfsCompleteCaptured(ext, &captured, SRB_STATUS_BUS_RESET);
            ext->InReset = FALSE;
        }
        ext->AdapterReady = (ext->MmioBase != NULL) ? WvdInitController(ext, FALSE) : FALSE;
        if (ext->AdapterReady) ext->StopFailed = FALSE;
        if (ext->AdapterReady && ext->Handoff.Valid) {
            UkeUfsActivateMetadataKey(ext, FALSE);
            ext->KeyReloads++;
        }
        return ext->AdapterReady ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

ULONG DriverEntry(_In_ PVOID DriverObject, _In_ PVOID RegistryPath) {
    HW_INITIALIZATION_DATA init;
    UkeUfsMemZero(&init, sizeof(init));

    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    init.AdapterInterfaceType = (INTERFACE_TYPE)17; /* ACPIBus */
    init.HwInitialize = UkeUfsHwInitialize;
    init.HwStartIo = UkeUfsStartIo;
    init.HwInterrupt = UkeUfsInterrupt;
#pragma warning(push)
#pragma warning(disable: 4152)
    init.HwFindAdapter = UkeUfsFindAdapter;
#pragma warning(pop)
    init.HwResetBus = UkeUfsResetBus;
    init.HwAdapterControl = UkeUfsAdapterControl;
    init.HwBuildIo = UkeUfsBuildIo;

    init.DeviceExtensionSize = sizeof(UKE_UFS_EXTENSION);
    init.SpecificLuExtensionSize = 4u;
    init.SrbExtensionSize = sizeof(UKE_UFS_SRB_EXT);
    init.NumberOfAccessRanges = 6u;
    init.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    init.NeedPhysicalAddresses = TRUE;
    init.TaggedQueuing = TRUE;
    init.AutoRequestSense = TRUE;
    init.MultipleRequestPerLu = TRUE;
    init.FeatureSupport = STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT |
                          STOR_FEATURE_DUMP_POINTERS |
                          STOR_FEATURE_DUMP_RESUME_CAPABLE |
                          STOR_FEATURE_DUMP_16_BYTE_ALIGNMENT;
    init.SrbTypeFlags = SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK;

    return StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
}
