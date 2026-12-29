/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Control interface of winvdisks.sys: \\.\winvdisks, for administrators and SYSTEM only. */
#ifndef WVD_IOCTL_H
#define WVD_IOCTL_H

#define WVD_DEVICE_NT L"\\Device\\winvdisks"
#define WVD_DEVICE_DOS L"\\DosDevices\\winvdisks"
#define WVD_DEVICE_WIN32 L"\\\\.\\winvdisks"
#define WVD_IOCTL_VERSION 2
#define WVD_PATH_CHARS 1024

/* in: WVD_ATTACH, out: WVD_ATTACH_RESULT */
#define IOCTL_WVD_ATTACH CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x800, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
/*
 * in: WVD_DETACH. STATUS_FILES_OPEN: Windows uses the disk, and it stays. Have the device removed first, as wvdctl does with
 * CM_Query_And_Remove_SubTree: what Windows still has in memory for the volumes on it is written then, and Windows refuses while
 * something on it is open. With WVD_DETACH_PULL the disk is gone at once, as if it was pulled out, and what was not written yet
 * is lost.
 * Returns when the image is closed. STATUS_IO_DEVICE_ERROR: the disk is gone, but its last flush failed.
 * STATUS_IO_TIMEOUT: not closed yet, as the disk is still open or slow to write. Calling it again with the same id goes on waiting,
 * and still gives the result when the image was closed meanwhile (for the last 16 of them).
 */
#define IOCTL_WVD_DETACH CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x805, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
/*
 * in: ULONG id. For old tools: the same without flags, so they are told STATUS_FILES_OPEN. Do not use it: drivers up to 1.0.14.0
 * have only this one, and with them the disk is pulled out. They do not know IOCTL_WVD_DETACH and say so.
 */
#define IOCTL_WVD_DETACH_OLD CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x801, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
/* out: as many WVD_DISK_INFO as fit; STATUS_BUFFER_OVERFLOW (ERROR_MORE_DATA) if there are more */
#define IOCTL_WVD_LIST CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x802, METHOD_BUFFERED, FILE_READ_DATA)
/* in: WVD_CREATE, out: LONG, one of WVD_E*. A new image without data; its folders are made, too, on a partition. */
#define IOCTL_WVD_CREATE CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x803, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
/* in: WVD_CREATE without Format, SectorSize and Size, out: LONG. A file on a partition, unless it is in use */
#define IOCTL_WVD_REMOVE CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x804, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)

#define WVD_DETACH_PULL 1u      /* for WVD_DETACH.Flags */

typedef struct _WVD_DETACH {
    ULONG Id;
    ULONG Flags;
} WVD_DETACH;

typedef enum _WVD_SOURCE {
    WvdSourceFile = 1,          /* Path is an NT path, opened through the file system of Windows */
    WvdSourcePartition = 2,     /* Path is inside the file system on Partition, read by our own file system layer;
                                   empty: the partition itself is the image */
} WVD_SOURCE;

typedef struct _WVD_ATTACH {
    ULONG Version;              /* WVD_IOCTL_VERSION */
    ULONG Source;
    GUID Partition;             /* unique GUID of a GPT partition */
    CHAR Format[16];            /* empty: detect */
    CHAR FileSystem[16];        /* empty: detect */
    ULONG Flags;                /* WVD_ATTACH_* */
    WCHAR Path[WVD_PATH_CHARS]; /* with NUL */
} WVD_ATTACH;

/*
 * Fails when that is not safe, instead of attaching read only. Without it, a whole partition as the disk is not a consistent
 * snapshot: whoever else writes it meanwhile is seen as it goes.
 */
#define WVD_ATTACH_WRITABLE 1u

typedef struct _WVD_ATTACH_RESULT {
    ULONG Id;                   /* 0: failed */
    LONG Error;                 /* WVD_E* of core/wvd.h */
} WVD_ATTACH_RESULT;

