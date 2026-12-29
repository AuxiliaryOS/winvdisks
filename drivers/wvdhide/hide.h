/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HIDE_H
#define HIDE_H

#include <ntifs.h>
#include <ntddstor.h>
#include <ntdddisk.h>
#include <ntddscsi.h>
#include "../../include/wvdhide.h"

#define POOL 'hDvW'
#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "wvdhide: " fmt "\n", ##__VA_ARGS__)

#define LUN_MOST 10                     /* the numbers of \Device\AuxUfsDisk%u; QcSOCPartition looks at no more */

typedef enum { DEV_FILTER, DEV_CONTROL, DEV_LUN } dev_kind;     /* the first member of every device extension */

/* What a disk is kept from: nothing, or all above us. winvdisks.sys, or for a LUN \Device\AuxUfsDisk%u, reaches it below us. */
typedef enum { HIDE_NOTHING, HIDE_ALL } hide_mode;

struct lun_table;

typedef struct hide_dev {
    dev_kind kind;                      /* DEV_FILTER */
    PDEVICE_OBJECT self, pdo, lower;
    LIST_ENTRY link;                    /* hidden */
    hide_mode mode;                     /* set while it is started */
    BOOLEAN started;                    /* from IRP_MN_START_DEVICE until it is stopped or gone (lock) */
    BOOLEAN leaving;                    /* IRP_MN_QUERY_STOP/REMOVE_DEVICE has been granted (lock) */
    LONG users;                         /* releases that are owed, and open files of a LUN (lock) */
    PSECURITY_DESCRIPTOR access;        /* what the disk had before it was hidden; NULL: it has that (deciding) */
    BOOLEAN off;                        /* its interface has been turned off by us, and not on again (deciding) */
    BOOLEAN wanted;                     /* IOCTL_WVDHIDE_RELEASE came for it, and it is not an ordinary disk yet (deciding) */
    PDEVICE_OBJECT lun;                 /* a physical LUN: its \Device\AuxUfsDisk%u, from the first start on; else NULL */
    ULONG number;                       /* of that */
    struct lun_table *table;            /* with lun, and never changed: these LUNs are read only */
    ULONG sector;                       /* of the disk, while it is hidden */
    ULONGLONG size;                     /* the same, bytes */
    volatile BOOLEAN read;              /* since the last start its first sector has been read: partmgr.sys knows the device */
    IO_REMOVE_LOCK remove;
} hide_dev;

typedef struct control_dev {
    dev_kind kind;                      /* DEV_CONTROL */
} control_dev;

typedef struct lun_dev {
    dev_kind kind;                      /* DEV_LUN */
    hide_dev *hide;                     /* NULL once that is gone (lock) */
} lun_dev;

/* wvdhide.c */
NTSTATUS lun_use(PDEVICE_OBJECT dev, PIRP irp, BOOLEAN open, hide_dev **h);     /* with the remove lock, tag irp */
void lun_closed(PDEVICE_OBJECT dev);                            /* once for each lun_use() with open that succeeded */

/* lun.c */
NTSTATUS disk_size(PDEVICE_OBJECT disk, ULONG *sector, ULONGLONG *size);
NTSTATUS lun_read_table(PDEVICE_OBJECT disk, struct lun_table **out);   /* ExFreePoolWithTag(POOL) */
BOOLEAN lun_same_table(const struct lun_table *a, const struct lun_table *b);
NTSTATUS lun_create(hide_dev *h);
NTSTATUS lun_dispatch(PDEVICE_OBJECT dev, PIRP irp);

#endif
