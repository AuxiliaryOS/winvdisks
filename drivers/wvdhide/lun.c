/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * \Device\AuxUfsDisk%u: what drivers in kernel mode see of a physical UFS LUN that is hidden. Partition0 is the whole LUN,
 * Partition%u one of its partitions, by the number that its layout gives: as the names below \Device\Harddisk%u, which such a
 * LUN does not have, but only to be read. QcSOCPartition looks here when it finds nothing there.
 *
 * partmgr.sys sees an empty disk, and disk.sys knows no partitions, so the table is read here.
 */
#include "hide.h"

#define ENTRIES_MOST 256                /* as many as QcSOCPartition takes */

typedef struct lun_part {
    ULONGLONG start, size;              /* bytes */
    GUID type, id;
    ULONGLONG attributes;
    WCHAR name[36];
} lun_part;

struct lun_table {
    ULONG sector;
    ULONGLONG size;                     /* of the LUN, bytes */
    ULONGLONG usable, usable_size;
    GUID id;
    ULONG slots;                        /* entries that the table on the disk has room for */
    ULONG count;                        /* those in use */
    lun_part parts[ANYSIZE_ARRAY];      /* number 1 is the first */
};

#pragma pack(push, 1)
typedef struct gpt_header {
    UCHAR signature[8];
    ULONG revision, size, crc, reserved;
    ULONGLONG self, other, first, last;
    GUID id;
    ULONGLONG entries;
    ULONG count, entry_size, entries_crc;
} gpt_header;

typedef struct gpt_entry {
    GUID type, id;
    ULONGLONG first, last, attributes;
    WCHAR name[36];
} gpt_entry;
#pragma pack(pop)

C_ASSERT(sizeof(gpt_header) == 92);
C_ASSERT(sizeof(gpt_entry) == 128);

NTSYSAPI ULONG NTAPI RtlComputeCrc32(ULONG crc, const void *data, ULONG len);    /* ntoskrnl.exe has it, the headers do not */

static const GUID unused = { 0 };

static NTSTATUS wait_for(PDEVICE_OBJECT dev, PIRP irp, KEVENT *event, IO_STATUS_BLOCK *iosb)
{
    NTSTATUS status = IoCallDriver(dev, irp);

    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(event, Executive, KernelMode, FALSE, NULL);
        status = iosb->Status;
    }
    return status;
}

static NTSTATUS read_at(PDEVICE_OBJECT disk, ULONGLONG offset, void *buf, ULONG len)
{
    LARGE_INTEGER at;
    IO_STATUS_BLOCK iosb = { 0 };
    KEVENT event;
    NTSTATUS status;
    PIRP irp;

    at.QuadPart = (LONGLONG)offset;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_READ, disk, buf, len, &at, &event, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = wait_for(disk, irp, &event, &iosb);
    return NT_SUCCESS(status) && iosb.Information != len ? STATUS_END_OF_FILE : status;
}

NTSTATUS disk_size(PDEVICE_OBJECT disk, ULONG *sector, ULONGLONG *size)
{
    DISK_GEOMETRY_EX g = { 0 };
    IO_STATUS_BLOCK iosb = { 0 };
    KEVENT event;
    NTSTATUS status;
    PIRP irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, disk, NULL, 0, &g, sizeof(g), FALSE, &event, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = wait_for(disk, irp, &event, &iosb);
    if (!NT_SUCCESS(status))
        return status;
    *sector = g.Geometry.BytesPerSector;
    *size = (ULONGLONG)g.DiskSize.QuadPart;
    if (*sector < 512 || *sector > 32768 || (*sector & (*sector - 1)) || g.DiskSize.QuadPart <= 0)
        return STATUS_UNRECOGNIZED_MEDIA;
    return STATUS_SUCCESS;
}

