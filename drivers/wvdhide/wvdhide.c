/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * wvdhide.sys: the disk on which wvdufs.sys shows the decrypted userdata is for the images on it only. To Windows it would be a
 * disk without a file system that it knows, one click away from being formatted.
 *
 * The same for the physical LUNs, which wvdufs.sys names so that wvdhide.inf finds them only when they are to be hidden. Drivers
 * read their firmware from them, which lun.c has for those.
 *
 * A filter between disk.sys and partmgr.sys, put there for these disks only (wvdhide.inf, or the UpperFilters value of the
 * device). winvdisks.sys uses disk.sys below it. To all others the disk is empty and write protected, its disk interface is off,
 * and nobody may open it.
 *
 * Whatever is wrong, the disk starts, as without this filter: the system may be in an image on it.
 */
#include "hide.h"

#define FOUND_MOST 16                   /* disks that are switched at once: there are not more than half of that */

/* Why a disk is hidden or not: for the log, and for State\Disk or State\Lun%u in the service key (gone with the next start) */
typedef enum { WHY_HIDDEN, WHY_CONTROL, WHY_OTHER_DISK, WHY_NO_READER, WHY_OLD_READER, WHY_ROOM, WHY_SWITCH, WHY_RELEASED,
               WHY_OWED, WHY_TABLE, WHY_SIZE } why;

static WCHAR *const reasons[] = {
    L"hidden", L"visible: control device not ready", L"visible: not the one", L"visible: no reader yet",
    L"visible: old winvdisks", L"visible: no room", L"visible: interface stays on", L"visible: winvdisks unloaded",
    L"not given back: restart", L"visible: partitions not read", L"visible: size not known",
};

static FAST_MUTEX lock;
static LIST_ENTRY hidden;
static PDEVICE_OBJECT control_device;   /* these two are set in DriverEntry, before any disk */
static BOOLEAN control_ready;           /* the control device is there, and new disk interfaces are reported */
/*
 * Held while it is decided whether a disk is hidden and until that is done, while hidden ones are given back, and while they are
 * listed: none of these sees another half done. A mutex, as the interfaces are switched at PASSIVE_LEVEL.
 */
static KMUTEX deciding;
static UNICODE_STRING service;          /* our key, as DriverEntry got it; Buffer NULL: no memory */
static PVOID disk_interfaces;           /* the notification, never given back: there is no unload */

static const GUID disk_interface = { 0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };
/* GUID_DEVICE_INTERFACE_ARRIVAL of wdmguid.h */
static const GUID arrival = { 0xcb3a4004, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } };

extern POBJECT_TYPE *IoDeviceObjectType;    /* ntoskrnl.exe exports it, the headers do not have it */

DRIVER_INITIALIZE DriverEntry;

