/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The control device: attach, detach, list, create and remove, see include/wvd_ioctl.h. */
#include "drv.h"
#include <wdmsec.h>

NTSTATUS control_create(void)
{
    static const GUID class_guid = { 0x3c1b7c0e, 0x52d4, 0x4a0b, { 0x9d, 0x3a, 0x7e, 0x61, 0x90, 0x5b, 0x2f, 0xc4 } };
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVD_DEVICE_NT), link = RTL_CONSTANT_STRING(WVD_DEVICE_DOS);
    PDEVICE_OBJECT dev;
    NTSTATUS status;

    if (g.control)                      /* the bus was only stopped */
        return STATUS_SUCCESS;
    status = IoCreateDeviceSecure(g.driver, sizeof(dev_kind), &name, FILE_DEVICE_BUS_EXTENDER, FILE_DEVICE_SECURE_OPEN,
                                  FALSE, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL, &class_guid, &dev);

    if (!NT_SUCCESS(status))
        return status;
    *(dev_kind *)dev->DeviceExtension = KIND_CONTROL;
    status = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(dev);
        return status;
    }
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    g.control = dev;
    return STATUS_SUCCESS;
}

void control_delete(void)
{
    UNICODE_STRING link = RTL_CONSTANT_STRING(WVD_DEVICE_DOS);

    if (!g.control)
        return;
    IoDeleteSymbolicLink(&link);
    IoDeleteDevice(g.control);
    g.control = NULL;
}

static int attach(WVD_ATTACH *a, BOOLEAN boot, ULONG *id)
{
    BOOLEAN writable = a->Flags & WVD_ATTACH_WRITABLE;
    wvd_source *src = NULL;
    PDEVICE_OBJECT below = NULL;
    UNICODE_STRING path;
    ULONG host = 0;
    int r;

    if (a->Flags & ~WVD_ATTACH_WRITABLE)
        return WVD_EINVAL;
    a->Format[sizeof(a->Format) - 1] = 0;
    a->FileSystem[sizeof(a->FileSystem) - 1] = 0;
    a->Path[WVD_PATH_CHARS - 1] = 0;
    RtlInitUnicodeString(&path, a->Path);

    if (a->Source == WvdSourceFile) {
        r = source_open_file(&path, writable, &src);
        if (!r) {
            r = source_file_host(src, &host);
            if (r)
                src->close(src);
        }
    } else if (a->Source == WvdSourcePartition) {
        r = source_open_on_partition(&a->Partition, a->FileSystem, &path, writable, &host, &below, &src);
    } else {
        return WVD_EINVAL;
    }
    if (r)
        return r;
    r = disk_attach(src, a, boot, host, below, id);
    if (r)
        src->close(src);
    return r;
}

/* With g.changing: the bus may have gone while that was waited for, and nothing is begun then. */
static BOOLEAN bus_going(void)
{
    BOOLEAN going;

    ExAcquireFastMutex(&g.lock);
    going = !g.bus || g.removing;
    ExReleaseFastMutex(&g.lock);
    return going;
}

int control_attach(WVD_ATTACH *a, BOOLEAN boot, ULONG *id)
{
    int r;

    KeWaitForSingleObject(&g.changing, Executive, KernelMode, FALSE, NULL);
    r = bus_going() ? WVD_EIO : attach(a, boot, id);    /* disk_attach looks again, but the image would be open for writing before */
    KeReleaseMutex(&g.changing, FALSE);
    return r;
}

static int to_utf8(PCUNICODE_STRING from, char **out)
{
    ULONG bytes = 0, room = from->Length / 2 * 3 + 1;

    *out = ExAllocatePool2(POOL_FLAG_NON_PAGED, room, WVD_POOL);
    if (!*out)
        return WVD_ENOMEM;
    return RtlUnicodeToUTF8N(*out, room - 1, &bytes, from->Buffer, from->Length) == STATUS_SUCCESS ? WVD_OK : WVD_EINVAL;
}

