/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * latereader.sys, only for full_boot_test.sh: reads files of the system volume while Windows shuts down, after the paged devices of
 * the PnP manager have been turned off. A driver host did that on a tablet (2026-12-29), and the shutdown hung: the disk with the image
 * was asleep already, as it did not know that Windows pages through it.
 *
 * It takes a PCI device that Windows has no driver for. When that is to go to sleep for a shutdown or a restart, it keeps the IRP,
 * waits, reads each file of its list past the cache, and only then lets the IRP go. If a read never ends, neither does the shutdown.
 * It tells what it does through the serial port of the "virt" machine of QEMU: nothing else gets out that late.
 */
#define _NO_CRT_STDIO_INLINE    /* _vsnprintf() is that of ntoskrnl.exe */
#include <ntifs.h>
#include <ntstrsafe.h>

#define UART_BASE 0x09000000    /* PL011 */
#define WAIT_SECONDS 8          /* the other devices of the same level get their power IRPs at the same time */
#define CHUNK (64u * 1024u)
#define MOST (8u * 1024u * 1024u)

typedef struct { PDEVICE_OBJECT self, lower; HANDLE files[4]; WORK_QUEUE_ITEM item; PIRP irp; } dev_ext;

static volatile ULONG *uart;

NTKERNELAPI NTSTATUS ObReferenceObjectByName(PUNICODE_STRING, ULONG, PACCESS_STATE, ACCESS_MASK, POBJECT_TYPE, KPROCESSOR_MODE, PVOID, PVOID *);
extern POBJECT_TYPE *IoDriverObjectType;

static void say(const char *fmt, ...)
{
    char line[256];
    size_t n = 0;
    va_list ap;

    if (!uart)
        return;
    (void)RtlStringCbPrintfA(line, sizeof(line), "\r\nlatereader %llu ms: ", KeQueryInterruptTime() / 10000);
    (void)RtlStringCbLengthA(line, sizeof(line), &n);
    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    for (const char *p = line; *p; p++) {
        for (ULONG i = 0; i < 100000 && (READ_REGISTER_ULONG(uart + 0x18 / 4) & 0x20); i++)
            YieldProcessor();           /* the FIFO is full */
        WRITE_REGISTER_ULONG(uart, (UCHAR)*p);
    }
}

static const WCHAR *const names[] = { L"\\SystemRoot\\explorer.exe", L"\\SystemRoot\\System32\\shell32.dll",
                                      L"\\SystemRoot\\System32\\mshtml.dll", L"\\SystemRoot\\System32\\twinui.dll" };

DRIVER_INITIALIZE DriverEntry;

static NTSTATUS pass(dev_ext *x, PIRP irp)
{
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(x->lower, irp);
}

static NTSTATUS sync_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Now: when the shutdown is that far, the object manager may not open files any more. */
static void open_files(dev_ext *x)
{
    for (ULONG i = 0; i < ARRAYSIZE(names); i++) {
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        UNICODE_STRING name;

        if (x->files[i])
            continue;
        RtlInitUnicodeString(&name, names[i]);
        InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (!NT_SUCCESS(ZwCreateFile(&x->files[i], FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL, 0,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                     FILE_NO_INTERMEDIATE_BUFFERING | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0)))
            x->files[i] = NULL;
    }
}

/* The stack of every disk, from the top: 0x2000 is DO_POWER_PAGABLE. */
static void show_disks(void)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Driver\\disk");
    PDEVICE_OBJECT list[16];
    PDRIVER_OBJECT disk;
    ULONG n = 0;

    if (!NT_SUCCESS(ObReferenceObjectByName(&name, OBJ_CASE_INSENSITIVE, NULL, 0, *IoDriverObjectType, KernelMode, NULL, (PVOID *)&disk)))
        return;
    if (!NT_SUCCESS(IoEnumerateDeviceObjectList(disk, list, sizeof(list), &n)))
        n = 0;
    ObDereferenceObject(disk);
    for (ULONG i = 0; i < n; i++) {
        PDEVICE_OBJECT dev = IoGetAttachedDeviceReference(list[i]);

        while (dev) {
            PDEVICE_OBJECT next = IoGetLowerDeviceObject(dev);

            say("disk %lu: %wZ flags %#lx", i, &dev->DriverObject->DriverName, dev->Flags);
            ObDereferenceObject(dev);
            dev = next;
        }
        ObDereferenceObject(list[i]);
    }
}

