/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * lunprobe.sys: reads the hidden LUNs as QcSOCPartition does, in the VM test (lun_vm_test.sh). "sc start lunprobe" runs it once: it
 * writes \SystemRoot\lunprobe.txt and does not stay loaded, so the start always fails, with error 31. Not for a tablet.
 *
 * One line for each thing, for the host to compare: "lun N parts P sector S size B pdo YES", "part N I start length crc NAME", with
 * the CRC-32 of the first MiB or of all that there is, and for what has to be refused "refused N WHAT status".
 */
#include <ntifs.h>
#include <ntdddisk.h>
#include <stdarg.h>

#define POOL 'pnuL'
#define CHUNK (1u << 20)
#define LAYOUT_ROOM (sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 256 * sizeof(PARTITION_INFORMATION_EX))

/* ntoskrnl.exe has these; the headers of this build do not, or have them for a C library that a driver does not have. */
NTSYSAPI ULONG NTAPI RtlComputeCrc32(ULONG crc, const void *data, ULONG len);
int __cdecl _vsnprintf(char *buf, size_t room, const char *format, va_list args);

DRIVER_INITIALIZE DriverEntry;

static HANDLE out;

static void say(const char *format, ...)
{
    char line[256];
    IO_STATUS_BLOCK iosb;
    va_list args;
    int len;

    va_start(args, format);
    len = _vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (len > 0)                        /* else it is too long, and the host misses it */
        (void)ZwWriteFile(out, NULL, NULL, NULL, &iosb, line, (ULONG)len, NULL, NULL);
}

static NTSTATUS open(ULONG lun, ULONG part, ACCESS_MASK access, HANDLE *h)
{
    WCHAR text[64];
    UNICODE_STRING name = { 0, sizeof(text), text }, number;
    WCHAR digits[12];
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;

    RtlInitEmptyUnicodeString(&number, digits, sizeof(digits));
    (void)RtlAppendUnicodeToString(&name, L"\\Device\\AuxUfsDisk");
    (void)RtlIntegerToUnicodeString(lun, 10, &number);
    (void)RtlAppendUnicodeStringToString(&name, &number);
    (void)RtlAppendUnicodeToString(&name, L"\\Partition");
    (void)RtlIntegerToUnicodeString(part, 10, &number);
    (void)RtlAppendUnicodeStringToString(&name, &number);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    return ZwCreateFile(h, access | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
}

/* What WdfIoTargetWdmGetTargetPhysicalDevice asks */
static BOOLEAN has_pdo(HANDLE h)
{
    PFILE_OBJECT file;
    PDEVICE_OBJECT dev;
    IO_STATUS_BLOCK iosb = { 0 };
    KEVENT event;
    NTSTATUS status;
    BOOLEAN yes = FALSE;
    PIRP irp;

    if (!NT_SUCCESS(ObReferenceObjectByHandle(h, 0, *IoFileObjectType, KernelMode, (PVOID *)&file, NULL)))
        return FALSE;
    dev = IoGetRelatedDeviceObject(file);
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, dev, NULL, 0, NULL, &event, &iosb);
    if (irp) {
        PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);

        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        sp->MinorFunction = IRP_MN_QUERY_DEVICE_RELATIONS;
        sp->Parameters.QueryDeviceRelations.Type = TargetDeviceRelation;
        sp->FileObject = file;
        status = IoCallDriver(dev, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
        if (NT_SUCCESS(status) && iosb.Information) {
            DEVICE_RELATIONS *r = (DEVICE_RELATIONS *)iosb.Information;

            yes = r->Count == 1 && r->Objects[0];
            for (ULONG i = 0; i < r->Count; i++)
                ObDereferenceObject(r->Objects[i]);
            ExFreePool(r);
        }
    }
    ObDereferenceObject(file);
    return yes;
}