/* One of the two tables, the header of which is in sector lba */
static NTSTATUS read_table(PDEVICE_OBJECT disk, ULONG sector, ULONGLONG size, ULONGLONG lba, struct lun_table **out)
{
    const ULONGLONG sectors = size / sector;
    UCHAR *head = ExAllocatePool2(POOL_FLAG_NON_PAGED, sector, POOL), *list = NULL;
    struct lun_table *t = NULL;
    gpt_header h;
    ULONG bytes, whole, count = 0;
    NTSTATUS status;

    if (!head)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = read_at(disk, lba * sector, head, sector);
    if (!NT_SUCCESS(status))
        goto out;
    RtlCopyMemory(&h, head, sizeof(h));
    status = STATUS_UNRECOGNIZED_MEDIA;
    if (!RtlEqualMemory(h.signature, "EFI PART", 8) || h.size < sizeof(h) || h.size > sector || h.self != lba)
        goto out;
    RtlZeroMemory(head + FIELD_OFFSET(gpt_header, crc), sizeof(h.crc));
    if (RtlComputeCrc32(0, head, h.size) != h.crc)
        goto out;
    if (h.entry_size < sizeof(gpt_entry) || h.entry_size > 4096 || (h.entry_size & 7) || !h.count || h.count > 1024 ||
        h.first > h.last || h.last >= sectors || h.entries >= sectors)
        goto out;
    bytes = h.count * h.entry_size;
    whole = (bytes + sector - 1) & ~(sector - 1);
    /* The first table: its header, its entries, the partitions. The other one: the partitions, its entries, its header. */
    if (lba == 1 ? h.entries < 2 || h.entries >= h.first || whole / sector > h.first - h.entries
                 : h.entries <= h.last || h.entries >= lba || whole / sector > lba - h.entries)
        goto out;
    list = ExAllocatePool2(POOL_FLAG_NON_PAGED, whole, POOL);
    if (!list) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    status = read_at(disk, h.entries * sector, list, whole);
    if (!NT_SUCCESS(status))
        goto out;
    status = STATUS_UNRECOGNIZED_MEDIA;
    if (RtlComputeCrc32(0, list, bytes) != h.entries_crc)
        goto out;
    for (ULONG i = 0; i < h.count; i++) {
        const gpt_entry *e = (const gpt_entry *)(list + i * h.entry_size);

        if (RtlEqualMemory(&e->type, &unused, sizeof(unused)))
            continue;
        if (e->first < h.first || e->first > e->last || e->last > h.last)
            goto out;
        for (ULONG j = 0; j < i; j++) {
            const gpt_entry *o = (const gpt_entry *)(list + j * h.entry_size);

            if (!RtlEqualMemory(&o->type, &unused, sizeof(unused)) && e->first <= o->last && o->first <= e->last)
                goto out;
        }
        count++;
    }
    if (count > ENTRIES_MOST)
        goto out;
    t = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*t) + (SIZE_T)count * sizeof(lun_part), POOL);
    if (!t) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    t->sector = sector;
    t->size = size;
    t->usable = h.first * sector;
    t->usable_size = (h.last - h.first + 1) * sector;
    t->id = h.id;
    t->slots = h.count;
    for (ULONG i = 0; i < h.count; i++) {
        const gpt_entry *e = (const gpt_entry *)(list + i * h.entry_size);
        lun_part *p;

        if (RtlEqualMemory(&e->type, &unused, sizeof(unused)))
            continue;
        p = &t->parts[t->count++];
        p->start = e->first * sector;
        p->size = (e->last - e->first + 1) * sector;
        p->type = e->type;
        p->id = e->id;
        p->attributes = e->attributes;
        RtlCopyMemory(p->name, e->name, sizeof(p->name));
    }
    *out = t;
    status = STATUS_SUCCESS;
out:
    if (list)
        ExFreePoolWithTag(list, POOL);
    ExFreePoolWithTag(head, POOL);
    return status;
}

/* The table of the LUN on disk, which is disk.sys: the first one, or the one at the end when that is damaged */
NTSTATUS lun_read_table(PDEVICE_OBJECT disk, struct lun_table **out)
{
    ULONG sector;
    ULONGLONG size;
    NTSTATUS status = disk_size(disk, &sector, &size);

    if (!NT_SUCCESS(status))
        return status;
    if (size / sector < 3)
        return STATUS_UNRECOGNIZED_MEDIA;
    status = read_table(disk, sector, size, 1, out);
    return NT_SUCCESS(status) ? status : read_table(disk, sector, size, size / sector - 1, out);
}

/* Both were made by read_table(), in memory that was all zeros. */
BOOLEAN lun_same_table(const struct lun_table *a, const struct lun_table *b)
{
    return a->count == b->count && RtlEqualMemory(a, b, sizeof(*a) + (SIZE_T)a->count * sizeof(lun_part));
}

/* "", "\" and "\Partition0" are the whole LUN. */
static NTSTATUS parse_name(const UNICODE_STRING *name, ULONG count, ULONG *number)
{
    UNICODE_STRING prefix = RTL_CONSTANT_STRING(L"\\Partition");
    ULONG n = 0;

    *number = 0;
    if (!name->Length || (name->Length == sizeof(WCHAR) && name->Buffer[0] == L'\\'))
        return STATUS_SUCCESS;
    if (name->Length <= prefix.Length || name->Length > prefix.Length + 3 * sizeof(WCHAR) ||
        !RtlPrefixUnicodeString(&prefix, name, TRUE))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    for (USHORT i = prefix.Length / sizeof(WCHAR); i < name->Length / sizeof(WCHAR); i++) {
        if (name->Buffer[i] < L'0' || name->Buffer[i] > L'9')
            return STATUS_OBJECT_NAME_NOT_FOUND;
        n = n * 10 + (name->Buffer[i] - L'0');
    }
    if (n > count)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *number = n;
    return STATUS_SUCCESS;
}

