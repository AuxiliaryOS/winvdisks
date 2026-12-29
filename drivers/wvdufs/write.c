/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Writing to userdata. winufs allows it only inside the ranges AuxOS lists; here the whole partition is writable on the
 * disk with the decrypted userdata, unless AuxOS gave a list. Every write is encrypted with the metadata key, as winufs
 * refuses one that is not. The other partitions stay write protected: among them are FAT volumes with firmware that is
 * verified at boot, and Windows would write to those by itself.
 */
#include "wvdufs.h"

/*
 * The value HideLuns in Parameters\Device, one for all controllers: 1 gives the physical LUNs a vendor and product by which
 * wvdhide.inf finds them, and hides them. Off by default. Without wvdhide.sys they are ordinary disks under this name.
 */
static BOOLEAN hide_luns;

BOOLEAN WvdHideLuns(void)
{
    return hide_luns;
}

/* The answer of a physical LUN to INQUIRY. Only the standard data: the serial number and the identifiers stay its own. */
void WvdLunInquiry(_In_ UCHAR Lun, _In_reads_(6) const UCHAR *Cdb, _Inout_updates_bytes_(Len) UCHAR *Data, _In_ ULONG Len)
{
    static const UCHAR name[] = "ClassFunUFS LUN         ";     /* 8 and 16 characters, at 8 */

    if (!hide_luns || Lun >= 8u || Cdb[0] != 0x12u || (Cdb[1] & 1u))
        return;
    for (ULONG i = 0u; i < 24u && 8u + i < Len; i++)
        Data[8u + i] = name[i];
}

VOID WvdUfsConsumeHandoff(_In_ PUKE_UFS_EXTENSION Ext, _In_ PPORT_CONFIGURATION_INFORMATION ConfigInfo)
{
    UkeUfsConsumeHandoff(Ext, ConfigInfo);
    if (Ext->DumpMode == 0u) {
        WvdRpmbReadConfig(Ext);
        hide_luns = UkeUfsReadDwordParam(Ext, (PUCHAR)"HideLuns", 0u) == 1u;
    }
    if (Ext->DumpMode != 0u || Ext->HandoffResult != UKE_HANDOFF_OK)
        return;
    if (UkeUfsReadDwordParam(Ext, (PUCHAR)"UserdataWrite", 1u) == 0u) {
        Ext->Writable.Count = 0u;       /* read only, whatever AuxOS listed */
        return;
    }
    if (Ext->Writable.Count != 0u ||
        Ext->Handoff.WriteCount != 0u || Ext->Handoff.BlockCount == 0u || Ext->Handoff.BlockCount > 0xFFFFFFFFull)
        return;
    Ext->Writable.Ranges[0].Start = 0u;
    Ext->Writable.Ranges[0].Count = (uint32_t)Ext->Handoff.BlockCount;
    Ext->WritableResult = UkeWriteListCheck(Ext->Writable.Ranges, 1u, Ext->Handoff.BlockCount);
    if (Ext->WritableResult == UKE_HANDOFF_OK)
        Ext->Writable.Count = 1u;
}

/*
 * winufs reads and writes the decrypted disk with READ(16) and WRITE(16). UFS devices need not have those: Samsung's
 * KLUGG8NHHB answers "invalid command". So what fits goes out as READ(10) or WRITE(10), after all checks of winufs. FUA is
 * the same bit in both.
 */
void WvdUfsEncodeCommand(UKE_UFS_UCD_SLOT *slot, uint8_t tag, uint8_t lun, uint32_t direction, uint32_t len, const uint8_t *cdb,
                         uint8_t cdb_len)
{
    uint8_t c[16] = { 0 };

    if (cdb && cdb_len == 16u && (cdb[0] == 0x88u || cdb[0] == 0x8Au) && !(cdb[2] | cdb[3] | cdb[4] | cdb[5]) &&
        !(cdb[10] | cdb[11])) {
        c[0] = cdb[0] == 0x88u ? 0x28u : 0x2Au;
        c[1] = cdb[1] & 0x18u;          /* DPO, FUA */
        for (int i = 0; i < 4; i++)
            c[2 + i] = cdb[6 + i];      /* LBA */
        c[7] = cdb[12];                 /* blocks */
        c[8] = cdb[13];
        cdb = c;
        cdb_len = 10u;
    }
    UkeUfsEncodeCommand(slot, tag, lun, direction, len, cdb, cdb_len);
}