static WORKER_THREAD_ROUTINE late;
static VOID late(PVOID ctx)
{
    dev_ext *x = ctx;
    LARGE_INTEGER wait = { .QuadPart = -10000000LL * WAIT_SECONDS };
    UCHAR *buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, CHUNK, 'dRtL');
    ULONG total = 0;

    say("the shutdown is here");
    show_disks();
    (void)KeDelayExecutionThread(KernelMode, FALSE, &wait);
    for (ULONG i = 0; buf && i < ARRAYSIZE(names); i++) {
        LARGE_INTEGER at = { 0 };
        IO_STATUS_BLOCK iosb;
        NTSTATUS status;

        if (!x->files[i])
            continue;
        say("reading %ws", names[i]);
        do {
            iosb.Information = 0;
            status = ZwReadFile(x->files[i], NULL, NULL, NULL, &iosb, buf, CHUNK, &at, NULL);
            total += NT_SUCCESS(status) ? (ULONG)iosb.Information : 0;
            at.QuadPart += CHUNK;
        } while (NT_SUCCESS(status) && iosb.Information && at.QuadPart < MOST);
        say("%#lx after %llu", status, at.QuadPart);
    }
    say("%s: read %lu bytes, letting the shutdown go on", total ? "ok" : "FAIL", total);
    if (buf)
        ExFreePoolWithTag(buf, 'dRtL');
    IoCopyCurrentIrpStackLocationToNext(x->irp);
    (void)IoCallDriver(x->lower, x->irp);
}

static NTSTATUS power(PDEVICE_OBJECT dev, PIRP irp)
{
    dev_ext *x = dev->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    if (sp->MinorFunction == IRP_MN_SET_POWER && sp->Parameters.Power.Type == SystemPowerState &&
        sp->Parameters.Power.State.SystemState == PowerSystemShutdown) {
        IoMarkIrpPending(irp);
        x->irp = irp;
        ExInitializeWorkItem(&x->item, late, x);
        ExQueueWorkItem(&x->item, DelayedWorkQueue);
        return STATUS_PENDING;
    }
    return pass(x, irp);
}

static NTSTATUS pnp(PDEVICE_OBJECT dev, PIRP irp)
{
    dev_ext *x = dev->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status;
    KEVENT event;

    if (sp->MinorFunction == IRP_MN_START_DEVICE) {
        KeInitializeEvent(&event, NotificationEvent, FALSE);
        IoCopyCurrentIrpStackLocationToNext(irp);
        IoSetCompletionRoutine(irp, sync_done, &event, TRUE, TRUE, TRUE);
        if (IoCallDriver(x->lower, irp) == STATUS_PENDING)
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
        if (NT_SUCCESS(status)) {
            PHYSICAL_ADDRESS base = { .QuadPart = UART_BASE };

            if (!uart)
                uart = MmMapIoSpaceEx(base, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
            open_files(x);
            say("started");
        }
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return status;
    }
    if (sp->MinorFunction == IRP_MN_REMOVE_DEVICE) {
        PDEVICE_OBJECT lower = x->lower;

        for (ULONG i = 0; i < ARRAYSIZE(names); i++)
            if (x->files[i])
                ZwClose(x->files[i]);
        irp->IoStatus.Status = STATUS_SUCCESS;
        status = pass(x, irp);
        IoDetachDevice(lower);
        IoDeleteDevice(dev);
        return status;
    }
    if (sp->MinorFunction == IRP_MN_QUERY_REMOVE_DEVICE || sp->MinorFunction == IRP_MN_QUERY_STOP_DEVICE)
        irp->IoStatus.Status = STATUS_SUCCESS;
    return pass(x, irp);
}

static NTSTATUS other(PDEVICE_OBJECT dev, PIRP irp)
{
    return pass(dev->DeviceExtension, irp);
}

static NTSTATUS add_device(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT dev;
    dev_ext *x;
    NTSTATUS status = IoCreateDevice(driver, sizeof(*x), NULL, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &dev);

    if (!NT_SUCCESS(status))
        return status;
    x = dev->DeviceExtension;
    RtlZeroMemory(x, sizeof(*x));
    x->self = dev;
    x->lower = IoAttachDeviceToDeviceStack(dev, pdo);
    if (!x->lower) {
        IoDeleteDevice(dev);
        return STATUS_NO_SUCH_DEVICE;
    }
    dev->Flags |= DO_POWER_PAGABLE;     /* one of those that go to sleep first */
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID unload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    UNREFERENCED_PARAMETER(path);
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        driver->MajorFunction[i] = other;
    driver->MajorFunction[IRP_MJ_PNP] = pnp;
    driver->MajorFunction[IRP_MJ_POWER] = power;
    driver->DriverExtension->AddDevice = add_device;
    driver->DriverUnload = unload;
    return STATUS_SUCCESS;
}