static NTSTATUS complete(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static void settle_later(void);

static void release(PVOID context)
{
    hide_dev *h = context;
    PDEVICE_OBJECT self = h->self, disk = h->lower;
    BOOLEAN last;

    ExAcquireFastMutex(&lock);
    last = --h->users == 0 && h->wanted;
    ExReleaseFastMutex(&lock);
    if (last)
        settle_later();                 /* it was asked for while somebody used the disk */
    ObDereferenceObject(disk);
    ObDereferenceObject(self);          /* h may be gone after this */
}

/* All that can be used now, at once, each to be released */
static void list_disks(WVDHIDE_LIST *out)
{
    RtlZeroMemory(out, sizeof(*out));
    ExAcquireFastMutex(&lock);
    for (PLIST_ENTRY e = hidden.Flink; e != &hidden; e = e->Flink) {
        hide_dev *h = CONTAINING_RECORD(e, hide_dev, link);

        if (!h->started || h->leaving || h->mode != HIDE_ALL || h->lun)
            continue;                   /* there are no images on a LUN */
        if (out->count < WVDHIDE_MOST) {
            WVDHIDE_DISK *d = &out->disks[out->count];

            ObReferenceObject(h->self);
            ObReferenceObject(h->lower);
            h->users++;
            d->disk = h->lower;
            d->context = h;
            d->release = release;
        }
        out->count++;
    }
    ExReleaseFastMutex(&lock);
}

/*
 * open: a file is being opened, which counts as a user from here on. That is one decision with whether the LUN runs and has not
 * been granted to stop or go: IRP_MN_QUERY_... looks at the users under the same lock.
 */
NTSTATUS lun_use(PDEVICE_OBJECT dev, PIRP irp, BOOLEAN open, hide_dev **h)
{
    lun_dev *l = dev->DeviceExtension;
    NTSTATUS status = STATUS_NO_SUCH_DEVICE;

    if (KeGetCurrentIrql() > APC_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;     /* the lock is not for that, and no reader of ours comes so */
    ExAcquireFastMutex(&lock);
    if (l->hide && l->hide->started && l->hide->mode == HIDE_ALL && !(open && l->hide->leaving))
        status = IoAcquireRemoveLock(&l->hide->remove, irp);
    if (NT_SUCCESS(status)) {
        *h = l->hide;
        l->hide->users += open;
    }
    ExReleaseFastMutex(&lock);
    return status;
}

void lun_closed(PDEVICE_OBJECT dev)
{
    lun_dev *l = dev->DeviceExtension;

    ExAcquireFastMutex(&lock);
    if (l->hide)
        l->hide->users--;
    ExReleaseFastMutex(&lock);
}

static NTSTATUS release_all(BOOLEAN asked);

static NTSTATUS control_dispatch(PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        return complete(irp, irp->RequestorMode == KernelMode ? STATUS_SUCCESS : STATUS_ACCESS_DENIED, 0);
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        return complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_DEVICE_CONTROL:
        if (irp->RequestorMode != KernelMode || (sp->Parameters.DeviceIoControl.IoControlCode != IOCTL_WVDHIDE_LIST &&
                                                 sp->Parameters.DeviceIoControl.IoControlCode != IOCTL_WVDHIDE_RELEASE))
            break;
        if (sp->Parameters.DeviceIoControl.InputBufferLength < sizeof(ULONG) ||
            *(ULONG *)irp->AssociatedIrp.SystemBuffer != WVDHIDE_VERSION)
            return complete(irp, STATUS_REVISION_MISMATCH, 0);
        if (sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_WVDHIDE_RELEASE) {
            return complete(irp, release_all(TRUE), 0);
        }
        if (sp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(WVDHIDE_LIST))
            return complete(irp, STATUS_REVISION_MISMATCH, 0);
        KeWaitForSingleObject(&deciding, Executive, KernelMode, FALSE, NULL);
        list_disks(irp->AssociatedIrp.SystemBuffer);
        KeReleaseMutex(&deciding, FALSE);
        return complete(irp, STATUS_SUCCESS, sizeof(WVDHIDE_LIST));
    default:
        break;
    }
    return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

/* The disk behind dev has this product, by what it says itself: the value that put us here may sit on another device. */
static BOOLEAN is_ours(PDEVICE_OBJECT dev, const char *product)
{
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
    const ULONG len = 1024;
    UCHAR *d = ExAllocatePool2(POOL_FLAG_NON_PAGED, len, POOL);
    STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)d;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    BOOLEAN yes = FALSE;
    KEVENT event;
    PIRP irp;

    if (!d)
        return FALSE;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_STORAGE_QUERY_PROPERTY, dev, &q, sizeof(q), d, len - 1, FALSE, &event, &iosb);
    if (irp) {
        status = IoCallDriver(dev, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
    }
    if (NT_SUCCESS(status))
        yes = desc->VendorIdOffset && desc->VendorIdOffset < len && desc->ProductIdOffset && desc->ProductIdOffset < len &&
              !strncmp((char *)d + desc->VendorIdOffset, "ClassFun", 8) &&
              !strncmp((char *)d + desc->ProductIdOffset, product, strlen(product));
    ExFreePoolWithTag(d, POOL);
    return yes;
}

static BOOLEAN has_reader(void)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVDHIDE_READER);
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT reader;

    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&reader, &oa, FALSE, FALSE)))
        return FALSE;
    ObDereferenceObject(reader);
    return TRUE;
}

/* A winvdisks.sys without the callback object, but with its bus started: an older one. */
static BOOLEAN bus_there(void)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\winvdisks");
    PFILE_OBJECT file;
    PDEVICE_OBJECT dev;

    if (!NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &file, &dev)))
        return FALSE;
    ObDereferenceObject(file);
    return TRUE;
}

/*
 * One line in the log and the value State\Disk, or State\Lun%u for a LUN, in a volatile key: there is often no kernel debugger.
 * h: NULL for the disk of the userdata
 */