/*
 * UNMAP on the decrypted disk. winufs refuses it; uke_ufs_storport.c in this folder lets it through to here. The disk says
 * that it has UNMAP, one range of up to 128 MiB at a time, and the ranges in the payload are checked and moved to where userdata is on the real LUN. A single one that is not inside
 * userdata, and inside what may be written, and the whole command is refused.
 */
#define UNMAP_BLOCKS 0x8000u

static uint32_t get_be(const uint8_t *p, int n)
{
    uint32_t v = 0;

    while (n--)
        v = v << 8 | *p++;
    return v;
}

static int put(uint8_t *out, uint32_t alloc, const uint8_t *page, uint32_t n)
{
    n = n < alloc ? n : alloc;
    for (uint32_t i = 0; i < n; i++)
        out[i] = page[i];
    return (int)n;
}

int WvdVlunInquiry(const UKE_VLUN *v, const uint8_t *cdb, uint8_t *out, uint32_t alloc)
{
    uint8_t page[64] = { 0 };

    page[1] = cdb[2];
    if (cdb[1] & 1u) {
        switch (cdb[2]) {
        case 0x00:
            page[3] = 5;
            page[5] = 0x80;
            page[6] = 0x83;
            page[7] = 0xB0;
            page[8] = 0xB2;
            return put(out, alloc, page, 9);
        case 0xB0:                      /* block limits */
            page[3] = 0x3C;
            page[22] = UNMAP_BLOCKS >> 8;
            page[27] = 1;               /* ranges */
            page[31] = 1;               /* granularity */
            return put(out, alloc, page, 64);
        case 0xB2:                      /* provisioning: UNMAP works */
            page[3] = 4;
            page[5] = 0x80;
            return put(out, alloc, page, 8);
        }
    }
    {
        static const uint8_t vendor[8] = { 'C', 'l', 'a', 's', 's', 'F', 'u', 'n' };
        uint8_t whole[96] = { 0 };
        int n = UkeVlunInquiry(v, cdb, whole, sizeof(whole));

        if (n < 0)
            return n;
        /* winufs has its own name there, in the standard data and in the designator. */
        if (!(cdb[1] & 1u) || cdb[2] == 0x83)
            for (uint32_t i = 0; i < sizeof(vendor); i++)
                whole[8 + i] = vendor[i];
        return put(out, alloc, whole, (uint32_t)n);
    }
}

int WvdVlunReadCapacity16(const UKE_VLUN *v, uint8_t *out, uint32_t alloc)
{
    int n = UkeVlunReadCapacity16(v, out, alloc);

    if (n > 14)
        out[14] |= 0x80;
    return n;
}

int WvdVlunUnmap(const UKE_VLUN *v, const UKE_WRITE_LIST *list, const uint8_t *cdb, uint8_t *payload, uint32_t len)
{
    uint32_t bytes;

    if (!list || len < 8 || get_be(cdb + 7, 2) != len || get_be(payload, 2) + 2u != len)
        return 0;
    bytes = get_be(payload + 2, 2);
    if (bytes % 16 || bytes + 8 != len)
        return 0;
    for (uint8_t *p = payload + 8; p < payload + len; p += 16) {
        uint64_t lba = (uint64_t)get_be(p, 4) << 32 | get_be(p + 4, 4), real = 0;
        uint32_t blocks = get_be(p + 8, 4);

        if (!blocks)
            continue;
        if (UkeVlunMap(v, lba, blocks, &real) != UKE_VLUN_MAPPED || !UkeWriteListContains(list, real - v->RealStart, blocks))
            return 0;
        for (int i = 7; i >= 0; i--, real >>= 8)
            p[i] = (uint8_t)real;
    }
    return 1;
}