typedef struct _WVD_CREATE {
    ULONG Version;              /* WVD_IOCTL_VERSION */
    ULONG Source;               /* and Partition, FileSystem, Path: as in WVD_ATTACH. On a partition: ext4 or f2fs */
    GUID Partition;
    CHAR Format[16];
    CHAR FileSystem[16];
    ULONG Flags;                /* 0 */
    ULONG SectorSize;           /* 512, or 4096 for vhdx */
    ULONGLONG Size;             /* of the disk, bytes */
    WCHAR Path[WVD_PATH_CHARS];
    /*
     * Not empty: a vhdx on top of this one, by its path from the folder of Path. Format, SectorSize and Size are not used. On a
     * partition only. The parent must not be written any more.
     */
    WCHAR Parent[WVD_PATH_CHARS];
} WVD_CREATE;

typedef struct _WVD_DISK_INFO {
    ULONG Id;
    ULONG SectorSize;
    ULONGLONG Size;
    ULONG Depth;                /* parent images */
    ULONG Flags;
    CHAR Format[16];
    WCHAR Path[WVD_PATH_CHARS];
    ULONGLONG FileSize;         /* of the image, what it uses */
    ULONGLONG Discarded;        /* by Windows since the image was made smaller last */
} WVD_DISK_INFO;

#define WVD_DISK_READ_ONLY 1u
#define WVD_DISK_DIRTY 2u       /* the image was not closed cleanly */
#define WVD_DISK_COMPACTING 4u  /* it is being made smaller */

/*
 * A disk to attach whenever the driver starts, such as the one Windows boots from. In the service key, below
 * Parameters\Boot, one value holds all of it, so that it changes at once:
 *   Disk        REG_MULTI_SZ
 *     partition={GUID}      of the GPT partition
 *     path=/PATH            of the image on it, as in WVD_ATTACH; or else, never both:
 *     whole                 the partition is the image
 *     format=..., filesystem=...   optional
 *     writable              optional; without it a whole partition is not a snapshot, as others may write it meanwhile
 * With anything else in it nothing is attached. Without Disk, the values of older versions count: Partition and Path
 * (REG_SZ, both needed), Format and FileSystem (REG_SZ), Writable (REG_DWORD).
 *
 * That is what the image says about itself, and wrong in a copy with another name. The firmware knows which image it has started:
 * with WVD_BOOT_IMAGE_NAME, a variable that is volatile (boot service and runtime access, nothing else), the partition and the path
 * are from there. If those are others than the values above say, the format is detected. It is not writable if the values above are
 * there and do not say so, or with WVD_BOOT_IMAGE_READ_ONLY.
 * Nothing is attached, and so Windows does not start, when the variable is there, but cannot be read or has anything in it that is
 * not known here, when the values above cannot be read, or when the image that the variable names cannot be opened: to go on with
 * another image would mix the system that has been loaded with the files of another one.
 */
#define WVD_BOOT_KEY L"Parameters\\Boot"
#define WVD_BOOT_VALUE L"Disk"

#define WVD_BOOT_IMAGE_NAME L"AuxBootImage"
#define WVD_BOOT_IMAGE_GUID { 0x09ad5526, 0xf0f4, 0x4d99, { 0xb2, 0x3d, 0x9e, 0xcc, 0xcd, 0xbb, 0x23, 0x03 } }
#define WVD_BOOT_IMAGE_ATTRIBUTES 6u            /* EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS */
#define WVD_BOOT_IMAGE_SIGNATURE 0x4d494241u    /* "ABIM" */
#define WVD_BOOT_IMAGE_VERSION 1
#define WVD_BOOT_IMAGE_READ_ONLY 1u
#define WVD_BOOT_IMAGE_MOST 4096                /* bytes of the variable */

typedef struct _WVD_BOOT_IMAGE {
    ULONG Signature;
    USHORT Version;
    USHORT HeaderSize;          /* the path is at this offset */
    ULONG TotalSize;            /* of the variable */
    ULONG Flags;                /* WVD_BOOT_IMAGE_* */
    GUID Partition;             /* as in the GPT of the real disk */
    ULONG PathSize;             /* bytes of the path: UTF-8, absolute, without NUL */
} WVD_BOOT_IMAGE;

#endif