/* The end of a request that has the remove lock of h */
static NTSTATUS done(hide_dev *h, PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    IoReleaseRemoveLock(&h->remove, irp);
    return status;
}

static IO_COMPLETION_ROUTINE sent;
static NTSTATUS sent(PDEVICE_OBJECT dev, PIRP irp, PVOID context)
{
    hide_dev *h = context;

    UNREFERENCED_PARAMETER(dev);
    if (irp->PendingReturned)
        IoMarkIrpPending(irp);
    IoReleaseRemoveLock(&h->remove, irp);
    return STATUS_CONTINUE_COMPLETION;
}

/* The request to disk.sys: as it is, or a read of len bytes at *offset */
static NTSTATUS send(hide_dev *h, PIRP irp, const ULONGLONG *offset, ULONG len)
{
    IoCopyCurrentIrpStackLocationToNext(irp);
    if (offset) {
        PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(irp);

        next->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)*offset;
        next->Parameters.Read.Length = len;
    }
    IoSetCompletionRoutine(irp, sent, h, TRUE, TRUE, TRUE);
    return IoCallDriver(h->lower, irp);
}

static NTSTATUS lun_read(hide_dev *h, PIRP irp, ULONG number)
{
    const struct lun_table *t = h->table;
    const ULONGLONG start = number ? t->parts[number - 1].start : 0, size = number ? t->parts[number - 1].size : t->size;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    const LONGLONG at = sp->Parameters.Read.ByteOffset.QuadPart;
    const ULONG len = sp->Parameters.Read.Length;
    ULONGLONG from;

    if (at < 0 || (at & (t->sector - 1)) || (len & (t->sector - 1)))
        return done(h, irp, STATUS_INVALID_PARAMETER, 0);
    if (!len)
        return done(h, irp, STATUS_SUCCESS, 0);
    if ((ULONGLONG)at >= size)
        return done(h, irp, STATUS_END_OF_FILE, 0);
    from = start + (ULONGLONG)at;
    return send(h, irp, &from, (ULONG)min(len, size - (ULONGLONG)at));
}

static void describe(const struct lun_table *t, ULONG number, PARTITION_INFORMATION_EX *p)
{
    const lun_part *part = &t->parts[number - 1];

    p->PartitionStyle = PARTITION_STYLE_GPT;
    p->StartingOffset.QuadPart = (LONGLONG)part->start;
    p->PartitionLength.QuadPart = (LONGLONG)part->size;
    p->PartitionNumber = number;
    p->Gpt.PartitionType = part->type;
    p->Gpt.PartitionId = part->id;
    p->Gpt.Attributes = part->attributes;
    RtlCopyMemory(p->Gpt.Name, part->name, sizeof(p->Gpt.Name));
}

