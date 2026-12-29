/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RPMB, as storufs.sys has it, for a Windows whose TrustZone driver asks for it. It is off by default: with a disk on
 * userdata AuxOS tells that driver to do without. The TrustZone keeps its counters and secrets in this part of the UFS, and
 * its driver waits for the device interface that storport makes once a miniport calls StorPortInitializeRpmb. storport
 * then sends SECURITY PROTOCOL OUT and IN to LUN 0xC4. What is written there cannot be taken back.
 */
#include "wvdufs.h"

/*
 * The value Rpmb in Parameters\Device. Each controller has its own, in a byte that winufs leaves alone, and goes back to
 * RPMB_OFF if there is no RPMB in the device or storport does not take it. Until storport has taken it, it is not ready,
 * and there is none for requests either.
 */
enum { RPMB_OFF, RPMB_READ, RPMB_WRITE };
#define RPMB_MODE(Ext) ((Ext)->Reserved2[0])
#define RPMB_READY(Ext) ((Ext)->Reserved2[1])

VOID WvdRpmbReadConfig(_In_ PUKE_UFS_EXTENSION Ext)
{
    const ULONG mode = UkeUfsReadDwordParam(Ext, (PUCHAR)"Rpmb", RPMB_OFF);

    RPMB_MODE(Ext) = (UCHAR)(mode > RPMB_WRITE ? RPMB_OFF : mode);
    RPMB_READY(Ext) = FALSE;
}

/* The bytes of an RPMB, from its unit descriptor: qLogicalBlockCount blocks of 2^bLogicalBlockSize. 0: not a size it can have */
static ULONG WvdRpmbSize(_In_reads_(0x13) const UCHAR *Unit)
{
    ULONG blocks = 0u;

    for (ULONG i = 0x0Bu; i <= 0x12u; i++) {
        if (blocks >> 24)
            return 0u;
        blocks = blocks << 8 | Unit[i];
    }
    return Unit[0x0A] < 32u && blocks <= 0xFFFFFFFFu >> Unit[0x0A] ? blocks << Unit[0x0A] : 0u;
}

static BOOLEAN WvdRpmbRegister(_In_ PUKE_UFS_EXTENSION Ext)
{
    STOR_RPMB_CAPABILITIES_DATA rpmb;
    PSTOR_ADDR_BTL8 target = (PSTOR_ADDR_BTL8)&rpmb.RpmbTarget;
    UCHAR device[0x40], geometry[0x48], unit[0x23];
    ULONG got = 0u;

    if (!UkeUfsReadDescriptorRuntime(Ext, 0x00u, 0x00u, device, sizeof(device), &got) || got < 0x0Eu ||
        (device[0x0D] & 1u) == 0u ||                                                    /* bSecurityLU */
        !UkeUfsReadDescriptorRuntime(Ext, 0x07u, 0x00u, geometry, sizeof(geometry), &got) || got < 0x18u ||
        !UkeUfsReadDescriptorRuntime(Ext, 0x02u, UKE_UFS_RPMB_WLUN, unit, sizeof(unit), &got) || got < 0x13u ||
        WvdRpmbSize(unit) == 0u || geometry[0x17] == 0u) {
        StorPortDebugPrint(0u, "wvdufs: RPMB: this device does not describe one\n");
        return FALSE;
    }
    UkeUfsMemZero(&rpmb, sizeof(rpmb));
    rpmb.Version = STOR_RPMB_VERSION_1;
    rpmb.Size = sizeof(rpmb);
    rpmb.RpmbSize = WvdRpmbSize(unit);
    rpmb.MaxReliableRpmbWriteSize = geometry[0x17] * 256u;      /* 256 bytes in each frame of a reliable write */
    rpmb.SecurityProtocol = 0xECu;
    rpmb.SecurityProtocolSpecifier = 1u;
    target->Type = STOR_ADDRESS_TYPE_BTL8;
    target->AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
    target->Lun = UKE_UFS_RPMB_WLUN;
    rpmb.FrameFormat = StorRpmbFrameTypeStandard;
    got = StorPortInitializeRpmb(Ext, NULL, &rpmb);
    StorPortDebugPrint(0u, "wvdufs: RPMB of %u bytes, %u in a reliable write: %x, writes are %s\n", rpmb.RpmbSize,
                       rpmb.MaxReliableRpmbWriteSize, got, RPMB_MODE(Ext) == RPMB_WRITE ? "on" : "off");
    return got == STOR_STATUS_SUCCESS;
}

