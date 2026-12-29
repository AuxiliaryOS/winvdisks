/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * As much of the WDK as the headers of wvdufs.sys and winufs need, for tests of single files of wvdufs.sys on Linux.
 * The functions of storport are the test's.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define _In_
#define _In_opt_
#define _In_reads_(n)
#define _In_reads_bytes_(n)
#define _Out_
#define _Out_opt_
#define _Out_writes_bytes_(n)
#define _Out_writes_bytes_all_(n)
#define _Inout_
#define FORCEINLINE static inline
#define VOID void
#define TRUE 1
#define FALSE 0
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define _ReadWriteBarrier() __asm__ volatile("" ::: "memory")

typedef unsigned char BOOLEAN, UCHAR, *PUCHAR;
typedef uint16_t USHORT;
typedef int32_t LONG;
typedef uint32_t ULONG, *PULONG;
typedef uint64_t UINT64;
typedef size_t SIZE_T;
typedef void *PVOID;
typedef struct { int64_t QuadPart; } STOR_PHYSICAL_ADDRESS;
typedef struct _PORT_CONFIGURATION_INFORMATION *PPORT_CONFIGURATION_INFORMATION;

/* As in storport.h and scsi.h of the WDK 10.0.28000 */
#define STOR_ADDRESS_TYPE_BTL8 1
#define STOR_ADDR_BTL8_ADDRESS_LENGTH 4
typedef struct {
    USHORT Type, Port;
    ULONG AddressLength;
    UCHAR AddressData[1];
} STOR_ADDRESS;
typedef struct {
    USHORT Type, Port;
    ULONG AddressLength;
    UCHAR Path, Target, Lun, Reserved;
} STOR_ADDR_BTL8, *PSTOR_ADDR_BTL8;

#define STOR_RPMB_VERSION_1 1
typedef enum { StorRpmbFrameTypeUnknown, StorRpmbFrameTypeStandard } STOR_RPMB_FRAME_TYPE;
typedef struct {
    ULONG Version, Size, RpmbSize, MaxReliableRpmbWriteSize, SecurityProtocol, SecurityProtocolSpecifier;
    STOR_ADDRESS RpmbTarget;
    STOR_RPMB_FRAME_TYPE FrameFormat;
} STOR_RPMB_CAPABILITIES_DATA, *PSTOR_RPMB_CAPABILITIES_DATA;

#define STOR_STATUS_SUCCESS 0u
#define STOR_CURRENT_LOG_INTERFACE_REVISION 1
typedef enum { StorEventAdapterAssociation } STOR_EVENT_ASSOCIATION_ENUM;
typedef struct {
    ULONG InterfaceRevision, Size, Flags;
    STOR_EVENT_ASSOCIATION_ENUM EventAssociation;
    ULONG PathId, TargetId, LunId;
    BOOLEAN StorportSpecificErrorCode;
    ULONG ErrorCode, UniqueId, DumpDataSize;
    PVOID DumpData;
} STOR_LOG_EVENT_DETAILS, *PSTOR_LOG_EVENT_DETAILS;

ULONG StorPortReadRegisterUlong(PVOID Ext, PULONG Register);
VOID StorPortWriteRegisterUlong(PVOID Ext, PULONG Register, ULONG Value);
ULONG StorPortInitializeRpmb(PVOID Ext, PVOID Address, PSTOR_RPMB_CAPABILITIES_DATA Data);
ULONG StorPortLogSystemEvent(PVOID Ext, PSTOR_LOG_EVENT_DETAILS Event, PULONG Room);
VOID StorPortDebugPrint(ULONG Level, const char *Format, ...) __attribute__((format(printf, 2, 3)));
