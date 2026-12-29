/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * rpmb_t: drivers/wvdufs/rpmb.c as it is, with a storport of a few lines: nothing of an RPMB is there unless it was
 * switched on, no write goes out unless writes were switched on, too, and each refused one is in the log. rpmb.sh runs it.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/wvdufs/wvdufs.h"

static UKE_UFS_EXTENSION e;
static UCHAR frames[64 * 512];
static UCHAR device[0x40], geometry[0x48], unit[0x23];
static ULONG setting, short_by;
static int passed, failed, registered, attention, events, broken, refused;
static STOR_RPMB_CAPABILITIES_DATA told;
static ULONG logged[6];
static char line[512];

static void check(int ok, const char *what, unsigned n)
{
    if (ok)
        passed++;
    else if (failed++ < 20)
        printf("FAIL %s (%u)\n", what, n);
}

/* What rpmb.c calls */
ULONG UkeUfsReadDwordParam(PUKE_UFS_EXTENSION Ext, PUCHAR Name, ULONG Default)
{
    (void)Ext;
    return !strcmp((char *)Name, "Rpmb") && setting != ~0u ? setting : Default;
}
BOOLEAN UkeUfsInitController(PUKE_UFS_EXTENSION Ext, BOOLEAN AtPassive)
{
    (void)Ext, (void)AtPassive;
    return !broken;
}
VOID UkeUfsRpmbClearUnitAttention(PUKE_UFS_EXTENSION Ext) { (void)Ext, attention++; }
BOOLEAN UkeUfsReadDescriptorRuntime(PUKE_UFS_EXTENSION Ext, UCHAR Idn, UCHAR Index, PUCHAR OutBuf, ULONG MaxLen, PULONG OutActualLen)
{
    const UCHAR *from = Idn == 0 ? device : Idn == 7 ? geometry : unit;

    (void)Ext;
    if (Idn == 2 && Index != 0xC4)
        return FALSE;
    memcpy(OutBuf, from, MaxLen);
    *OutActualLen = short_by == Idn + 1u ? 4 : MaxLen;
    return TRUE;
}
ULONG StorPortInitializeRpmb(PVOID Ext, PVOID Address, PSTOR_RPMB_CAPABILITIES_DATA Data)
{
    (void)Ext, (void)Address;
    told = *Data;
    registered++;
    return refused ? 0xC1000001u : STOR_STATUS_SUCCESS;
}
ULONG StorPortLogSystemEvent(PVOID Ext, PSTOR_LOG_EVENT_DETAILS Event, PULONG Room)
{
    (void)Ext, (void)Room;
    events++;
    check(Event->DumpDataSize == sizeof(logged) && Event->LunId == 0xC4, "the event of a refused write", (unsigned)events);
    memcpy(logged, Event->DumpData, sizeof(logged));
    return 0;
}
VOID StorPortDebugPrint(ULONG Level, const char *Format, ...)
{
    va_list args;

    (void)Level;
    va_start(args, Format);
    vsnprintf(line, sizeof(line), Format, args);
    va_end(args);
}

static void set(ULONG value)
{
    setting = value;
    memset(&e, 0, sizeof(e));
    WvdRpmbReadConfig(&e);
    registered = attention = 0;
    line[0] = 0;
}
static void fill(ULONG n, unsigned type)
{
    memset(frames, 0x5A, sizeof(frames));
    for (ULONG i = 0; i < n; i++) {
        frames[i * 512 + 510] = (UCHAR)(type >> 8);
        frames[i * 512 + 511] = (UCHAR)type;
    }
}
static BOOLEAN ask(UCHAR command, ULONG bytes, const UCHAR *data)
{
    const UCHAR cdb[16] = { command, 0xEC, 0, 1, 0, 0, (UCHAR)(bytes >> 24), (UCHAR)(bytes >> 16), (UCHAR)(bytes >> 8), (UCHAR)bytes };

    line[0] = 0;
    return WvdRpmbAllowed(&e, cdb, bytes, data);
}
static int is_read(unsigned type) { return type == 2 || type == 4 || type == 5 || type == 7; }