/* Passive: at the start, before storport looks whether there is an RPMB. Otherwise after a reset or a stop. */
BOOLEAN WvdInitController(_In_ PUKE_UFS_EXTENSION Ext, _In_ BOOLEAN Passive)
{
    if (!UkeUfsInitController(Ext, Passive))
        return FALSE;
    if (Ext->DumpMode == 0u && RPMB_MODE(Ext) != RPMB_OFF && Passive) {
        RPMB_READY(Ext) = WvdRpmbRegister(Ext);
        if (!RPMB_READY(Ext))
            RPMB_MODE(Ext) = RPMB_OFF;
    }
    /* The first command after a reset gets a UNIT ATTENTION, which storport would hand on as an error. */
    if (WvdRpmbLun(Ext, UKE_UFS_RPMB_WLUN))
        UkeUfsRpmbClearUnitAttention(Ext);
    return TRUE;
}

/* A write that was refused goes to the system log, too, where it is found without a debugger. */
static VOID WvdRpmbLogRefused(_In_ PUKE_UFS_EXTENSION Ext, _In_reads_(6) ULONG *What)
{
    static ULONG logged;
    STOR_LOG_EVENT_DETAILS event;
    ULONG room = 0u;

    if (logged >= 64u)
        return;
    logged++;
    UkeUfsMemZero(&event, sizeof(event));
    event.InterfaceRevision = STOR_CURRENT_LOG_INTERFACE_REVISION;
    event.Size = sizeof(event);
    event.EventAssociation = StorEventAdapterAssociation;
    event.LunId = UKE_UFS_RPMB_WLUN;
    event.ErrorCode = 0xC00000A2u;      /* STATUS_MEDIA_WRITE_PROTECTED */
    event.UniqueId = 0x424D5052u;       /* RPMB */
    event.DumpDataSize = 6u * sizeof(ULONG);
    event.DumpData = What;
    (VOID)StorPortLogSystemEvent(Ext, &event, &room);
}

/* Is there an RPMB for requests to this LUN? */
BOOLEAN WvdRpmbLun(_In_ PUKE_UFS_EXTENSION Ext, _In_ UCHAR Lun)
{
    return Lun == UKE_UFS_RPMB_WLUN && RPMB_READY(Ext) && Ext->DumpMode == 0u;
}

/*
 * Each request for the RPMB is printed, without its data, its signature and its random number. Says whether it may go out.
 * Reads begin with a SECURITY PROTOCOL OUT, too: only the type at the end of a frame tells them from writes.
 */
BOOLEAN WvdRpmbAllowed(_In_ PUKE_UFS_EXTENSION Ext, _In_ const UCHAR *Cdb, _In_ ULONG Bytes, _In_opt_ const UCHAR *Frames)
{
    ULONG what[6] = { Cdb[0], Bytes, 0u, 0u, 0u, 0u };   /* then type, address, blocks, write counter */
    BOOLEAN writes = UkeUfsIsSafeNonWriteCommand(Cdb[0]) == 0;

    if (Cdb[0] == 0xB5u && Frames != NULL && Bytes >= 512u && Bytes % 512u == 0u) {
        writes = FALSE;
        for (ULONG at = 0u; at < Bytes; at += 512u) {
            const UCHAR *f = Frames + at;
            const ULONG type = (ULONG)f[510] << 8 | f[511];

            /* 2: read the counter, 4: read, 5: get the result, 7: read the configuration */
            if (type != 2u && type != 4u && type != 5u && type != 7u)
                writes = TRUE;
            if (at == 0u || writes) {
                what[2] = type;
                what[3] = (ULONG)f[504] << 8 | f[505];
                what[4] = (ULONG)f[506] << 8 | f[507];
                what[5] = (ULONG)f[500] << 24 | (ULONG)f[501] << 16 | (ULONG)f[502] << 8 | f[503];
            }
            if (writes)
                break;
        }
    }
    StorPortDebugPrint(0u, "wvdufs: RPMB %s: command %02x, %u bytes, type %u, address %u, blocks %u, counter %u%s\n",
                       writes ? "write" : "read", what[0], what[1], what[2], what[3], what[4], what[5],
                       !writes ? "" : RPMB_MODE(Ext) == RPMB_WRITE ? ", sent" : ", REFUSED: writes are off");
    if (!writes || RPMB_MODE(Ext) == RPMB_WRITE)
        return TRUE;
    WvdRpmbLogRefused(Ext, what);
    return FALSE;
}

/* winufs counts what it writes for eight LUNs. RPMB is none of them, and has no cache to flush. */
void WvdCacheWrite(UKE_UFS_CACHE *cache, uint8_t lun)
{
    if (lun < ARRAYSIZE(cache->Writes))
        UkeUfsCacheWrite(cache, lun);
}