static void report(const hide_dev *h, why w)
{
    UNICODE_STRING sub = RTL_CONSTANT_STRING(L"State"), value;
    WCHAR lun[] = L"Lun0", *text = L"Disk";
    OBJECT_ATTRIBUTES oa;
    HANDLE key, state;
    NTSTATUS status;

    if (h && h->lun) {
        lun[3] = (WCHAR)(L'0' + h->number);     /* below LUN_MOST */
        text = lun;
    } else if (w == WHY_TABLE) {
        text = L"Lun";                          /* it got no number */
    }
    RtlInitUnicodeString(&value, text);
    LOG("%ws: %ws", text, reasons[w]);
    if (!service.Buffer)
        return;
    InitializeObjectAttributes(&oa, &service, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_CREATE_SUB_KEY, &oa);
    if (NT_SUCCESS(status)) {
        InitializeObjectAttributes(&oa, &sub, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, key, NULL);
        status = ZwCreateKey(&state, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_VOLATILE, NULL);
        if (NT_SUCCESS(status)) {
            status = ZwSetValueKey(state, &value, 0, REG_SZ, reasons[w], (ULONG)((wcslen(reasons[w]) + 1) * sizeof(WCHAR)));
            ZwClose(state);
        }
        ZwClose(key);
    }
    if (!NT_SUCCESS(status))
        LOG("the reason is not in the registry: %#lx", status);
}

/*
 * The one place where it is decided whether a disk is hidden. It is, only if winvdisks.sys can then reach it through us: the
 * control device is there, a winvdisks.sys that asks it is loaded, and the list has room. In every other state, and when the
 * disk is not the one, it stays an ordinary disk that Windows sees and winvdisks.sys finds as any other. A LUN needs no reader,
 * but its partitions, for those who look below \Device\AuxUfsDisk%u.
 */
static why decide(hide_dev *h)
{
    ULONG others = 0;

    if (!control_ready)
        return WHY_CONTROL;
    if (h->lun || is_ours(h->lower, "UFS LUN")) {
        struct lun_table *table;
        NTSTATUS status = lun_read_table(h->lower, &table);

        if (NT_SUCCESS(status) && h->lun) {
            /* Started again: the device has the table of the first start, which files that are still open refer to. */
            status = lun_same_table(h->table, table) ? STATUS_SUCCESS : STATUS_MEDIA_CHANGED;
            ExFreePoolWithTag(table, POOL);
        } else if (NT_SUCCESS(status)) {
            h->table = table;
            status = lun_create(h);
            if (!NT_SUCCESS(status)) {
                ExFreePoolWithTag(h->table, POOL);
                h->table = NULL;
            }
        }
        if (NT_SUCCESS(status))
            return WHY_HIDDEN;
        LOG("a LUN stays an ordinary disk: %#lx", status);
        return WHY_TABLE;
    }
    if (!is_ours(h->lower, "Android userdata"))
        return WHY_OTHER_DISK;
    if (!has_reader())
        return bus_there() ? WHY_OLD_READER : WHY_NO_READER;
    ExAcquireFastMutex(&lock);
    for (PLIST_ENTRY e = hidden.Flink; e != &hidden; e = e->Flink) {
        hide_dev *o = CONTAINING_RECORD(e, hide_dev, link);

        others += o != h && o->mode != HIDE_NOTHING && !o->lun;
    }
    ExReleaseFastMutex(&lock);
    return others < WVDHIDE_MOST ? WHY_HIDDEN : WHY_ROOM;
}

/* disk.sys has turned it on when it was started; we turn it off, and on again when the disk is let go. */
static NTSTATUS set_interface(hide_dev *h, BOOLEAN on)
{
    PWSTR links;
    NTSTATUS status = IoGetDeviceInterfaces(&disk_interface, h->pdo, on ? DEVICE_INTERFACE_INCLUDE_NONACTIVE : 0, &links);
    NTSTATUS result = STATUS_SUCCESS;

    if (!NT_SUCCESS(status)) {
        LOG("the interfaces of the disk are not known: %#lx", status);
        return status;
    }
    if (!on)
        h->off = TRUE;                  /* already with the first one that turns off */
    for (PWSTR l = links; *l; l += wcslen(l) + 1) {
        UNICODE_STRING name;

        RtlInitUnicodeString(&name, l);
        status = IoSetDeviceInterfaceState(&name, on);
        if (!NT_SUCCESS(status)) {
            LOG("the disk interface does not turn %s: %#lx", on ? "on" : "off", status);
            result = status;
        }
    }
    ExFreePool(links);
    if (on && NT_SUCCESS(result))
        h->off = FALSE;
    return result;
}

/*
 * partmgr.sys, above us, answers IRP_MJ_CREATE itself, so an open of the disk does not come here. What stops it is the check of
 * the object manager: a list of rights in which nobody has any. Kernel mode is not checked, unless it asks for that. The one
 * entry is for the owner, who may change the list otherwise.
 */