/* Off, by default, by 0 and by a value there is none for: as if there were no rpmb.c. */
static void test_off(void)
{
    static const ULONG off[] = { ~0u, 0, 3, 0x80000000u };

    for (unsigned i = 0; i < ARRAYSIZE(off); i++) {
        set(off[i]);
        check(WvdInitController(&e, TRUE) && WvdInitController(&e, FALSE), "off: the controller starts", i);
        check(!registered && !attention && !line[0], "off: nothing is registered, sent or printed", i);
        for (unsigned lun = 0; lun < 256; lun++)
            check(!WvdRpmbLun(&e, (UCHAR)lun), "off: no LUN is an RPMB", lun);
    }
}

static void test_register(void)
{
    const PSTOR_ADDR_BTL8 target = (PSTOR_ADDR_BTL8)&told.RpmbTarget;

    device[0x0D] = 1;
    geometry[0x17] = 0x40;
    unit[0x0A] = 8;                 /* blocks of 256 bytes */
    unit[0x11] = 0x80;              /* 0x8000 of them */
    for (ULONG mode = 1; mode <= 2; mode++) {
        set(mode);
        check(WvdInitController(&e, TRUE) && registered == 1 && attention == 1, "on: registered at the start", mode);
        check(strstr(line, mode == 2 ? "writes are on" : "writes are off") != NULL, "on: says whether it writes", mode);
        check(told.RpmbSize == 0x800000 && told.MaxReliableRpmbWriteSize == 0x4000, "sizes", mode);
        check(told.Size == sizeof(told) && told.Version == 1 && told.SecurityProtocol == 0xEC &&
              told.SecurityProtocolSpecifier == 1 && told.FrameFormat == StorRpmbFrameTypeStandard, "the kind", mode);
        check(target->Type == STOR_ADDRESS_TYPE_BTL8 && target->AddressLength == 4 && target->Lun == 0xC4 && !target->Path &&
              !target->Target, "where it is", mode);
        check(WvdInitController(&e, FALSE) && registered == 1 && attention == 2, "on: once, however often it is reset", mode);
        for (unsigned lun = 0; lun < 256; lun++)
            check(WvdRpmbLun(&e, (UCHAR)lun) == (lun == 0xC4), "on: which LUN", lun);
        set(mode);
        broken = 1;
        check(!WvdInitController(&e, TRUE) && !registered && !attention, "a controller that does not start", mode);
        broken = 0;
        e.DumpMode = 1;
        check(WvdInitController(&e, TRUE) && !registered && !attention && !WvdRpmbLun(&e, 0xC4), "not while dumping", mode);
        for (short_by = 1; short_by <= 8; short_by++) {
            const int needed = short_by == 1 || short_by == 3 || short_by == 8;

            set(mode);
            check(WvdInitController(&e, TRUE) && registered == !needed && attention == !needed && WvdRpmbLun(&e, 0xC4) == !needed,
                  "a short descriptor", short_by);
        }
        short_by = 0;
        set(mode);
        refused = 1;
        check(WvdInitController(&e, TRUE) && registered == 1 && !attention && !WvdRpmbLun(&e, 0xC4), "storport does not take it", mode);
        check(WvdInitController(&e, FALSE) && !attention && !WvdRpmbLun(&e, 0xC4), "nor after a reset", mode);
        refused = 0;
        for (unsigned i = 0; i < 4; i++) {
            /* none, more than 32 bits of blocks, more than 32 bits of bytes, no reliable write */
            static const struct { UCHAR at, value; } odd[] = { { 0x11, 0 }, { 0x0E, 1 }, { 0x0F, 1 }, { 0, 0 } };
            const UCHAR before = unit[odd[i].at];

            set(mode);
            if (odd[i].at)
                unit[odd[i].at] = odd[i].value;
            else
                geometry[0x17] = 0;
            check(WvdInitController(&e, TRUE) && !registered && !WvdRpmbLun(&e, 0xC4), "a size there cannot be", i);
            unit[odd[i].at] = before;
            geometry[0x17] = 0x40;
        }
        set(mode);
        device[0x0D] = 0;
        check(WvdInitController(&e, TRUE) && !registered, "a device without one", mode);
        device[0x0D] = 1;
        set(mode);
        unit[0x0A] = 32;
        check(WvdInitController(&e, TRUE) && !registered, "a block size there cannot be", mode);
        unit[0x0A] = 8;
    }
}

