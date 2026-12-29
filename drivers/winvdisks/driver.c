/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Driver entry and the bus device. */
#include "drv.h"

DRIVER_INITIALIZE DriverEntry;
globals g;

NTSTATUS wvd_complete(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS bus_relations(PIRP irp)
{
    PDEVICE_RELATIONS old = (PDEVICE_RELATIONS)irp->IoStatus.Information, rel;
    ULONG n = 0, had = old ? old->Count : 0;

    /* The list may grow until it is locked again below; what comes late invalidates the relations anew. */
    ExAcquireFastMutex(&g.lock);
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink)
        n++;
    ExReleaseFastMutex(&g.lock);
    rel = ExAllocatePool2(POOL_FLAG_PAGED, FIELD_OFFSET(DEVICE_RELATIONS, Objects) +
                          ((SIZE_T)had + n + 1) * sizeof(PDEVICE_OBJECT), WVD_POOL);
    if (!rel)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (ULONG i = 0; i < had; i++)
        rel->Objects[rel->Count++] = old->Objects[i];
    ExAcquireFastMutex(&g.lock);
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks && n; e = e->Flink, n--) {
        disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

        if (d->missing) {
            d->omitted = TRUE;
            continue;
        }
        d->reported = TRUE;
        ObReferenceObject(d->self);
        rel->Objects[rel->Count++] = d->self;
    }
    ExReleaseFastMutex(&g.lock);
    if (old)
        ExFreePool(old);
    irp->IoStatus.Information = (ULONG_PTR)rel;
    return STATUS_SUCCESS;
}

static NTSTATUS bus_pnp(bus_dev *bus, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PDEVICE_OBJECT lower = bus->lower;
    NTSTATUS status;
    BOOLEAN busy;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = IoForwardIrpSynchronously(lower, irp) ? irp->IoStatus.Status : STATUS_UNSUCCESSFUL;
        if (NT_SUCCESS(status))
            status = control_create();
        if (NT_SUCCESS(status)) {       /* maybe after a stop */
            ExAcquireFastMutex(&g.lock);
            g.removing = FALSE;
            ExReleaseFastMutex(&g.lock);
        }
        return wvd_complete(irp, status, 0);
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if (sp->Parameters.QueryDeviceRelations.Type == BusRelations) {
            status = bus_relations(irp);
            if (!NT_SUCCESS(status))
                return wvd_complete(irp, status, irp->IoStatus.Information);
            irp->IoStatus.Status = status;
        }
        break;
    case IRP_MN_DEVICE_USAGE_NOTIFICATION:
        /* From disk_usage(). Whatever the kind, it is all the same to the bus; its power IRPs are as pageable as those below. */
        irp->IoStatus.Status = STATUS_SUCCESS;
        status = IoForwardIrpSynchronously(lower, irp) ? irp->IoStatus.Status : STATUS_UNSUCCESSFUL;
        bus->self->Flags = (bus->self->Flags & ~DO_POWER_PAGABLE) | (lower->Flags & DO_POWER_PAGABLE);
        return wvd_complete(irp, status, 0);
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
        ExAcquireFastMutex(&g.lock);
        busy = !IsListEmpty(&g.disks);
        g.removing = !busy;             /* an attach under way fails */
        ExReleaseFastMutex(&g.lock);
        if (busy)                       /* detach the disks first */
            return wvd_complete(irp, STATUS_DEVICE_BUSY, 0);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        ExAcquireFastMutex(&g.lock);
        g.removing = FALSE;
        ExReleaseFastMutex(&g.lock);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_SURPRISE_REMOVAL:
        /* Nobody asked whether there are disks. They go with the bus: their removal closes the images, as after a detach. */
        boot_end();
        ExAcquireFastMutex(&g.lock);
        g.removing = TRUE;
        for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink) {
            disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

            if (d->reported)            /* nobody asks for the relations any more */
                d->missing = d->omitted = TRUE;
        }
        ExReleaseFastMutex(&g.lock);
        disk_drop_unreported();
        /* fall through */
    case IRP_MN_STOP_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_REMOVE_DEVICE:
        control_delete();
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        status = IoCallDriver(lower, irp);
        IoDetachDevice(lower);
        ExAcquireFastMutex(&g.lock);
        g.bus = NULL;
        g.removing = FALSE;
        ExReleaseFastMutex(&g.lock);
        boot_stop();
        /* When the bus did not start, nobody asked before this either, and the boot disk may be there already. */
        disk_drop_unreported();
        IoDeleteDevice(bus->self);
        return status;
    default:
        break;
    }
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(lower, irp);
}