static NTSTATUS set_access(hide_dev *h, BOOLEAN on)
{
    SID_IDENTIFIER_AUTHORITY creator = SECURITY_CREATOR_SID_AUTHORITY;
    UCHAR sid_buffer[SECURITY_MAX_SID_SIZE], acl_buffer[128];
    SECURITY_DESCRIPTOR none;
    PACL acl = (PACL)acl_buffer;
    PSID owner = sid_buffer;
    HANDLE disk;
    NTSTATUS status;

    if (on == (h->access == NULL))
        return STATUS_SUCCESS;
    status = ObOpenObjectByPointer(h->lower, OBJ_KERNEL_HANDLE, NULL, READ_CONTROL | WRITE_DAC, *IoDeviceObjectType, KernelMode,
                                   &disk);
    if (!NT_SUCCESS(status)) {
        LOG("the rights on the disk are not known: %#lx", status);
        return status;
    }
    if (on) {
        status = ZwSetSecurityObject(disk, DACL_SECURITY_INFORMATION, h->access);
        if (NT_SUCCESS(status)) {
            ExFreePoolWithTag(h->access, POOL);
            h->access = NULL;
        }
    } else {
        PSECURITY_DESCRIPTOR before = NULL;
        ULONG len = 0;

        status = ZwQuerySecurityObject(disk, DACL_SECURITY_INFORMATION, NULL, 0, &len);
        if (status == STATUS_BUFFER_TOO_SMALL) {
            before = ExAllocatePool2(POOL_FLAG_PAGED, len, POOL);
            status = before ? ZwQuerySecurityObject(disk, DACL_SECURITY_INFORMATION, before, len, &len)
                            : STATUS_INSUFFICIENT_RESOURCES;
        }
        if (NT_SUCCESS(status))
            status = before ? RtlInitializeSid(owner, &creator, 1) : STATUS_UNSUCCESSFUL;
        if (NT_SUCCESS(status)) {
            *RtlSubAuthoritySid(owner, 0) = SECURITY_CREATOR_OWNER_RIGHTS_RID;
            status = RtlCreateAcl(acl, sizeof(acl_buffer), ACL_REVISION);
        }
        if (NT_SUCCESS(status))
            status = RtlAddAccessAllowedAce(acl, ACL_REVISION, READ_CONTROL, owner);
        if (NT_SUCCESS(status))
            status = RtlCreateSecurityDescriptor(&none, SECURITY_DESCRIPTOR_REVISION);
        if (NT_SUCCESS(status))
            status = RtlSetDaclSecurityDescriptor(&none, TRUE, acl, FALSE);
        if (NT_SUCCESS(status))
            status = ZwSetSecurityObject(disk, DACL_SECURITY_INFORMATION, &none);
        if (NT_SUCCESS(status))
            h->access = before;
        else if (before)
            ExFreePoolWithTag(before, POOL);
    }
    ZwClose(disk);
    if (!NT_SUCCESS(status))
        LOG("the rights on the disk do not change: %#lx", status);
    return status;
}

/* The disk is an ordinary one again. What fails stays owed (access, off), for the next try. */
static NTSTATUS give_back(hide_dev *h)
{
    NTSTATUS access = set_access(h, TRUE);
    NTSTATUS interface_on = h->off ? set_interface(h, TRUE) : STATUS_SUCCESS;

    return NT_SUCCESS(access) ? interface_on : access;
}

static void set_mode(hide_dev *h, hide_mode mode)
{
    ExAcquireFastMutex(&lock);
    h->mode = mode;
    ExReleaseFastMutex(&lock);
}

/* IRP_MN_START_DEVICE has succeeded below. */
static void start_disk(hide_dev *h)
{
    hide_mode mode;
    why w;

    KeWaitForSingleObject(&deciding, Executive, KernelMode, FALSE, NULL);
    w = decide(h);
    if (w == WHY_HIDDEN && !NT_SUCCESS(disk_size(h->lower, &h->sector, &h->size)))
        w = WHY_SIZE;
    mode = w == WHY_HIDDEN ? HIDE_ALL : HIDE_NOTHING;
    h->wanted = FALSE;                  /* decided anew */
    h->read = FALSE;
    set_mode(h, mode);                  /* it is kept from those above us from here on, but nobody uses it before it is started */
    if (mode != HIDE_NOTHING && (!NT_SUCCESS(set_access(h, FALSE)) || !NT_SUCCESS(set_interface(h, FALSE)))) {
        w = WHY_SWITCH;                 /* half hidden is not hidden: all of it as before */
        set_mode(h, HIDE_NOTHING);
        mode = HIDE_NOTHING;
    }
    /* Also a disk that was hidden when it was stopped, when the reader has gone since: release_all() leaves that one out. */
    if (mode == HIDE_NOTHING && !NT_SUCCESS(give_back(h)))
        w = WHY_OWED;
    ExAcquireFastMutex(&lock);
    h->started = TRUE;
    h->leaving = FALSE;
    ExReleaseFastMutex(&lock);
    KeReleaseMutex(&deciding, FALSE);
    report(h, w);
}