static void test_requests(void)
{
    for (ULONG mode = 1; mode <= 2; mode++) {
        const BOOLEAN write = mode == 2;

        set(mode);
        for (unsigned type = 0; type < 0x10000; type++)
            for (ULONG n = 1; n <= 2; n++) {
                fill(n, type);
                check(ask(0xB5, n * 512, frames) == (is_read(type) || write), "type", type);
                check(strstr(line, is_read(type) ? "RPMB read:" : "RPMB write:") != NULL, "printed as what it is", type);
                check((strstr(line, "REFUSED") != NULL) == (!is_read(type) && !write), "printed as refused", type);
            }
        /* One write at any place among reads */
        for (ULONG n = 1; n <= 64; n++)
            for (ULONG at = 0; at < n; at++) {
                fill(n, 4);
                frames[at * 512 + 511] = 3;
                check(ask(0xB5, n * 512, frames) == write, "a write among reads", n * 100 + at);
            }
        /* What cannot be looked at is taken for a write. */
        fill(2, 4);
        check(ask(0xB5, 512, NULL) == write, "no data to look at", mode);
        for (ULONG bytes = 0; bytes <= 1024; bytes++)
            check(ask(0xB5, bytes, frames) == ((bytes && bytes % 512 == 0) || write), "length", bytes);
        /* Commands: all that winufs does not know as harmless */
        for (unsigned command = 0; command < 256; command++)
            if (command != 0xB5)
                check(ask((UCHAR)command, 512, NULL) == (UkeUfsIsSafeNonWriteCommand((uint8_t)command) != 0 || write), "command", command);
        check(ask(0xA2, 512, NULL), "SECURITY PROTOCOL IN", mode);
        check(ask(0x00, 0, NULL) && ask(0x03, 18, NULL) && ask(0x12, 36, NULL), "the commands storport asks with", mode);
    }
}

/* Another controller, whose setting is read later, does not change this one's. */
static void test_two(void)
{
    static UKE_UFS_EXTENSION other;

    set(1);
    setting = 2;
    WvdRpmbReadConfig(&other);
    fill(1, 3);
    check(!ask(0xB5, 512, frames), "writes stay off beside a controller that has them on", 0);
    set(2);
    check(WvdInitController(&e, FALSE) && !registered && !attention && !WvdRpmbLun(&e, 0xC4), "none before storport has taken it", 0);
    check(WvdInitController(&e, TRUE) && registered == 1 && attention == 1, "it takes it later", 0);
    setting = 0;
    WvdRpmbReadConfig(&other);
    check(WvdRpmbLun(&e, 0xC4) && !WvdRpmbLun(&other, 0xC4), "on beside a controller that has none", 0);
}

/* What is in the log of a refused write, and that a loop cannot fill it. */
static void test_log(void)
{
    static const UCHAR end[12] = { 0, 0, 0x12, 0x34, 0x01, 0x02, 0, 3, 0, 0, 0, 3 };

    check(events == 64, "no more than 64 events", (unsigned)events);
    set(2);
    fill(1, 3);
    memcpy(frames + 500, end, sizeof(end));
    check(ask(0xB5, 512, frames), "a write with writes on", 0);
    check(strstr(line, "type 3, address 258, blocks 3, counter 4660, sent") != NULL, "what is printed of it", 0);
    check(!strstr(line, "5a") && !strstr(line, "90"), "nothing of its data", 0);
}

/* The count of writes has eight places; the RPMB is LUN 0xC4. */
static void test_cache(void)
{
    struct { UKE_UFS_CACHE c; uint64_t behind[512]; } m;

    memset(&m, 0, sizeof(m));
    for (unsigned lun = 0; lun < 256; lun++)
        WvdCacheWrite(&m.c, (uint8_t)lun);
    for (unsigned i = 0; i < 8; i++)
        check(m.c.Writes[i] == 1, "count of a LUN", i);
    for (unsigned i = 0; i < 512; i++)
        check(!m.behind[i], "nothing behind the counts", i);
}

int main(void)
{
    test_off();
    test_register();
    test_requests();
    check(logged[0] == 0xB5 && (logged[1] == 512 || logged[1] == 1024) && !is_read(logged[2]), "what the log says", logged[2]);
    test_two();
    test_log();
    test_cache();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