static NTSTATUS bus_dispatch(bus_dev *bus, PIRP irp)
{
    switch (IoGetCurrentIrpStackLocation(irp)->MajorFunction) {
    case IRP_MJ_PNP:
        return bus_pnp(bus, irp);
    case IRP_MJ_CREATE:
    case IRP_MJ_CLOSE:
    case IRP_MJ_CLEANUP:
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    default:                            /* power and the rest are for the root bus */
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(bus->lower, irp);
    }
}

static NTSTATUS dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    switch (*(dev_kind *)dev->DeviceExtension) {
    case KIND_BUS:
        return bus_dispatch(dev->DeviceExtension, irp);
    case KIND_DISK:
        return disk_dispatch(dev->DeviceExtension, irp);
    default:
        switch (IoGetCurrentIrpStackLocation(irp)->MajorFunction) {
        case IRP_MJ_CREATE:
        case IRP_MJ_CLOSE:
        case IRP_MJ_CLEANUP:
            return wvd_complete(irp, STATUS_SUCCESS, 0);
        case IRP_MJ_DEVICE_CONTROL:
            return control_ioctl(irp);
        default:
            return wvd_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        }
    }
}

static NTSTATUS add_device(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo;
    bus_dev *bus;
    NTSTATUS status;

    if (g.bus)                          /* one bus is enough */
        return STATUS_DEVICE_ALREADY_ATTACHED;
    status = IoCreateDevice(driver, sizeof(*bus), NULL, FILE_DEVICE_BUS_EXTENDER, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(status))
        return status;
    bus = fdo->DeviceExtension;
    bus->kind = KIND_BUS;
    bus->self = fdo;
    bus->pdo = pdo;
    bus->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!bus->lower) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    fdo->Flags |= bus->lower->Flags & DO_POWER_PAGABLE;
    g.bus = bus;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    boot_start();
    return STATUS_SUCCESS;
}

/* While there is one, wvdhide.sys may hide the disk of the decrypted userdata. Without it the disk is seen, and all works. */
static void make_reader(void)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVDHIDE_READER);
    OBJECT_ATTRIBUTES oa;
    NTSTATUS status;

    /* Permanent: ExCreateCallback closes its handle, and the name of a temporary object goes with the last one. */
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
    status = ExCreateCallback(&g.reader, &oa, TRUE, TRUE);
    if (!NT_SUCCESS(status)) {
        g.reader = NULL;
        WVDLOG("the disk with userdata stays visible: %#lx", status);
    } else {
        WVDLOG("can use hidden disks");
    }
}

/* The disks that wvdhide.sys hides for us: what is loaded after us may not know how to use them. */
static void give_back(void)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVDHIDE_DEVICE);
    ULONG version = WVDHIDE_VERSION;
    IO_STATUS_BLOCK iosb;
    PDEVICE_OBJECT dev;
    PFILE_OBJECT file;
    KEVENT event;
    PIRP irp;

    if (!NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &dev)))
        return;                         /* no wvdhide.sys */
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_WVDHIDE_RELEASE, dev, &version, sizeof(version), NULL, 0, FALSE, &event, &iosb);
    if (irp) {
        NTSTATUS status = IoCallDriver(dev, irp);

        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
        if (!NT_SUCCESS(status))
            WVDLOG("a hidden disk was not given back, a restart is needed: %#lx", status);
    }
    ObDereferenceObject(file);
}

static VOID unload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver);
    if (g.reader) {                     /* first: a disk that starts now is not hidden */
        ObMakeTemporaryObject(g.reader);
        ObDereferenceObject(g.reader);
    }
    give_back();
    if (g.service_key.Buffer)
        ExFreePoolWithTag(g.service_key.Buffer, WVD_POOL);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry_path)
{
    USHORT bytes = registry_path->Length + sizeof(WCHAR);

    g.service_key.Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, WVD_POOL);
    if (!g.service_key.Buffer)
        return STATUS_INSUFFICIENT_RESOURCES;
    g.service_key.MaximumLength = bytes;
    RtlCopyUnicodeString(&g.service_key, registry_path);
    g.service_key.Buffer[g.service_key.Length / sizeof(WCHAR)] = 0;
    g.driver = driver;
    ExInitializeFastMutex(&g.lock);
    KeInitializeMutex(&g.changing, 0);
    InitializeListHead(&g.disks);
    InitializeListHead(&g.partitions);
    make_reader();
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        driver->MajorFunction[i] = dispatch;
    driver->DriverExtension->AddDevice = add_device;
    driver->DriverUnload = unload;
    return STATUS_SUCCESS;
}