/*
 * Of the disks that run and are not about to go: those that stay hidden, or with owed those that are to be given back, or lack
 * something of it, and that nobody uses. Each with its remove lock. Under deciding: until that is let go, none of them stops,
 * goes, or gets a new user.
 */
static ULONG usable(hide_dev *found[FOUND_MOST], BOOLEAN owed)
{
    ULONG n = 0;

    ExAcquireFastMutex(&lock);
    for (PLIST_ENTRY e = hidden.Flink; e != &hidden && n < FOUND_MOST; e = e->Flink) {
        hide_dev *h = CONTAINING_RECORD(e, hide_dev, link);
        BOOLEAN it = owed ? !h->users && (h->wanted || (h->mode == HIDE_NOTHING && (h->access || h->off)))
                          : h->mode != HIDE_NOTHING && !h->wanted;

        if (it && h->started && !h->leaving && NT_SUCCESS(IoAcquireRemoveLock(&h->remove, h)))
            found[n++] = h;
    }
    ExReleaseFastMutex(&lock);
    return n;
}

/* partmgr.sys, above us, has found an empty disk: it is to look again. */
static void look_again(PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT top = IoGetAttachedDeviceReference(pdo);
    IO_STATUS_BLOCK iosb;
    KEVENT event;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    PIRP irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_DISK_UPDATE_PROPERTIES, top, NULL, 0, NULL, 0, FALSE, &event, &iosb);
    if (irp) {
        status = IoCallDriver(top, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
    }
    if (!NT_SUCCESS(status))
        LOG("the partitions of the disk are not read again: %#lx", status);
    ObDereferenceObject(top);
}

/*
 * No winvdisks.sys that uses hidden disks is loaded any more. partmgr.sys is asked to look again only after the lock is let go:
 * what it does then is its own, and no disk is decided by it. The remove lock is kept until then, and with it the whole stack:
 * the drivers above us are not through with a removal before we are.
 *
 * asked: winvdisks.sys itself says that it goes. Nothing else makes a hidden disk an ordinary one: that no reader is found may
 * have other reasons. Without it, only what was asked for before is done, if it can be now. What was not given back stays owed,
 * and is tried again with the next call. The first error is returned, and STATUS_DEVICE_BUSY for a disk in use or about to go.
 */
static NTSTATUS release_all(BOOLEAN asked)
{
    hide_dev *found[FOUND_MOST];
    NTSTATUS result = STATUS_SUCCESS;
    BOOLEAN left = FALSE;
    ULONG n;

    KeWaitForSingleObject(&deciding, Executive, KernelMode, FALSE, NULL);
    if (asked) {
        ExAcquireFastMutex(&lock);
        for (PLIST_ENTRY e = hidden.Flink; e != &hidden; e = e->Flink) {
            hide_dev *h = CONTAINING_RECORD(e, hide_dev, link);

            h->wanted = h->wanted || (h->started && h->mode != HIDE_NOTHING && !h->lun);
        }
        ExReleaseFastMutex(&lock);
    }
    n = usable(found, TRUE);
    for (ULONG i = 0; i < n; i++) {
        NTSTATUS status;

        set_mode(found[i], HIDE_NOTHING);
        found[i]->wanted = FALSE;
        status = give_back(found[i]);
        if (NT_SUCCESS(result))
            result = status;
    }
    ExAcquireFastMutex(&lock);
    for (PLIST_ENTRY e = hidden.Flink; e != &hidden; e = e->Flink) {
        hide_dev *h = CONTAINING_RECORD(e, hide_dev, link);

        /* A disk that is stopped, or about to be, gets the rest when it is started or stays. */
        left = left || h->wanted || (h->mode == HIDE_NOTHING && (h->access || h->off));
    }
    ExReleaseFastMutex(&lock);
    if (left && NT_SUCCESS(result))
        result = STATUS_DEVICE_BUSY;
    KeReleaseMutex(&deciding, FALSE);
    if (n || (asked && left))
        report(NULL, NT_SUCCESS(result) ? WHY_RELEASED : WHY_OWED);
    for (ULONG i = 0; i < n; i++) {
        look_again(found[i]->pdo);
        IoReleaseRemoveLock(&found[i]->remove, found[i]);
    }
    return result;
}

/*
 * partmgr.sys turns the interface on when it has been started, which is after start_disk(). So it is turned off again whenever
 * one appears. And a disk that was about to go when winvdisks.sys was unloaded, but stayed, is given back.
 */
