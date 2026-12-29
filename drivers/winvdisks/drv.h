/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * winvdisks.sys: a bus whose children are virtual disks.
 *
 * A root-enumerated device (ROOT\winvdisks) is the bus. IOCTL_WVD_ATTACH opens an image and reports a child
 * that looks like a SCSI disk, so that the inbox disk.sys drives it. SRBs are queued to one thread for each
 * disk, which also gives the image core the serialization it wants.
 *
 *   image file on a Windows volume  -> source.c (file)      -> core/ formats -> disk.c -> disk.sys
 *   partition -> source.c (partition) -> core/fs.c file     -> core/ formats -> disk.c -> disk.sys
 *
 * The partition may lie on any disk: one of storport's, or the decrypted userdata disk of wvdufs.sys.
 * A disk is read only unless asked for otherwise. Writing through a partition changes blocks the image already has there
 * (core/wvd_fs.h). On ext4 and f2fs an image also gets more of them, and can be made and removed (core/wvd_volume.h, fs/).
 *
 * The bus and the disk PDO come from f2fsvd.sys of winf2fs (910a8e9), relicensed by its author.
 */
#ifndef WVD_DRV_H
#define WVD_DRV_H

#include <ntifs.h>
#include <ntddstor.h>
#include <ntdddisk.h>
#include <ntddscsi.h>
#include <srb.h>
#include <scsi.h>
#include <ntstrsafe.h>
#include <intrin.h>
#include "../../core/wvd.h"
#include "../../core/wvd_fs.h"
#include "../../include/wvd_ioctl.h"
#include "../../include/wvdhide.h"
#include "../../include/wvd_gpt.h"

#define WVD_POOL 'dDvW'
#define WVD_MAX_TRANSFER (1024u * 1024u)
/* Why a disk does nothing by itself, each cleared by what ends it only */
#define HALT_SHUTDOWN 1u                /* SRB_FUNCTION_SHUTDOWN */
#define HALT_UNIT 2u                    /* START STOP UNIT */
#define HALT_POWER 4u                   /* not in D0 */
#define HALT_PNP 8u                     /* stopped or removed by PnP */
/* The volume with the image is full, and Windows runs from that disk: its number, where it wanted to write, its size, and a WVD_E* */
#define WVD_BUGCHECK_NO_SPACE 0x57564446u       /* "WVDF" */

typedef enum { KIND_BUS = 1, KIND_DISK, KIND_CONTROL } dev_kind;

typedef struct bus_dev {
    dev_kind kind;
    PDEVICE_OBJECT self, pdo, lower;
} bus_dev;

/* Of one who waits for a detached disk to be closed */
typedef struct closing {
    KEVENT done;
    int result;                         /* WVD_* of the last flush */
} closing;

typedef struct disk_dev {
    dev_kind kind;
    PDEVICE_OBJECT self;
    LIST_ENTRY link;                    /* g.disks */
    ULONG id;
    BOOLEAN reported;                   /* the PnP manager knows it (g.lock) */
    BOOLEAN missing;                    /* detached: is left out of the next relations (g.lock) */
    BOOLEAN omitted;                    /* the PnP manager has been told so: the next IRP_MN_REMOVE_DEVICE is the last (g.lock) */
    BOOLEAN ended;                      /* that one has come (g.lock) */
    BOOLEAN leaving;                    /* IRP_MN_QUERY_STOP/REMOVE_DEVICE has been granted: no image on it is opened (g.lock) */
    closing *waiter;                    /* told when that is done, or NULL (g.lock) */
    BOOLEAN started;                    /* Windows uses it: from IRP_MN_START_DEVICE until it is removed (g.lock) */
    LONG paging;                        /* page files and other special uses of it: it cannot be detached (g.lock) */
    LONG told[DeviceUsageTypeBoot + 1]; /* by DEVICE_USAGE_NOTIFICATION_TYPE: what the devices below know of (g.lock) */
    BOOLEAN boot;                       /* from the registry: never detached */
    BOOLEAN direct;                     /* no file system of Windows below: may carry a page file */
    ULONG host;                         /* id of the disk of ours that the image is on, or 0 (g.lock) */
    ULONG parents;                      /* open files on it that are parents of an image (g.lock) */
    CHAR serial[12];

    wvd_source *src;
    PDEVICE_OBJECT below;               /* the disk that src is on and has a reference to, or NULL: see disk_attach() */
    wvd_image *img;
    wvd_info info;
    WCHAR path[WVD_PATH_CHARS];

    KSPIN_LOCK queue_lock;
    LIST_ENTRY queue;
    BOOLEAN stopping;                   /* queue_lock: nothing more is queued */
    ULONG halted;                       /* queue_lock: HALT_*; nothing in the background while one is set */
    BOOLEAN stepping;                   /* queue_lock: the thread is in a step of compaction */
    PIRP power_irp;                     /* queue_lock: the power-down that waits for that step */
    LONG barriers;                      /* requests but READs in the queue (queue_lock) */
    KSEMAPHORE wake;
    PETHREAD thread;
    UCHAR *buffer;                      /* WVD_MAX_TRANSFER, for the thread */
    LONG inflight;                      /* requests on their way in the disk below (queue_lock) */
    KEVENT idle;                        /* set when inflight becomes 0 */
    BOOLEAN slow;                       /* the thread uses the image, nobody else may (queue_lock) */
    BOOLEAN compacting;                 /* for the thread: wvd_compact has more to do */
    ULONGLONG discarded;                /* wvd_discarded, for showing */
    ULONGLONG refused;                  /* for the thread: as much was discarded when making it smaller failed */
    ULONGLONG eager;                    /* until this time (100 ns since the start) little is enough to go on making it smaller */
    BOOLEAN unflushed;                  /* for the thread: the image wrote about itself since the last flush */
} disk_dev;