/* Make the image, or remove it */
static int make(WVD_CREATE *a, BOOLEAN remove)
{
    UNICODE_STRING path;
    wvd_source *src = NULL;
    ULONG host;
    int r;

    a->Format[sizeof(a->Format) - 1] = 0;
    a->FileSystem[sizeof(a->FileSystem) - 1] = 0;
    a->Path[WVD_PATH_CHARS - 1] = 0;
    RtlInitUnicodeString(&path, a->Path);
    if (a->Version != WVD_IOCTL_VERSION || a->Flags || !path.Length)
        return WVD_EINVAL;
    a->Parent[WVD_PATH_CHARS - 1] = 0;
    if (a->Source == WvdSourcePartition) {
        WVD_ATTACH *up = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*up), WVD_POOL);
        char *utf8 = NULL, *parent = NULL;
        UNICODE_STRING parent_path;

        RtlInitUnicodeString(&parent_path, a->Parent);
        r = up ? to_utf8(&path, &utf8) : WVD_ENOMEM;
        if (!r && parent_path.Length)
            r = to_utf8(&parent_path, &parent);
        if (!r)
            r = source_open_partition(&a->Partition, TRUE, &src);
        if (!r) {
            wvd_options opts = { .open_parent = source_open_parent, .ctx = up };

            up->Source = WvdSourcePartition;    /* where parents of the parent are looked for */
            up->Partition = a->Partition;
            RtlCopyMemory(up->FileSystem, a->FileSystem, sizeof(up->FileSystem));
            RtlCopyMemory(up->Path, a->Path, sizeof(up->Path));
            r = remove ? wvd_fs_remove_file(src, a->FileSystem, utf8)
              : parent ? wvd_fs_create_child(src, a->FileSystem, utf8, parent, &opts)
                       : wvd_fs_create_image(src, a->FileSystem, utf8, a->Format, a->Size, a->SectorSize);
            src->close(src);
        }
        if (parent)
            ExFreePoolWithTag(parent, WVD_POOL);
        if (utf8)
            ExFreePoolWithTag(utf8, WVD_POOL);
        if (up)
            ExFreePoolWithTag(up, WVD_POOL);
        return r;
    }
    if (*a->Parent)
        return WVD_EUNSUPP;             /* diskpart does that on the file systems of Windows */
    if (a->Source != WvdSourceFile || remove)       /* Windows removes files itself */
        return WVD_EINVAL;
    /* One handle from the start to the end: whatever takes the name meanwhile is neither written nor removed. */
    r = source_create_file(&path, &src);
    if (r)
        return r;
    r = source_file_host(src, &host);   /* if that is a disk of ours, it stays until this is done */
    if (!r)
        r = wvd_create(src, a->Format, a->Size, a->SectorSize);
    if (r)
        source_delete_file(src);
    src->close(src);
    return r;
}

static int make_alone(WVD_CREATE *a, BOOLEAN remove)
{
    int r;

    KeWaitForSingleObject(&g.changing, Executive, KernelMode, FALSE, NULL);
    r = bus_going() ? WVD_EIO : make(a, remove);
    KeReleaseMutex(&g.changing, FALSE);
    return r;
}

static ULONG list(WVD_DISK_INFO *out, ULONG max, BOOLEAN *more)
{
    ULONG n = 0;

    *more = FALSE;
    ExAcquireFastMutex(&g.lock);
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink) {
        disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);
        WVD_DISK_INFO *i = &out[n];

        if (d->missing)
            continue;
        if (n == max) {
            *more = TRUE;
            break;
        }
        RtlZeroMemory(i, sizeof(*i));
        i->Id = d->id;
        i->SectorSize = d->info.sector_size;
        i->Size = d->info.size;
        i->Depth = d->info.depth;
        i->Flags = (d->info.writable ? 0 : WVD_DISK_READ_ONLY) | (d->info.dirty ? WVD_DISK_DIRTY : 0) |
                   (d->compacting ? WVD_DISK_COMPACTING : 0);
        RtlStringCbCopyA(i->Format, sizeof(i->Format), d->info.format);
        RtlCopyMemory(i->Path, d->path, sizeof(i->Path));
        i->FileSize = d->src->size;
        i->Discarded = d->discarded;
        n++;
    }
    ExReleaseFastMutex(&g.lock);
    return n;
}

NTSTATUS control_ioctl(PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG in = sp->Parameters.DeviceIoControl.InputBufferLength, out = sp->Parameters.DeviceIoControl.OutputBufferLength;
    void *buf = irp->AssociatedIrp.SystemBuffer;

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_WVD_ATTACH: {
        WVD_ATTACH_RESULT res = { 0 };

        if (in < sizeof(WVD_ATTACH) || out < sizeof(res) || ((WVD_ATTACH *)buf)->Version != WVD_IOCTL_VERSION)
            return wvd_complete(irp, STATUS_INVALID_PARAMETER, 0);
        res.Error = control_attach(buf, FALSE, &res.Id);
        *(WVD_ATTACH_RESULT *)buf = res;
        return wvd_complete(irp, STATUS_SUCCESS, sizeof(res));
    }
    case IOCTL_WVD_DETACH: {
        const WVD_DETACH *a = buf;

        /* No disk has the id 0, and an empty place of the late results does. */
        if (in < sizeof(*a) || !a->Id || (a->Flags & ~WVD_DETACH_PULL))
            return wvd_complete(irp, STATUS_INVALID_PARAMETER, 0);
        return wvd_complete(irp, disk_detach(a->Id, a->Flags & WVD_DETACH_PULL), 0);
    }
    case IOCTL_WVD_DETACH_OLD:
        if (in < sizeof(ULONG) || !*(ULONG *)buf)
            return wvd_complete(irp, STATUS_INVALID_PARAMETER, 0);
        return wvd_complete(irp, disk_detach(*(ULONG *)buf, FALSE), 0);
    case IOCTL_WVD_CREATE:
    case IOCTL_WVD_REMOVE: {
        int r;

        if (in < sizeof(WVD_CREATE) || out < sizeof(LONG))
            return wvd_complete(irp, STATUS_INVALID_PARAMETER, 0);
        r = make_alone(buf, sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_WVD_REMOVE);
        *(LONG *)buf = r;
        return wvd_complete(irp, STATUS_SUCCESS, sizeof(LONG));
    }
    case IOCTL_WVD_LIST: {
        BOOLEAN more;
        ULONG n = list(buf, out / sizeof(WVD_DISK_INFO), &more);

        return wvd_complete(irp, more ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS, n * sizeof(WVD_DISK_INFO));
    }
    default:
        return wvd_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}