static void settle(PDEVICE_OBJECT dev, PVOID context)
{
    hide_dev *found[FOUND_MOST];
    ULONG n;

    UNREFERENCED_PARAMETER(dev);
    KeWaitForSingleObject(&deciding, Executive, KernelMode, FALSE, NULL);
    n = usable(found, FALSE);
    for (ULONG i = 0; i < n; i++) {
        (void)set_interface(found[i], FALSE);
        IoReleaseRemoveLock(&found[i]->remove, found[i]);
    }
    KeReleaseMutex(&deciding, FALSE);
    (void)release_all(FALSE);
    IoFreeWorkItem(context);
}

/* Not at once: neither the callback for interfaces nor a PnP request is a place for it. */
static void settle_later(void)
{
    PIO_WORKITEM item = control_device ? IoAllocateWorkItem(control_device) : NULL;

    if (item)
        IoQueueWorkItem(item, settle, DelayedWorkQueue, item);
    else
        LOG("no memory to look after the disk interface");
}

static NTSTATUS interface_changed(PVOID notification, PVOID context)
{
    DEVICE_INTERFACE_CHANGE_NOTIFICATION *n = notification;

    UNREFERENCED_PARAMETER(context);
    if (RtlEqualMemory(&n->Event, &arrival, sizeof(arrival)))
        settle_later();
    return STATUS_SUCCESS;
}

static void set_stopped(hide_dev *h)
{
    KeWaitForSingleObject(&deciding, Executive, KernelMode, FALSE, NULL);
    ExAcquireFastMutex(&lock);
    h->started = FALSE;
    ExReleaseFastMutex(&lock);
    KeReleaseMutex(&deciding, FALSE);
}

static NTSTATUS pass(hide_dev *h, PIRP irp)
{
    NTSTATUS status;

    IoSkipCurrentIrpStackLocation(irp);
    status = IoCallDriver(h->lower, irp);
    IoReleaseRemoveLock(&h->remove, irp);
    return status;
}

static NTSTATUS answer(hide_dev *h, PIRP irp, NTSTATUS status)
{
    status = complete(irp, status, irp->IoStatus.Information);
    IoReleaseRemoveLock(&h->remove, irp);
    return status;
}

static NTSTATUS refuse(hide_dev *h, PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Information = 0;
    return answer(h, irp, status);
}

static NTSTATUS forward(hide_dev *h, PIRP irp)
{
    return IoForwardIrpSynchronously(h->lower, irp) ? irp->IoStatus.Status : STATUS_UNSUCCESSFUL;
}

static NTSTATUS hide_pnp(hide_dev *h, PIRP irp)
{
    NTSTATUS status;
    BOOLEAN used;

    switch (IoGetCurrentIrpStackLocation(irp)->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = forward(h, irp);
        if (NT_SUCCESS(status))
            start_disk(h);
        return answer(h, irp, status);
    case IRP_MN_DEVICE_USAGE_NOTIFICATION:
        /* A paging path below: the power IRPs of the whole stack then must not be paged. */
        status = forward(h, irp);
        h->self->Flags = (h->self->Flags & ~DO_POWER_PAGABLE) | (h->lower->Flags & DO_POWER_PAGABLE);
        return answer(h, irp, status);
    /*
     * All of these wait until nobody switches the disk any more, and from then on settle() and release_all() leave it out. What
     * they do with it under that lock never waits for a PnP operation.
     */
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
        KeWaitForSingleObject(&deciding, Executive, KernelMode, FALSE, NULL);
        ExAcquireFastMutex(&lock);
        used = h->users != 0;
        if (!used)
            h->leaving = TRUE;
        ExReleaseFastMutex(&lock);
        KeReleaseMutex(&deciding, FALSE);
        if (used)
            return refuse(h, irp, STATUS_DEVICE_BUSY);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        status = forward(h, irp);
        ExAcquireFastMutex(&lock);
        h->leaving = FALSE;
        ExReleaseFastMutex(&lock);
        settle_later();                 /* what it was left out of meanwhile */
        return answer(h, irp, status);
    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        set_stopped(h);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_REMOVE_DEVICE:
        set_stopped(h);
        ExAcquireFastMutex(&lock);
        RemoveEntryList(&h->link);
        if (h->lun)
            ((lun_dev *)h->lun->DeviceExtension)->hide = NULL;  /* what is open there fails from now on */
        ExReleaseFastMutex(&lock);
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        status = IoCallDriver(h->lower, irp);
        IoReleaseRemoveLockAndWait(&h->remove, irp);
        if (h->access)
            ExFreePoolWithTag(h->access, POOL);     /* the disk that had it is gone, too */
        if (h->lun) {
            IoDeleteDevice(h->lun);     /* stays in memory while files are open */
            ExFreePoolWithTag(h->table, POOL);
        }
        IoDetachDevice(h->lower);
        IoDeleteDevice(h->self);        /* stays in memory while releases are owed */
        return status;
    default:
        break;
    }
    return pass(h, irp);
}