static void read_part(ULONG lun, const PARTITION_INFORMATION_EX *p, ULONG sector, UCHAR *buf)
{
    IO_STATUS_BLOCK iosb = { 0 };
    LARGE_INTEGER at = { 0 };
    WCHAR name[37] = { 0 };
    HANDLE h;
    NTSTATUS status = open(lun, p->PartitionNumber, GENERIC_READ, &h);
    ULONG crc;

    if (!NT_SUCCESS(status)) {
        say("failed %u open %u %08lx\r\n", lun, p->PartitionNumber, status);
        return;
    }
    status = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, CHUNK, &at, NULL);
    crc = NT_SUCCESS(status) ? RtlComputeCrc32(0, buf, (ULONG)iosb.Information) : 0;
    RtlCopyMemory(name, p->Gpt.Name, sizeof(p->Gpt.Name));
    if (NT_SUCCESS(status))
        say("part %u %u %I64u %I64u %08lx %ws\r\n", lun, p->PartitionNumber, p->StartingOffset.QuadPart,
            p->PartitionLength.QuadPart, crc, name);
    else
        say("failed %u read %u %08lx\r\n", lun, p->PartitionNumber, status);
    /* A read over the end gets what is left, and one after it nothing: not the next partition. */
    at.QuadPart = p->PartitionLength.QuadPart - sector;
    status = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, 2 * sector, &at, NULL);
    if (!NT_SUCCESS(status) || iosb.Information != sector)
        say("failed %u end %u %08lx\r\n", lun, p->PartitionNumber, status);
    at.QuadPart = p->PartitionLength.QuadPart;
    status = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, sector, &at, NULL);
    if (status != STATUS_END_OF_FILE)
        say("failed %u over %u %08lx\r\n", lun, p->PartitionNumber, status);
    ZwClose(h);
}

static BOOLEAN probe(ULONG lun, DRIVE_LAYOUT_INFORMATION_EX *layout, UCHAR *buf)
{
    IO_STATUS_BLOCK iosb = { 0 };
    LARGE_INTEGER at = { 0 };
    DISK_GEOMETRY g = { 0 };
    GET_LENGTH_INFORMATION size = { 0 };
    HANDLE h, other;
    NTSTATUS status = open(lun, 0, GENERIC_READ | GENERIC_WRITE, &h);   /* as QcSOCPartition opens it */

    if (!NT_SUCCESS(status)) {
        if (status != STATUS_OBJECT_PATH_NOT_FOUND)     /* there is no such device */
            say("failed %u open %08lx\r\n", lun, status);
        return FALSE;
    }
    status = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, layout, 64);
    say("refused %u small %08lx\r\n", lun, status);
    status = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, layout, LAYOUT_ROOM);
    if (NT_SUCCESS(status))
        status = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &g, sizeof(g));
    if (NT_SUCCESS(status))
        status = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &size, sizeof(size));
    if (!NT_SUCCESS(status) || !g.BytesPerSector || g.BytesPerSector > CHUNK / 2) {
        say("failed %u control %08lx\r\n", lun, status);
        ZwClose(h);
        return TRUE;
    }
    say("lun %u parts %u sector %u size %I64u pdo %s\r\n", lun, layout->PartitionCount, g.BytesPerSector, size.Length.QuadPart,
        has_pdo(h) ? "yes" : "no");
    RtlFillMemory(buf, g.BytesPerSector, 0xA5);
    status = ZwWriteFile(h, NULL, NULL, NULL, &iosb, buf, g.BytesPerSector, &at, NULL);
    say("refused %u write %08lx\r\n", lun, status);
    status = open(lun, layout->PartitionCount + 1, GENERIC_READ, &other);
    say("refused %u number %08lx\r\n", lun, status);
    if (NT_SUCCESS(status))
        ZwClose(other);
    for (ULONG i = 0; i < layout->PartitionCount; i++)
        read_part(lun, &layout->PartitionEntry[i], g.BytesPerSector, buf);
    ZwClose(h);
    return TRUE;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry_path)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\SystemRoot\\lunprobe.txt");
    DRIVE_LAYOUT_INFORMATION_EX *layout = ExAllocatePool2(POOL_FLAG_PAGED, LAYOUT_ROOM, POOL);
    UCHAR *buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, CHUNK, POOL);
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    ULONG found = 0;

    UNREFERENCED_PARAMETER(driver);
    UNREFERENCED_PARAMETER(registry_path);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (layout && buf &&
        NT_SUCCESS(ZwCreateFile(&out, GENERIC_WRITE | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                                FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
        for (ULONG n = 0; n < 10; n++)
            found += probe(n, layout, buf);
        say("END %u\r\n", found);
        ZwClose(out);
    }
    if (layout)
        ExFreePoolWithTag(layout, POOL);
    if (buf)
        ExFreePoolWithTag(buf, POOL);
    return STATUS_UNSUCCESSFUL;
}