/* A partition that sources are open on: who looks at its file system or changes it holds the mutex. */
typedef struct partition {
    LIST_ENTRY link;                    /* g.partitions */
    PDEVICE_OBJECT disk;
    ULONGLONG start;
    LONG refs;                          /* g.lock */
    BOOLEAN whole;                      /* a writable disk is all of it, nobody else may open it (g.lock) */
    KMUTEX mutex;
    void *shared;                       /* of core/fs.c */
} partition;

typedef struct globals {
    PDRIVER_OBJECT driver;
    PDEVICE_OBJECT control;
    bus_dev *bus;
    FAST_MUTEX lock;                    /* bus, disks, partitions */
    KMUTEX changing;                    /* taken before lock: opening, making or removing an image, or starting to detach a disk */
    LIST_ENTRY disks, partitions;
    PCALLBACK_OBJECT reader;            /* tells wvdhide.sys that we can use the disks it hides */
    LONG last_id;
    struct { ULONG id; int result; } late[16];  /* disks that closed when nobody waited, the newest of them (lock) */
    ULONG lates;
    LONG read_errors;                   /* reads of a source that failed */
    BOOLEAN removing;                   /* the bus is about to go (lock) */
    KEVENT boot_stopping;               /* the boot thread is to end */
    UNICODE_STRING service_key;         /* copy of the driver's registry path */
    PETHREAD boot_thread;               /* looking for the boot disk */
} globals;

extern globals g;

#define WVDLOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "winvdisks: " fmt "\n", ##__VA_ARGS__)

NTSTATUS wvd_complete(PIRP irp, NTSTATUS status, ULONG_PTR info);

/* control.c */
NTSTATUS control_create(void);
void control_delete(void);
NTSTATUS control_ioctl(PIRP irp);
/* The strings in a are ended here, wherever they come from. */
int control_attach(WVD_ATTACH *a, BOOLEAN boot, ULONG *id);

/* boot.c */
void boot_start(void);
void boot_end(void);                    /* only asks the thread to end */
void boot_stop(void);                   /* g.bus is NULL */

/* disk.c */
BOOLEAN disk_stays(ULONG id);
/* A parent of an image is open on that disk, which stays until it is let go. FALSE: the disk is not there. */
BOOLEAN disk_hold(ULONG id);
void disk_let_go(ULONG id);
/* Takes src on success. path is only for showing. host: the id of the disk of ours under src, or 0 */
/* below: the disk that src is on, which src has a reference to; NULL: src is a file on a volume of Windows */
int disk_attach(wvd_source *src, const WVD_ATTACH *a, BOOLEAN boot, ULONG host, PDEVICE_OBJECT below, ULONG *id);
/* pull: as if it was pulled out. Else STATUS_FILES_OPEN: it stays, as Windows uses it, and has to remove the device first. */
NTSTATUS disk_detach(ULONG id, BOOLEAN pull);
void disk_drop_unreported(void);        /* g.bus is NULL or g.removing set */
NTSTATUS disk_dispatch(disk_dev *d, PIRP irp);

/* source.c */
/* An IRP for the disk that src is a range of, with the pages of mdl from va on; NULL: src is a file, or no memory. thread must not
 * end before the IRP has completed. */
PIRP source_prepare(wvd_source *src, BOOLEAN write, BOOLEAN through, ULONGLONG offset, PMDL mdl, PVOID va, ULONG len,
                    PETHREAD thread, PIO_COMPLETION_ROUTINE done, PVOID ctx, PDEVICE_OBJECT *dev);
void source_release(PIRP irp);
/* IRP_MN_DEVICE_USAGE_NOTIFICATION to the whole stack of dev */
NTSTATUS send_usage(PDEVICE_OBJECT dev, DEVICE_USAGE_NOTIFICATION_TYPE type, BOOLEAN in_path);
int source_open_file(PCUNICODE_STRING nt_path, BOOLEAN writable, wvd_source **out);
/* A new, empty file, open for writing; and removing it again, which takes effect when it is closed */
int source_create_file(PCUNICODE_STRING nt_path, wvd_source **out);
void source_delete_file(wvd_source *src);
int source_open_partition(const GUID *part, BOOLEAN writable, wvd_source **out);
/*
 * path in the file system fs on it; empty: the partition itself. host, unless NULL: the disk of ours it is on, or 0. disk: the one the
 * partition is on, ours or not. It has no reference of its own: *out has one until it is closed.
 */
int source_open_on_partition(const GUID *part, const char *fs, PCUNICODE_STRING path, BOOLEAN writable, ULONG *host,
                             PDEVICE_OBJECT *disk, wvd_source **out);
/* A file opened by source_open_file: the id of the disk of ours that it is on, or 0 */
int source_file_host(wvd_source *src, ULONG *id);
/* wvd_options.open_parent; ctx: the WVD_ATTACH */
int source_open_parent(void *ctx, wvd_source *child, const char *path, wvd_source **out);

#endif