/*
 * To the drivers above us a hidden disk is one with nothing on it that is write protected: all zeros. It was a reader without a
 * medium first, but on a machine whose processor is from Qualcomm partmgr.sys fails IRP_MN_START_DEVICE of a fixed disk whose
 * partition table it cannot read, and the disk is removed.
 */
static NTSTATUS read_nothing(hide_dev *h, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    const LONGLONG at = sp->Parameters.Read.ByteOffset.QuadPart;
    ULONG len = sp->Parameters.Read.Length, left;

    if (at < 0 || (at & (h->sector - 1)) || (len & (h->sector - 1)) || (len && !irp->MdlAddress))
        return refuse(h, irp, STATUS_INVALID_PARAMETER);
    if (!len)
        return refuse(h, irp, STATUS_SUCCESS);
    if ((ULONGLONG)at >= h->size)
        return refuse(h, irp, STATUS_INVALID_PARAMETER);
    len = (ULONG)min(len, h->size - (ULONGLONG)at);
    left = len;
    for (PMDL mdl = irp->MdlAddress; left; mdl = mdl->Next) {
        ULONG part;
        void *buf;

        if (!mdl)
            return refuse(h, irp, STATUS_INVALID_PARAMETER);    /* less memory than was asked for */
        part = min(left, MmGetMdlByteCount(mdl));
        buf = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
        if (!buf)
            return refuse(h, irp, STATUS_INSUFFICIENT_RESOURCES);
        RtlZeroMemory(buf, part);
        left -= part;
    }
    if (at == 0 && len)
        h->read = TRUE;
    irp->IoStatus.Information = len;
    return answer(h, irp, STATUS_SUCCESS);
}

/* What is asked about the device and its size, not about what is on it: disk.sys answers. */
static BOOLEAN about_device(ULONG code)
{
    switch (code) {
    case IOCTL_STORAGE_QUERY_PROPERTY:
    case IOCTL_STORAGE_GET_DEVICE_NUMBER:
    case IOCTL_STORAGE_GET_DEVICE_NUMBER_EX:
    case IOCTL_STORAGE_GET_HOTPLUG_INFO:
    case IOCTL_SCSI_GET_ADDRESS:
    case IOCTL_STORAGE_GET_MEDIA_TYPES_EX:
    case IOCTL_STORAGE_CHECK_VERIFY:
    case IOCTL_STORAGE_CHECK_VERIFY2:
    case IOCTL_DISK_CHECK_VERIFY:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
    case IOCTL_DISK_GET_MEDIA_TYPES:
    case IOCTL_DISK_GET_LENGTH_INFO:
    case IOCTL_DISK_GET_CACHE_INFORMATION:
    case IOCTL_DISK_UPDATE_DRIVE_SIZE:
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * partmgr.sys gives every disk to spaceport.sys, whatever its interface is. That takes only a disk that tells what device it is
 * (StorageDeviceProperty), and then offers it for a storage pool. partmgr.sys has to know that, too, or the disk does not start,
 * but it asks before it reads the partition table, and gives the disk away after that. So this is told until the first sector has
 * been read since IRP_MN_START_DEVICE, and not any more then.
 */
static BOOLEAN still_told(const hide_dev *h, const IRP *irp, const IO_STACK_LOCATION *sp)
{
    const STORAGE_PROPERTY_QUERY *query = irp->AssociatedIrp.SystemBuffer;

    return !h->read || sp->Parameters.DeviceIoControl.IoControlCode != IOCTL_STORAGE_QUERY_PROPERTY || !query ||
           sp->Parameters.DeviceIoControl.InputBufferLength < (ULONG)FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters) ||
           query->PropertyId != StorageDeviceProperty;
}

static NTSTATUS dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    hide_dev *h = dev->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status;

    if (h->kind == DEV_CONTROL)
        return control_dispatch(irp);
    if (h->kind == DEV_LUN)
        return lun_dispatch(dev, irp);
    status = IoAcquireRemoveLock(&h->remove, irp);
    if (!NT_SUCCESS(status))
        return complete(irp, status, 0);
    if (sp->MajorFunction == IRP_MJ_PNP)
        return hide_pnp(h, irp);
    if (h->mode == HIDE_NOTHING)
        return pass(h, irp);
    switch (sp->MajorFunction) {
    case IRP_MJ_POWER:
    case IRP_MJ_SYSTEM_CONTROL:
    case IRP_MJ_SHUTDOWN:
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        return pass(h, irp);
    case IRP_MJ_CREATE:
        return irp->RequestorMode == UserMode ? refuse(h, irp, STATUS_ACCESS_DENIED) : pass(h, irp);
    default:
        break;
    }
    if (irp->RequestorMode != KernelMode)
        return refuse(h, irp, STATUS_ACCESS_DENIED);
    switch (sp->MajorFunction) {
    case IRP_MJ_READ:
        return read_nothing(h, irp);
    case IRP_MJ_WRITE:
        return refuse(h, irp, STATUS_MEDIA_WRITE_PROTECTED);
    case IRP_MJ_FLUSH_BUFFERS:
        return refuse(h, irp, STATUS_SUCCESS);  /* nothing was written */
    case IRP_MJ_DEVICE_CONTROL:
        if (sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_DISK_GET_DRIVE_GEOMETRY_EX &&
            sp->Parameters.DeviceIoControl.OutputBufferLength > (ULONG)FIELD_OFFSET(DISK_GEOMETRY_EX, Data))
            sp->Parameters.DeviceIoControl.OutputBufferLength = FIELD_OFFSET(DISK_GEOMETRY_EX, Data);   /* no table, no signature */
        if (about_device(sp->Parameters.DeviceIoControl.IoControlCode) && still_told(h, irp, sp))
            return pass(h, irp);
        if (sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_DISK_IS_WRITABLE)
            return refuse(h, irp, STATUS_MEDIA_WRITE_PROTECTED);
        break;
    default:
        break;
    }
    return refuse(h, irp, STATUS_INVALID_DEVICE_REQUEST);
}