static NTSTATUS lun_control(hide_dev *h, PIRP irp, ULONG number)
{
    const struct lun_table *t = h->table;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    const ULONG room = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID out = irp->AssociatedIrp.SystemBuffer;

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_DISK_GET_DRIVE_LAYOUT_EX: {
        DRIVE_LAYOUT_INFORMATION_EX *d = out;
        ULONG need = FIELD_OFFSET(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) + t->count * sizeof(PARTITION_INFORMATION_EX);

        need = max(need, sizeof(*d));
        if (number)
            return done(h, irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        if (room < need)
            return done(h, irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(d, need);
        d->PartitionStyle = PARTITION_STYLE_GPT;
        d->PartitionCount = t->count;
        d->Gpt.DiskId = t->id;
        d->Gpt.StartingUsableOffset.QuadPart = (LONGLONG)t->usable;
        d->Gpt.UsableLength.QuadPart = (LONGLONG)t->usable_size;
        d->Gpt.MaxPartitionCount = t->slots;
        for (ULONG i = 0; i < t->count; i++)
            describe(t, i + 1, &d->PartitionEntry[i]);
        return done(h, irp, STATUS_SUCCESS, need);
    }
    case IOCTL_DISK_GET_PARTITION_INFO_EX:
        if (!number)
            return done(h, irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        if (room < sizeof(PARTITION_INFORMATION_EX))
            return done(h, irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(out, sizeof(PARTITION_INFORMATION_EX));
        describe(t, number, out);
        return done(h, irp, STATUS_SUCCESS, sizeof(PARTITION_INFORMATION_EX));
    case IOCTL_DISK_GET_LENGTH_INFO:
        if (room < sizeof(GET_LENGTH_INFORMATION))
            return done(h, irp, STATUS_BUFFER_TOO_SMALL, 0);
        ((GET_LENGTH_INFORMATION *)out)->Length.QuadPart = (LONGLONG)(number ? t->parts[number - 1].size : t->size);
        return done(h, irp, STATUS_SUCCESS, sizeof(GET_LENGTH_INFORMATION));
    case IOCTL_DISK_IS_WRITABLE:
        return done(h, irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
    case IOCTL_STORAGE_QUERY_PROPERTY:
        return send(h, irp, NULL, 0);
    default:
        return done(h, irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* The device that an open file depends on: QcSOCPartition reports it for the order of power changes. */
static NTSTATUS relations(hide_dev *h, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    DEVICE_RELATIONS *r;

    if (sp->MinorFunction != IRP_MN_QUERY_DEVICE_RELATIONS ||
        sp->Parameters.QueryDeviceRelations.Type != TargetDeviceRelation)
        return done(h, irp, irp->IoStatus.Status, irp->IoStatus.Information);
    r = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*r), POOL);
    if (!r)
        return done(h, irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    r->Count = 1;
    r->Objects[0] = h->pdo;
    ObReferenceObject(h->pdo);
    return done(h, irp, STATUS_SUCCESS, (ULONG_PTR)r);
}

/*
 * The number of the partition is in FsContext2 of the file. Every open file counts as a user of the LUN, so that it is not stopped
 * or removed by request. After a surprise removal all fails but closing the files.
 */
NTSTATUS lun_dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG number = sp->FileObject ? (ULONG)(ULONG_PTR)sp->FileObject->FsContext2 : 0;
    hide_dev *h = NULL;
    NTSTATUS status;

    if (sp->MajorFunction == IRP_MJ_CLOSE || sp->MajorFunction == IRP_MJ_CLEANUP) {
        if (sp->MajorFunction == IRP_MJ_CLOSE)
            lun_closed(dev);
        status = STATUS_SUCCESS;
    } else {
        status = irp->RequestorMode == KernelMode ? lun_use(dev, irp, sp->MajorFunction == IRP_MJ_CREATE, &h)
                                                  : STATUS_ACCESS_DENIED;
    }
    if (!h) {
        irp->IoStatus.Status = status;
        irp->IoStatus.Information = 0;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return status;
    }
    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        status = sp->FileObject->RelatedFileObject ? STATUS_OBJECT_NAME_NOT_FOUND
                                                   : parse_name(&sp->FileObject->FileName, h->table->count, &number);
        if (!NT_SUCCESS(status)) {
            lun_closed(dev);            /* there will be no IRP_MJ_CLOSE for it */
            return done(h, irp, status, 0);
        }
        sp->FileObject->FsContext2 = (PVOID)(ULONG_PTR)number;
        return done(h, irp, STATUS_SUCCESS, FILE_OPENED);
    case IRP_MJ_READ:
        return lun_read(h, irp, number);
    case IRP_MJ_WRITE:
        return done(h, irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    case IRP_MJ_FLUSH_BUFFERS:
        return done(h, irp, STATUS_SUCCESS, 0);
    case IRP_MJ_DEVICE_CONTROL:
        return lun_control(h, irp, number);
    case IRP_MJ_PNP:
        return relations(h, irp);
    default:
        return done(h, irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* The device of h, which has its table, under the first free number */
NTSTATUS lun_create(hide_dev *h)
{
    for (ULONG n = 0; n < LUN_MOST; n++) {
        WCHAR text[] = L"\\Device\\AuxUfsDisk0";
        UNICODE_STRING name;
        PDEVICE_OBJECT dev;
        lun_dev *l;
        NTSTATUS status;

        text[RTL_NUMBER_OF(text) - 2] = (WCHAR)(L'0' + n);      /* one digit is enough for LUN_MOST */
        RtlInitUnicodeString(&name, text);
        /* Not FILE_DEVICE_DISK: that would get a VPB, and "\Partition%u" would be looked up in a file system on it. */
        status = IoCreateDevice(h->self->DriverObject, sizeof(*l), &name, FILE_DEVICE_UNKNOWN,
                                FILE_DEVICE_SECURE_OPEN | FILE_READ_ONLY_DEVICE, FALSE, &dev);
        if (status == STATUS_OBJECT_NAME_COLLISION)
            continue;
        if (!NT_SUCCESS(status))
            return status;
        l = dev->DeviceExtension;
        l->kind = DEV_LUN;
        l->hide = h;
        dev->StackSize = h->lower->StackSize + 1;
        dev->AlignmentRequirement = h->lower->AlignmentRequirement;
        dev->SectorSize = (USHORT)h->table->sector;
        dev->Flags |= DO_DIRECT_IO;
        h->lun = dev;
        h->number = n;
        dev->Flags &= ~DO_DEVICE_INITIALIZING;
        return STATUS_SUCCESS;
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}