/* Never fails: without us the disk works, and a device whose filter refuses it does not start at all. */
static NTSTATUS add_device(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT dev;
    hide_dev *h;
    BOOLEAN there = FALSE;
    NTSTATUS status;

    /* The value of the device and the INF may both name us. */
    ExAcquireFastMutex(&lock);
    for (PLIST_ENTRY e = hidden.Flink; e != &hidden; e = e->Flink)
        there = there || CONTAINING_RECORD(e, hide_dev, link)->pdo == pdo;
    ExReleaseFastMutex(&lock);
    if (there)
        return STATUS_SUCCESS;
    status = IoCreateDevice(driver, sizeof(*h), NULL, FILE_DEVICE_DISK, FILE_DEVICE_SECURE_OPEN, FALSE, &dev);
    if (!NT_SUCCESS(status)) {
        LOG("the disk is not hidden: %#lx", status);
        return STATUS_SUCCESS;
    }
    h = dev->DeviceExtension;
    RtlZeroMemory(h, sizeof(*h));
    h->self = dev;
    h->pdo = pdo;
    IoInitializeRemoveLock(&h->remove, POOL, 0, 0);
    h->lower = IoAttachDeviceToDeviceStack(dev, pdo);
    if (!h->lower) {
        IoDeleteDevice(dev);
        return STATUS_SUCCESS;
    }
    dev->DeviceType = h->lower->DeviceType;
    dev->Characteristics = h->lower->Characteristics;
    dev->AlignmentRequirement = h->lower->AlignmentRequirement;
    dev->Flags |= h->lower->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE | DO_POWER_INRUSH);
    ExAcquireFastMutex(&lock);
    InsertTailList(&hidden, &h->link);
    ExReleaseFastMutex(&lock);
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry_path)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVDHIDE_DEVICE);
    PDEVICE_OBJECT dev;
    NTSTATUS status;

    service.Buffer = ExAllocatePool2(POOL_FLAG_PAGED, registry_path->Length, POOL);
    if (service.Buffer) {
        service.MaximumLength = registry_path->Length;
        RtlCopyUnicodeString(&service, registry_path);
    }
    ExInitializeFastMutex(&lock);
    KeInitializeMutex(&deciding, 0);
    InitializeListHead(&hidden);
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        driver->MajorFunction[i] = dispatch;
    driver->DriverExtension->AddDevice = add_device;
    /* No unload: disks may be hidden, and releases owed, at any time. */
    status = IoCreateDevice(driver, sizeof(control_dev), &name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &dev);
    if (NT_SUCCESS(status)) {
        ((control_dev *)dev->DeviceExtension)->kind = DEV_CONTROL;
        dev->Flags |= DO_BUFFERED_IO;
        dev->Flags &= ~DO_DEVICE_INITIALIZING;
        control_device = dev;
        status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, 0, (PVOID)&disk_interface, driver,
                                                interface_changed, NULL, &disk_interfaces);
        control_ready = NT_SUCCESS(status);
        if (!control_ready)
            LOG("disk interfaces are not reported: %#lx", status);
    } else {
        LOG("no control device: %#lx", status);
    }
    return STATUS_SUCCESS;
}
