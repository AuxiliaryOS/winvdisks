/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Where image bytes come from: a file on a mounted volume, or a partition of a disk. Neither goes through
 * the cache, so requests are widened to 4 KiB blocks here.
 */
#include "drv.h"

#define BLOCK 4096u
#define BOUNCE (64u * 1024u)

static const GUID disk_interface = { 0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };

/* A disk that wvdhide.sys keeps from Windows, while sources are open on it */
typedef struct hold {
    LONG refs;
    WVDHIDE_DISK disk;
} hold;

typedef struct nt_source {
    wvd_source src;
    HANDLE file;                        /* a file ... */
    BOOLEAN sparse;
    BOOLEAN no_trim;                    /* it failed once */
    ULONG sector;                       /* of the volume of the file: what a write must be a multiple of */
    UNICODE_STRING path;
    ULONG host;                         /* a parent: the disk of ours that is held for it, or 0 */
    PDEVICE_OBJECT disk;                /* ... or a range of a disk */
    ULONGLONG start;
    hold *held;                         /* that disk is a hidden one */
    partition *part;
    UCHAR direct;                       /* SL_FORCE_DIRECT_WRITE or 0, see foreign() */
    UCHAR *bounce;                      /* page aligned */
} nt_source;

static NTSTATUS sync_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* The IRP completes in our own routine, as the I/O manager's needs APCs, which paging I/O may have off. */
static NTSTATUS device_io(PDEVICE_OBJECT dev, ULONG major, UCHAR flags, ULONGLONG offset, void *buf, ULONG len, ULONG_PTR *got)
{
    LARGE_INTEGER off;
    KEVENT event;
    NTSTATUS status;
    PIRP irp;

    off.QuadPart = (LONGLONG)offset;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildAsynchronousFsdRequest(major, dev, buf, len, major == IRP_MJ_FLUSH_BUFFERS ? NULL : &off, NULL);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME | flags;
    IoSetCompletionRoutine(irp, sync_done, &event, TRUE, TRUE, TRUE);
    if (IoCallDriver(dev, irp) == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    *got = irp->IoStatus.Information;
    while (irp->MdlAddress) {
        PMDL mdl = irp->MdlAddress;

        irp->MdlAddress = mdl->Next;
        if (mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(mdl);
        IoFreeMdl(mdl);
    }
    IoFreeIrp(irp);
    return status;
}

/* offset, len and buf are aligned to BLOCK; need bytes must arrive (less than len at the end of a file) */
static int read_blocks(nt_source *s, ULONGLONG offset, void *buf, ULONG len, ULONG need)
{
    ULONG_PTR got = 0;
    NTSTATUS status;

    if (s->file) {
        IO_STATUS_BLOCK iosb = { 0 };
        LARGE_INTEGER off;

        off.QuadPart = (LONGLONG)offset;
        status = ZwReadFile(s->file, NULL, NULL, NULL, &iosb, buf, len, &off, NULL);
        got = iosb.Information;
    } else {
        status = device_io(s->disk, IRP_MJ_READ, 0, s->start + offset, buf, len, &got);
    }
    if (NT_SUCCESS(status) && got >= need)
        return WVD_OK;
    InterlockedIncrement(&g.read_errors);
    WVDLOG("read %llu (+%lu) failed: %#lx, %Iu bytes", offset, len, status, got);
    return WVD_EIO;
}

static int nt_read(wvd_source *src, uint64_t offset, void *buf, size_t len)
{
    nt_source *s = src->ctx;
    UCHAR *p = buf;

    if (KeGetCurrentIrql() > APC_LEVEL)         /* fast_rw looked for a table that is not in memory: the thread will read it */
        return WVD_EIO;
    while (len) {
        ULONG in = (ULONG)(offset & (BLOCK - 1)), n;
        int r;

        if (!in && len >= BLOCK && !((ULONG_PTR)p & (BLOCK - 1))) {
            n = (ULONG)min(len & ~(size_t)(BLOCK - 1), WVD_MAX_TRANSFER);
            r = read_blocks(s, offset, p, n, n);
        } else {
            ULONG all;

            n = (ULONG)min(len, BOUNCE - in);
            all = (in + n + BLOCK - 1) & ~(BLOCK - 1);
            if (!s->file)       /* behind the end of a partition is something else */
                all = (ULONG)min((ULONGLONG)all, src->size - (offset - in));
            r = read_blocks(s, offset - in, s->bounce, all, in + n);
            if (!r)
                RtlCopyMemory(p, s->bounce + in, n);
        }
        if (r)
            return r;
        p += n;
        offset += n;
        len -= n;
    }
    return WVD_OK;
}

static int set_size(nt_source *s, uint64_t size)
{
    FILE_END_OF_FILE_INFORMATION eof;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    eof.EndOfFile.QuadPart = (LONGLONG)size;
    status = ZwSetInformationFile(s->file, &iosb, &eof, sizeof(eof), FileEndOfFileInformation);
    if (NT_SUCCESS(status))
        return WVD_OK;
    WVDLOG("size %llu: %#lx", size, status);
    return status == STATUS_DISK_FULL ? WVD_ENOSPC : WVD_EIO;
}

/*
 * offset, len and buf are aligned to BLOCK. The last block may reach past the end of a file, which stays where it is: the
 * write ends there too. Only if the size is no multiple of the volume's sectors, it must be set back afterwards.
 */
static int write_blocks(nt_source *s, ULONGLONG offset, void *buf, ULONG len)
{
    ULONG_PTR done = 0;
    NTSTATUS status;

    if (s->file) {
        IO_STATUS_BLOCK iosb = { 0 };
        LARGE_INTEGER off;

        off.QuadPart = (LONGLONG)offset;
        if (offset < s->src.size && offset + len > s->src.size && !(s->src.size & (s->sector - 1)))
            len = (ULONG)(s->src.size - offset);
        status = ZwWriteFile(s->file, NULL, NULL, NULL, &iosb, buf, len, &off, NULL);
        done = iosb.Information;
    } else {
        status = device_io(s->disk, IRP_MJ_WRITE, s->direct, s->start + offset, buf, len, &done);
    }
    if (!NT_SUCCESS(status) || done != len) {
        WVDLOG("write %llu (+%lu) failed: %#lx, %Iu bytes", offset, len, status, done);
        return status == STATUS_DISK_FULL ? WVD_ENOSPC : WVD_EIO;
    }
    return s->file && offset + len > s->src.size ? set_size(s, s->src.size) : WVD_OK;
}

static int nt_write(wvd_source *src, uint64_t offset, const void *buf, size_t len)
{
    nt_source *s = src->ctx;
    const UCHAR *p = buf;

    while (len) {
        ULONG in = (ULONG)(offset & (BLOCK - 1)), n;
        int r;

        if (!in && len >= BLOCK && !((ULONG_PTR)p & (BLOCK - 1))) {
            n = (ULONG)min(len & ~(size_t)(BLOCK - 1), WVD_MAX_TRANSFER);
            r = write_blocks(s, offset, (void *)p, n);
        } else {
            ULONGLONG base = offset - in;
            ULONG all, have;
            bool partial, locked;

            n = (ULONG)min(len, BOUNCE - in);
            all = (in + n + BLOCK - 1) & ~(BLOCK - 1);
            have = (ULONG)min((ULONGLONG)all, src->size - base);
            if (!s->file)
                all = have;             /* behind the end of a partition is something else */
            partial = in || n != all;
            /*
             * Another file may have the rest of a block (ext4 with small blocks), written through another source: nobody else
             * of the partition comes in between. The file system writers hold the mutex already, which may be taken again.
             */
            locked = partial && src->lock;
            if (locked)
                src->lock(src, true);
            r = WVD_OK;
            if (partial) {              /* the rest of the first and the last block */
                RtlZeroMemory(s->bounce, all);
                r = read_blocks(s, base, s->bounce, all, have);
            }
            if (!r) {
                RtlCopyMemory(s->bounce + in, p, n);
                r = write_blocks(s, base, s->bounce, all);
            }
            if (locked)
                src->lock(src, false);
        }
        if (r)
            return r;
        p += n;
        offset += n;
        len -= n;
    }
    return WVD_OK;
}

void source_release(PIRP irp)
{
    if (irp->MdlAddress)
        IoFreeMdl(irp->MdlAddress);
    IoFreeIrp(irp);
}

/*
 * From the top of the stack, so that its filters see it, too. Only what Windows has said about a disk of ours goes on this way: a
 * driver is never the first to say it. The withdrawal always gets there, or the devices below would count one too many for ever.
 */
NTSTATUS send_usage(PDEVICE_OBJECT dev, DEVICE_USAGE_NOTIFICATION_TYPE type, BOOLEAN in_path)
{
    PDEVICE_OBJECT top = IoGetAttachedDeviceReference(dev);
    LARGE_INTEGER again = { .QuadPart = -100000 };      /* 10 ms */
    PIO_STACK_LOCATION sp;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;
    KEVENT event;
    PIRP irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    while (!(irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &event, &iosb))) {
        if (in_path) {
            ObDereferenceObject(top);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        (void)KeDelayExecutionThread(KernelMode, FALSE, &again);
    }
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_DEVICE_USAGE_NOTIFICATION;
    sp->Parameters.UsageNotification.InPath = in_path;
    sp->Parameters.UsageNotification.Type = type;
    status = IoCallDriver(top, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    ObDereferenceObject(top);
    return status;
}

/*
 * The pages belong to the caller's request and are locked there already: a partial MDL takes them over without a look.
 * partmgr.sys traces an IRP that completes with the process of its thread. The one that runs here can be any, and may have ended
 * by then (bug check 0xA in PsGetServerSiloGlobals); the one of the request is not known, classpnp.sys leaves it out. So it is
 * thread, which the caller has until the IRP has completed.
 */
PIRP source_prepare(wvd_source *src, BOOLEAN write, BOOLEAN through, ULONGLONG offset, PMDL mdl, PVOID va, ULONG len,
                    PETHREAD thread, PIO_COMPLETION_ROUTINE done, PVOID ctx, PDEVICE_OBJECT *dev)
{
    nt_source *s = src->ctx;
    PIO_STACK_LOCATION sp;
    PIRP irp;

    if (src->read != nt_read || !s->disk || offset % BLOCK || len % BLOCK)
        return NULL;
    irp = IoAllocateIrp(s->disk->StackSize, FALSE);
    if (!irp)
        return NULL;
    irp->MdlAddress = IoAllocateMdl(va, len, FALSE, FALSE, NULL);
    if (!irp->MdlAddress) {
        IoFreeIrp(irp);
        return NULL;
    }
    IoBuildPartialMdl(mdl, irp->MdlAddress, va, len);
    irp->Flags = IRP_NOCACHE | (write ? IRP_WRITE_OPERATION : IRP_READ_OPERATION);
    irp->Tail.Overlay.Thread = thread;
    sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = write ? IRP_MJ_WRITE : IRP_MJ_READ;
    sp->Flags = SL_OVERRIDE_VERIFY_VOLUME | (write ? s->direct : 0) | (through ? SL_WRITE_THROUGH : 0);
    sp->Parameters.Read.Length = len;   /* the same for writing */
    sp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)(s->start + offset);
    IoSetCompletionRoutine(irp, done, ctx, TRUE, TRUE, TRUE);
    *dev = s->disk;
    return irp;
}

static int nt_flush(wvd_source *src)
{
    nt_source *s = src->ctx;
    IO_STATUS_BLOCK iosb;
    ULONG_PTR none;
    NTSTATUS status = s->file ? ZwFlushBuffersFile(s->file, &iosb)
                              : device_io(s->disk, IRP_MJ_FLUSH_BUFFERS, 0, 0, NULL, 0, &none);

    if (NT_SUCCESS(status))
        return WVD_OK;
    WVDLOG("flush: %#lx", status);
    return WVD_EIO;
}

/* Whole blocks. That the disk or the file system cannot do it is no error. */
static int nt_discard(wvd_source *src, uint64_t offset, uint64_t len)
{
    nt_source *s = src->ctx;
    uint64_t end = (offset + len) & ~(uint64_t)(BLOCK - 1);
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    offset = (offset + BLOCK - 1) & ~(uint64_t)(BLOCK - 1);
    if (offset >= end || s->no_trim)
        return WVD_OK;
    if (s->file && s->sparse) {         /* gives the space back to the volume */
        FILE_ZERO_DATA_INFORMATION z;

        z.FileOffset.QuadPart = (LONGLONG)offset;
        z.BeyondFinalZero.QuadPart = (LONGLONG)end;
        status = ZwFsControlFile(s->file, NULL, NULL, NULL, &iosb, FSCTL_SET_ZERO_DATA, &z, sizeof(z), NULL, 0);
    } else if (s->file) {               /* the file keeps its clusters, the disk forgets what is in them */
        FILE_LEVEL_TRIM t = { 0 };

        t.NumRanges = 1;
        t.Ranges[0].Offset = offset;
        t.Ranges[0].Length = end - offset;
        status = ZwFsControlFile(s->file, NULL, NULL, NULL, &iosb, FSCTL_FILE_LEVEL_TRIM, &t, sizeof(t), NULL, 0);
    } else {
        struct {
            DEVICE_MANAGE_DATA_SET_ATTRIBUTES a;
            DEVICE_DATA_SET_RANGE range;
        } d;
        KEVENT event;
        PIRP irp;

        RtlZeroMemory(&d, sizeof(d));
        d.a.Size = sizeof(d.a);
        d.a.Action = DeviceDsmAction_Trim;
        d.a.Flags = DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED;      /* else only disks that read zeros afterwards do it */
        d.a.DataSetRangesOffset = (ULONG)((UCHAR *)&d.range - (UCHAR *)&d);
        d.a.DataSetRangesLength = sizeof(d.range);
        d.range.StartingOffset = (LONGLONG)(s->start + offset);
        d.range.LengthInBytes = end - offset;
        KeInitializeEvent(&event, NotificationEvent, FALSE);
        irp = IoBuildDeviceIoControlRequest(IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, s->disk, &d, sizeof(d), NULL, 0, FALSE, &event, &iosb);
        if (!irp)
            return WVD_ENOMEM;
        status = IoCallDriver(s->disk, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
    }
    if (!NT_SUCCESS(status)) {
        WVDLOG("trim %llu (+%llu): %#lx, not tried again", offset, end - offset, status);
        s->no_trim = TRUE;
    }
    return WVD_OK;
}

static int nt_resize(wvd_source *src, uint64_t size)
{
    int r = set_size(src->ctx, size);

    if (!r)
        src->size = size;
    return r;
}

static int nt_shrink(wvd_source *src, uint64_t size) { return size == src->size ? WVD_OK : nt_resize(src, size); }

static void nt_lock(wvd_source *src, bool take)
{
    partition *p = ((nt_source *)src->ctx)->part;

    if (take)
        KeWaitForSingleObject(&p->mutex, Executive, KernelMode, FALSE, NULL);
    else
        KeReleaseMutex(&p->mutex, FALSE);
}

static void partition_put(partition *p)
{
    BOOLEAN last;

    ExAcquireFastMutex(&g.lock);
    last = !--p->refs;
    if (last)
        RemoveEntryList(&p->link);
    ExReleaseFastMutex(&g.lock);
    if (last)
        ExFreePoolWithTag(p, WVD_POOL);
}

/* The one of this range of the disk, for everybody who opens it. WVD_EBUSY: a writable disk is all of it. */
static int partition_get(PDEVICE_OBJECT disk, ULONGLONG start, partition **out)
{
    partition *made = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*made), WVD_POOL), *p = NULL;

    if (!made)
        return WVD_ENOMEM;
    made->disk = disk;                  /* never followed; every source has a reference to it */
    made->start = start;
    KeInitializeMutex(&made->mutex, 0);
    ExAcquireFastMutex(&g.lock);
    for (PLIST_ENTRY e = g.partitions.Flink; e != &g.partitions && !p; e = e->Flink) {
        p = CONTAINING_RECORD(e, partition, link);
        if (p->disk != disk || p->start != start)
            p = NULL;
    }
    if (!p) {
        p = made;
        made = NULL;
        InsertTailList(&g.partitions, &p->link);
    }
    if (p->whole)
        p = NULL;
    else
        p->refs++;
    ExReleaseFastMutex(&g.lock);
    if (made)
        ExFreePoolWithTag(made, WVD_POOL);
    *out = p;
    return p ? WVD_OK : WVD_EBUSY;
}

/* The partition itself becomes a writable disk: only when nothing else is open on it, and nothing else is then. */
static BOOLEAN partition_claim(partition *p)
{
    BOOLEAN alone;

    ExAcquireFastMutex(&g.lock);
    alone = p->refs == 1;
    if (alone)
        p->whole = TRUE;
    ExReleaseFastMutex(&g.lock);
    return alone;
}

static void hold_put(hold *h)
{
    if (InterlockedDecrement(&h->refs))
        return;
    h->disk.release(h->disk.context);
    ExFreePoolWithTag(h, WVD_POOL);
}

static void nt_close(wvd_source *src)
{
    nt_source *s = src->ctx;

    if (s->part)
        partition_put(s->part);
    if (s->held)
        hold_put(s->held);

    if (s->file)
        ZwClose(s->file);
    if (s->host)
        disk_let_go(s->host);
    if (s->disk)
        ObDereferenceObject(s->disk);
    if (s->path.Buffer)
        ExFreePoolWithTag(s->path.Buffer, WVD_POOL);
    if (s->bounce)
        ExFreePoolWithTag(s->bounce, WVD_POOL);
    ExFreePoolWithTag(s, WVD_POOL);
}

static nt_source *source_alloc(BOOLEAN writable)
{
    nt_source *s = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*s), WVD_POOL);

    if (!s)
        return NULL;
    s->src.ctx = s;
    s->src.read = nt_read;
    if (writable) {
        s->src.write = nt_write;
        s->src.flush = nt_flush;
        s->src.discard = nt_discard;
    }
    s->src.close = nt_close;
    s->bounce = ExAllocatePool2(POOL_FLAG_NON_PAGED, BOUNCE, WVD_POOL);
    if (!s->bounce) {
        nt_close(&s->src);
        return NULL;
    }
    return s;
}

/* Removes the file behind the handle, once it is closed: by name it could be another one by now. */
static void delete_on_close(HANDLE file)
{
    FILE_DISPOSITION_INFORMATION gone = { TRUE };
    IO_STATUS_BLOCK iosb;
    NTSTATUS status = ZwSetInformationFile(file, &iosb, &gone, sizeof(gone), FileDispositionInformation);

    if (!NT_SUCCESS(status))
        WVDLOG("the file stays: %#lx", status);
}

/* create: a new one, which also may be removed through the handle */
static int open_file(PCUNICODE_STRING nt_path, BOOLEAN writable, BOOLEAN create, wvd_source **out)
{
    nt_source *s = source_alloc(writable);
    FILE_STANDARD_INFORMATION info = { 0 };
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    if (!s)
        return WVD_ENOMEM;
    s->path.Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, nt_path->Length + sizeof(WCHAR), WVD_POOL);
    if (!s->path.Buffer) {
        nt_close(&s->src);
        return WVD_ENOMEM;
    }
    if (writable) {
        s->src.resize = nt_resize;
        s->src.shrink = nt_shrink;
    }
    s->path.MaximumLength = nt_path->Length + sizeof(WCHAR);
    RtlCopyUnicodeString(&s->path, nt_path);
    InitializeObjectAttributes(&oa, &s->path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    /* Nobody may write to the image while it is a disk. */
    status = ZwCreateFile(&s->file, FILE_READ_DATA | (writable ? FILE_WRITE_DATA : 0) | (create ? DELETE : 0) | SYNCHRONIZE, &oa, &iosb,
                          NULL, create ? FILE_ATTRIBUTE_NORMAL : 0, FILE_SHARE_READ, create ? FILE_CREATE : FILE_OPEN,
                          FILE_NO_INTERMEDIATE_BUFFERING | FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE |
                          FILE_RANDOM_ACCESS, NULL, 0);
    if (!NT_SUCCESS(status)) {
        s->file = NULL;
    } else {
        status = ZwQueryInformationFile(s->file, &iosb, &info, sizeof(info), FileStandardInformation);
        if (!NT_SUCCESS(status) && create)
            delete_on_close(s->file);
    }
    if (!NT_SUCCESS(status)) {
        WVDLOG("open %wZ: %#lx", &s->path, status);
        nt_close(&s->src);
        if (create && status == STATUS_OBJECT_NAME_COLLISION)
            return WVD_EEXIST;
        return create && (status == STATUS_OBJECT_PATH_NOT_FOUND || status == STATUS_OBJECT_NAME_NOT_FOUND) ? WVD_ENOENT : WVD_EIO;
    }
    s->src.size = (uint64_t)info.EndOfFile.QuadPart;
    {
        FILE_BASIC_INFORMATION basic;

        s->sparse = NT_SUCCESS(ZwQueryInformationFile(s->file, &iosb, &basic, sizeof(basic), FileBasicInformation)) &&
                    (basic.FileAttributes & FILE_ATTRIBUTE_SPARSE_FILE);
    }
    {
        FILE_FS_SIZE_INFORMATION fs;

        s->sector = NT_SUCCESS(ZwQueryVolumeInformationFile(s->file, &iosb, &fs, sizeof(fs), FileFsSizeInformation)) &&
                    fs.BytesPerSector && fs.BytesPerSector <= BLOCK ? fs.BytesPerSector : BLOCK;
    }
    *out = &s->src;
    return WVD_OK;
}

int source_open_file(PCUNICODE_STRING nt_path, BOOLEAN writable, wvd_source **out)
{
    return open_file(nt_path, writable, FALSE, out);
}

int source_create_file(PCUNICODE_STRING nt_path, wvd_source **out)
{
    return open_file(nt_path, TRUE, TRUE, out);
}

void source_delete_file(wvd_source *src)
{
    delete_on_close(((nt_source *)src->ctx)->file);
}

/*
 * The image names its parent, and the image may come from anyone, while we open files with the rights of the kernel. So
 * only relative paths are followed, and ".." only inside the folder names of the child's own path. What is opened must
 * be a valid image, with the ID that the child expects if its format has one.
 *
 * child: the path of the child, with sep between the parts. *dir gets the number of units to keep of it, path moves on.
 */
static BOOLEAN parent_folder(const WCHAR *child, ULONG len, WCHAR sep, const char **path, ULONG *dir)
{
    const char *p = *path;

    while (len && child[len - 1] != sep)
        len--;
    while (p[0] == '.' && (p[1] == '/' || (p[1] == '.' && p[2] == '/'))) {
        if (p[1] == '/') {
            p += 2;
            continue;
        }
        p += 3;
        if (!len)
            return FALSE;
        for (len--; len && child[len - 1] != sep; len--)
            ;
        if (!len && *child == sep)      /* else the first folder was left, as in core/fs.c */
            return FALSE;
    }
    /* As long as core/fs.c takes: WVD_PATH_CHARS units, each up to 3 bytes of UTF-8 */
    if (!*p || *p == '/' || *p == '\\' || strlen(p) > 3 * WVD_PATH_CHARS || strchr(p, ':'))
        return FALSE;
    /*
     * Behind that, no part may be "." or "..": two dots inside a name are a name. '\' parts names only where it is the
     * separator, on the volumes of Windows.
     */
    for (const char *part = p, *q = p;; q++) {
        if (*q && *q != '/' && !(*q == '\\' && sep == L'\\'))
            continue;
        if ((q - part == 1 && part[0] == '.') || (q - part == 2 && part[0] == '.' && part[1] == '.'))
            return FALSE;
        if (!*q)
            break;
        part = q + 1;
    }
    *path = p;
    *dir = len;
    return TRUE;
}

static int open_beside(const nt_source *n, const char *fs, PCUNICODE_STRING path, wvd_source **out);

/* ctx: the WVD_ATTACH of the disk */
int source_open_parent(void *ctx, wvd_source *child, const char *path, wvd_source **out)
{
    const WVD_ATTACH *a = ctx;
    BOOLEAN file = child->read == nt_read && ((nt_source *)child->ctx)->file;
    const char *own = wvd_fs_path(child);
    WCHAR sep = file ? L'\\' : L'/', *wide = NULL;
    UNICODE_STRING self, full;
    ULONG dir, len, bytes = 0;
    NTSTATUS status;
    int r;

    if (file)
        self = ((nt_source *)child->ctx)->path;
    else if (a->Source == WvdSourcePartition && own) {
        ULONG n = (ULONG)strlen(own);

        if (n > 3 * WVD_PATH_CHARS)
            return WVD_ENOPARENT;
        wide = ExAllocatePool2(POOL_FLAG_NON_PAGED, (n + 1) * sizeof(WCHAR), WVD_POOL);
        if (!wide)
            return WVD_ENOMEM;
        if (RtlUTF8ToUnicodeN(wide, n * sizeof(WCHAR), &bytes, own, n) != STATUS_SUCCESS)
            bytes = 0;
        self.Buffer = wide;
        self.Length = self.MaximumLength = (USHORT)bytes;
    } else
        return WVD_ENOPARENT;
    if (!parent_folder(self.Buffer, self.Length / sizeof(WCHAR), sep, &path, &dir)) {
        r = WVD_ENOPARENT;
        goto out;
    }
    len = (ULONG)strlen(path);
    if ((dir + len + 1) * sizeof(WCHAR) > UNICODE_STRING_MAX_BYTES) {
        r = WVD_ENOPARENT;
        goto out;
    }
    full.MaximumLength = (USHORT)((dir + len + 1) * sizeof(WCHAR));
    full.Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, full.MaximumLength, WVD_POOL);
    if (!full.Buffer) {
        r = WVD_ENOMEM;
        goto out;
    }
    RtlCopyMemory(full.Buffer, self.Buffer, dir * sizeof(WCHAR));
    status = RtlUTF8ToUnicodeN(full.Buffer + dir, len * sizeof(WCHAR), &bytes, path, len);
    full.Length = (USHORT)(dir * sizeof(WCHAR) + bytes);
    for (ULONG i = dir; i < full.Length / sizeof(WCHAR); i++)
        if (full.Buffer[i] == L'/')
            full.Buffer[i] = sep;
    if (status != STATUS_SUCCESS)
        r = WVD_ENOPARENT;
    else if (file) {
        wvd_source *up = NULL;
        ULONG host = 0;

        /* A folder on the way may be the mount point of another volume, on another disk of ours than the child. */
        r = source_open_file(&full, FALSE, &up);
        if (!r)
            r = source_file_host(up, &host);
        if (!r && host && !disk_hold(host))
            r = WVD_EIO;
        if (!r) {
            ((nt_source *)up->ctx)->host = host;
            *out = up;
        } else if (up)
            up->close(up);
    } else {
        /* On the very disk that the child is on: looked for again, the partition could be found on a clone of that one. */
        wvd_source *below = NULL;
        ULONGLONG at = 0, one = 1;      /* where the header of the child is */

        if (child->place(child, 0, &one, &below, &at) || !one || below->read != nt_read)
            r = WVD_ENOPARENT;
        else
            r = open_beside(below->ctx, a->FileSystem, &full, out);
    }
    ExFreePoolWithTag(full.Buffer, WVD_POOL);
out:
    if (wide)
        ExFreePoolWithTag(wide, WVD_POOL);
    return r;
}

/* There is nothing to look at: an empty reader, or a disk that is gone. Other failures leave open what is there. */
static BOOLEAN no_disk(NTSTATUS status)
{
    return status == STATUS_NO_MEDIA_IN_DEVICE || status == STATUS_NO_SUCH_DEVICE || status == STATUS_DEVICE_NOT_CONNECTED ||
           status == STATUS_DEVICE_DOES_NOT_EXIST;
}

static void find_in_layout(const DRIVE_LAYOUT_INFORMATION_EX *l, const GUID *part, ULONG *found, ULONGLONG *start, ULONGLONG *size)
{
    if (l->PartitionStyle != PARTITION_STYLE_GPT)
        return;
    for (ULONG i = 0; i < l->PartitionCount; i++) {
        const PARTITION_INFORMATION_EX *p = &l->PartitionEntry[i];

        if (RtlCompareMemory(&p->Gpt.PartitionId, part, sizeof(*part)) == sizeof(*part) && !(*found)++) {
            *start = (ULONGLONG)p->StartingOffset.QuadPart;
            *size = (ULONGLONG)p->PartitionLength.QuadPart;
        }
    }
}

/* A request to dev that returns data in out */
static NTSTATUS ask(PDEVICE_OBJECT dev, ULONG code, void *in, ULONG in_len, void *out, ULONG out_len)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;
    KEVENT event;
    PIRP irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(code, dev, in, in_len, out, out_len, FALSE, &event, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = IoCallDriver(dev, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    return status;
}

/* wvd_gpt_read for a disk; a positive informational status is success. */
static int gpt_read(void *ctx, uint64_t offset, void *buf, uint32_t len)
{
    ULONG_PTR got = 0;
    NTSTATUS status = device_io(ctx, IRP_MJ_READ, 0, offset, buf, len, &got);

    if (NT_SUCCESS(status))
        return got == len ? 0 : STATUS_DEVICE_DATA_ERROR;
    return status;
}

/*
 * The partition table of a hidden disk: partmgr.sys, which would read it, is above the filter. core/gpt.c reads it, and says
 * which copy counts.
 */
static NTSTATUS find_in_gpt(PDEVICE_OBJECT dev, const GUID *part, ULONG *found, ULONGLONG *start, ULONGLONG *size)
{
    DISK_GEOMETRY geometry = { 0 };
    GET_LENGTH_INFORMATION length = { 0 };
    wvd_gpt_found f;
    void *work;
    int r;
    /* Those that disk.sys answers itself: partmgr.sys, which is above the filter, has the others. */
    NTSTATUS status = ask(dev, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &geometry, sizeof(geometry));

    if (NT_SUCCESS(status))
        status = ask(dev, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length));
    if (!NT_SUCCESS(status))
        return status;
    if (length.Length.QuadPart <= 0)
        return STATUS_DISK_CORRUPT_ERROR;
    work = ExAllocatePool2(POOL_FLAG_NON_PAGED, WVD_GPT_WORK, WVD_POOL);     /* aligned to a page */
    if (!work)
        return STATUS_INSUFFICIENT_RESOURCES;
    r = wvd_gpt_find(gpt_read, dev, geometry.BytesPerSector, (uint64_t)length.Length.QuadPart, (const uint8_t *)part, work, &f);
    ExFreePoolWithTag(work, WVD_POOL);
    status = !r ? STATUS_SUCCESS : r == WVD_GPT_CORRUPT ? STATUS_DISK_CORRUPT_ERROR : r;
    if (f.notes & WVD_GPT_PRIMARY_UNUSABLE)
        WVDLOG("the partition table of the hidden disk cannot be used (%#x): the backup is", f.primary);
    if (f.notes & WVD_GPT_BACKUP_UNUSABLE)
        WVDLOG("the backup partition table of the hidden disk cannot be used (%#x)", f.backup);
    if (f.notes & WVD_GPT_DIFFER)
        WVDLOG("the two partition tables of the hidden disk differ: neither is used");
    if (!NT_SUCCESS(status)) {
        if (!no_disk(status))
            WVDLOG("the partition table of the hidden disk cannot be used: %#lx", status);
        return status;
    }
    if (f.count) {
        if (!*found) {
            *start = f.start;
            *size = f.size;
        }
        *found += f.count;
    }
    return status;
}

/*
 * *found: how often this disk holds the partition; then the range of the first. below: dev is disk.sys itself, without partmgr.sys
 * above it, which would answer the question for the layout.
 */
static int find_on_disk(PDEVICE_OBJECT dev, BOOLEAN below, const GUID *part, ULONG *found, ULONGLONG *start, ULONGLONG *size)
{
    const ULONG len = 64 * 1024;
    DRIVE_LAYOUT_INFORMATION_EX *l;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    IO_STATUS_BLOCK iosb;
    KEVENT event;
    PIRP irp;

    *found = 0;
    if (below) {
        status = find_in_gpt(dev, part, found, start, size);
        return NT_SUCCESS(status) || no_disk(status) ? WVD_OK : WVD_EIO;
    }
    l = ExAllocatePool2(POOL_FLAG_NON_PAGED, len, WVD_POOL);
    if (!l)
        return WVD_ENOMEM;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_DISK_GET_DRIVE_LAYOUT_EX, dev, NULL, 0, l, len, FALSE, &event, &iosb);
    if (irp) {
        status = IoCallDriver(dev, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
        if (NT_SUCCESS(status))
            find_in_layout(l, part, found, start, size);
    }
    ExFreePoolWithTag(l, WVD_POOL);
    return NT_SUCCESS(status) || no_disk(status) ? WVD_OK : WVD_EIO;
}

/*
 * The disk on which wvdufs.sys shows the decrypted userdata. The encrypted partition is on a physical disk of the same
 * controller. That one is write protected; reads of it are decrypted, too. So that no GUID is there twice, winufs changes
 * the last byte of the partition's GUID on this disk (UkeVlunInit).
 */
#define DECRYPTED_GUID_XOR 0xA5

/* The STORAGE_DEVICE_DESCRIPTOR of the disk behind dev; the last byte of d stays 0 */
static NTSTATUS describe(PDEVICE_OBJECT dev, UCHAR *d, ULONG len)
{
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;
    KEVENT event;
    PIRP irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_STORAGE_QUERY_PROPERTY, dev, &q, sizeof(q), d, len - 1, FALSE, &event, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = IoCallDriver(dev, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    return status;
}

/* From describe: there is no disk, or it does not know the question. Ours and those of the UFS driver do. */
static BOOLEAN not_asked(NTSTATUS status)
{
    return no_disk(status) || status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED ||
           status == STATUS_INVALID_PARAMETER;
}

/* On failure it is not known what the disk is. */
static int is_decrypted(PDEVICE_OBJECT dev, BOOLEAN *yes)
{
    const ULONG len = 1024;
    UCHAR *d = ExAllocatePool2(POOL_FLAG_NON_PAGED, len, WVD_POOL);
    STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)d;
    NTSTATUS status;

    *yes = FALSE;
    if (!d)
        return WVD_ENOMEM;
    status = describe(dev, d, len);
    if (NT_SUCCESS(status))
        *yes = desc->VendorIdOffset && desc->VendorIdOffset < len && desc->ProductIdOffset && desc->ProductIdOffset < len &&
               (!strncmp((char *)d + desc->VendorIdOffset, "ClassFun", 8) || !strncmp((char *)d + desc->VendorIdOffset, "WINUFS", 6)) &&
               !strncmp((char *)d + desc->ProductIdOffset, "Android userdata", 16);
    ExFreePoolWithTag(d, WVD_POOL);
    return NT_SUCCESS(status) || not_asked(status) ? WVD_OK : WVD_EIO;
}

/* The id of the disk of ours that dev leads to, from the serial number that disk.c gives it; 0: not one of ours */
static int our_disk(PDEVICE_OBJECT dev, ULONG *id)
{
    const ULONG len = 1024;
    UCHAR *d = ExAllocatePool2(POOL_FLAG_NON_PAGED, len, WVD_POOL);
    STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)d;
    NTSTATUS status;

    *id = 0;
    if (!d)
        return WVD_ENOMEM;
    status = describe(dev, d, len);
    if (NT_SUCCESS(status) && desc->VendorIdOffset && desc->VendorIdOffset < len && desc->SerialNumberOffset &&
        desc->SerialNumberOffset < len && !strncmp((char *)d + desc->VendorIdOffset, "ClassFun", 8) &&
        !strncmp((char *)d + desc->SerialNumberOffset, "WVD", 3) &&
        !NT_SUCCESS(RtlCharToInteger((char *)d + desc->SerialNumberOffset + 3, 16, id)))
        *id = 0;
    ExFreePoolWithTag(d, WVD_POOL);
    if (*id && !disk_stays(*id))        /* its devices may be there for some time yet */
        return WVD_EIO;
    return NT_SUCCESS(status) || not_asked(status) ? WVD_OK : WVD_EIO;
}

/* A file opened by source_open_file: the disk of ours that its volume is on, or 0. On failure it is not known. */
int source_file_host(wvd_source *src, ULONG *id)
{
    const nt_source *s = src->ctx;
    FILE_OBJECT *file;
    int r = WVD_OK;

    *id = 0;
    if (!NT_SUCCESS(ObReferenceObjectByHandle(s->file, 0, *IoFileObjectType, KernelMode, (PVOID *)&file, NULL)))
        return WVD_EIO;
    if (file->DeviceObject) {           /* the volume, not the file system */
        PDEVICE_OBJECT dev = IoGetAttachedDeviceReference(file->DeviceObject);

        r = our_disk(dev, id);
        ObDereferenceObject(dev);
    }
    ObDereferenceObject(file);
    return r;
}

/*
 * Windows fails writes to a disk that go into a volume it has mounted, unless they have SL_FORCE_DIRECT_WRITE. A partition
 * whose file system it does not know is such a volume, too: the RAW file system mounts it, without keeping any state of it.
 * So the flag is for those only. Where Windows has a file system of its own, writing behind its back would damage it.
 */
static BOOLEAN foreign(const UCHAR *b)
{
    return RtlCompareMemory(b + 3, "NTFS    ", 8) != 8 && RtlCompareMemory(b + 3, "EXFAT   ", 8) != 8 &&
           RtlCompareMemory(b + 3, "ReFS", 4) != 4 && RtlCompareMemory(b, "-FVE-FS-", 8) != 8 &&
           RtlCompareMemory(b + 3, "-FVE-FS-", 8) != 8 && !((b[0] == 0xEB || b[0] == 0xE9) && b[510] == 0x55 && b[511] == 0xAA);
}

static BOOLEAN is_writable(PDEVICE_OBJECT dev)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    KEVENT event;
    PIRP irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_DISK_IS_WRITABLE, dev, NULL, 0, NULL, 0, FALSE, &event, &iosb);
    if (irp) {
        status = IoCallDriver(dev, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
    }
    return NT_SUCCESS(status);
}

/* Among all who are open on the range of the disk that s is */
static int partition_join(nt_source *s)
{
    int r = partition_get(s->disk, s->start, &s->part);

    if (r)
        return r;
    s->src.lock = nt_lock;
    s->src.shared = &s->part->shared;
    return WVD_OK;
}

/* Looking for a partition on all disks */
typedef struct search {
    const GUID *part;
    GUID shown;                         /* as a decrypted disk has it */
    BOOLEAN writable, locked;
    /* How often it is there: on real disks, on decrypted ones with this GUID, and on those as the changed one of it */
    ULONG plain, direct, changed;
    ULONG hidden, seen;                 /* disks that were looked at: those of wvdhide.sys, and the others */
    ULONGLONG plain_size, view_size;
    BOOLEAN best;                       /* disk is a decrypted one */
    /* Something could not be looked at: a decrypted disk, or one that may be; and a disk that certainly is none */
    BOOLEAN failed, other;
    /* The one taken: its disk, referenced, and the range on it */
    PDEVICE_OBJECT disk;
    hold *held;                         /* that disk is a hidden one */
    ULONGLONG start, size;
} search;

static void search_end(search *w)
{
    if (w->disk)
        ObDereferenceObject(w->disk);
    if (w->held)
        hold_put(w->held);
    w->disk = NULL;
    w->held = NULL;
}

/* held: dev is a disk that wvdhide.sys keeps from Windows, and disk.sys itself */
static void look_at(search *w, PDEVICE_OBJECT dev, hold *held)
{
    ULONGLONG start = 0, size = 0;
    BOOLEAN below = held != NULL;
    BOOLEAN decrypted;
    ULONG found;

    held ? w->hidden++ : w->seen++;
    if (is_decrypted(dev, &decrypted))
        w->failed = TRUE;
    if (find_on_disk(dev, below, w->part, &found, &start, &size)) {
        if (decrypted)
            w->failed = TRUE;
        else
            w->other = TRUE;
    }
    if (!decrypted) {
        w->plain += found;
        if (found)
            w->plain_size = size;
    } else if (found) {
        w->direct += found;
        w->view_size = size;
    } else {
        if (find_on_disk(dev, below, &w->shown, &found, &start, &size))
            w->failed = TRUE;
        w->changed += found;
        if (found)
            w->view_size = size;
    }
    if (!found)
        return;
    if (w->writable && !is_writable(dev)) {
        w->locked = TRUE;
    } else if (!w->disk || (decrypted && !w->best)) {
        search_end(w);
        w->best = decrypted;
        ObReferenceObject(dev);
        w->disk = dev;
        w->start = start;
        w->size = size;
        w->held = held;
        if (held)
            InterlockedIncrement(&held->refs);
    }
}

/*
 * The disks that wvdhide.sys keeps from Windows. Each is held until the last source on it is closed. Without that driver there
 * are none, and they are found among the others.
 */
static void look_at_hidden(search *w)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVDHIDE_DEVICE);
    ULONG version = WVDHIDE_VERSION;
    WVDHIDE_LIST list = { 0 };
    PDEVICE_OBJECT dev;
    PFILE_OBJECT file;
    NTSTATUS status = IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &dev);

    if (status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND)
        return;
    if (NT_SUCCESS(status)) {
        status = ask(dev, IOCTL_WVDHIDE_LIST, &version, sizeof(version), &list, sizeof(list));
        ObDereferenceObject(file);
    }
    if (!NT_SUCCESS(status)) {
        WVDLOG("the hidden disks are not known: %#lx", status);
        w->failed = TRUE;
        return;
    }
    if (list.count > WVDHIDE_MOST)
        w->failed = TRUE;
    for (ULONG i = 0; i < min(list.count, WVDHIDE_MOST); i++) {
        hold *h = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*h), WVD_POOL);

        if (!h) {
            list.disks[i].release(list.disks[i].context);
            w->failed = TRUE;
            continue;
        }
        h->refs = 1;
        h->disk = list.disks[i];
        look_at(w, h->disk.disk, h);
        hold_put(h);
    }
}

/* All disks once. Those that are hidden have no partitions when they are seen among the others, too. */
static void search_disks(search *w)
{
    PWSTR links = NULL;

    look_at_hidden(w);
    if (NT_SUCCESS(IoGetDeviceInterfaces(&disk_interface, NULL, 0, &links))) {
        /* All of them are looked at: another one with this GUID may come last. */
        for (PWSTR l = links; *l; l += wcslen(l) + 1) {
            UNICODE_STRING name;
            PFILE_OBJECT file;
            PDEVICE_OBJECT dev;
            NTSTATUS status;

            RtlInitUnicodeString(&name, l);
            /* Attributes only: this does not mount a file system on the disk. */
            status = IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &file, &dev);
            if (!NT_SUCCESS(status)) {
                w->failed = w->failed || !no_disk(status);
                continue;
            }
            look_at(w, dev, NULL);
            ObDereferenceObject(file);
        }
        ExFreePool(links);
    } else {
        w->failed = TRUE;
    }
}

static BOOLEAN same_disks(const search *a, const search *b)
{
    return a->plain == b->plain && a->direct == b->direct && a->changed == b->changed && a->plain_size == b->plain_size &&
           a->view_size == b->view_size && a->best == b->best && a->failed == b->failed && a->other == b->other &&
           a->locked == b->locked && a->disk == b->disk && a->start == b->start && a->size == b->size;
}

/*
 * Why nothing was taken. The boot disk is looked for again and again, so only when that is something else than the last time:
 * without a line for it nobody can tell a disk that does not come from one that is refused.
 */
static void say_why_not(const search *w)
{
    static LONG last;
    const LONG now = (LONG)(1u << 31 | min(w->hidden, 7) << 24 | min(w->seen, 63) << 16 | min(w->plain, 3) << 12 |
                            min(w->direct, 3) << 10 | min(w->changed, 3) << 8 | (w->disk != NULL) << 4 | (w->failed != 0) << 3 |
                            (w->other != 0) << 2 | (w->locked != 0) << 1 | (w->best != 0));

    if (InterlockedExchange(&last, now) != now)
        WVDLOG("the partition is not usable yet: %lu hidden disks and %lu others, there %lu times, decrypted %lu+%lu times%s%s%s%s",
               w->hidden, w->seen, w->plain, w->direct, w->changed, w->locked ? ", write protected" : "",
               w->failed ? ", a disk that may be the one cannot be read" : "", w->other ? ", another disk cannot be read" : "",
               w->disk && !w->best ? ", only encrypted" : "");
}

int source_open_partition(const GUID *part, BOOLEAN writable, wvd_source **out)
{
    search w = { .part = part, .shown = *part, .writable = writable }, again;
    ULONG views, host;
    nt_source *s = source_alloc(writable);
    int r;

    if (!s)
        return WVD_ENOMEM;
    w.shown.Data4[7] ^= DECRYPTED_GUID_XOR;
    again = w;
    search_disks(&w);
    /*
     * The caller holds g.changing, so no image of ours comes or goes, but disks may. Before the first write: look once more,
     * and take nothing when the answer is another one.
     */
    if (writable && w.disk) {
        search_disks(&again);
        if (!same_disks(&w, &again)) {
            WVDLOG("the disks changed while they were looked at");
            search_end(&again);
            search_end(&w);
            nt_close(&s->src);
            return WVD_EIO;
        }
        search_end(&again);
    }
    if (w.disk) {                       /* s closes it from here on */
        s->disk = w.disk;
        s->held = w.held;
        s->start = w.start;
        s->src.size = w.size;
        w.disk = NULL;
        w.held = NULL;
    }
    views = w.direct + w.changed;
    /* The decrypted disk comes from the UFS driver only. With it, a broken disk that is certainly another one does not matter. */
    w.failed = w.failed || (w.other && !views);
    /*
     * Writing to one of several that call themselves the same could write to the wrong one. Only one case is known to be the
     * same partition: a decrypted disk that shows the changed GUID, and one real partition of that size with the GUID asked for.
     * A disk that could not be looked at may hold another one.
     */
    if (writable && !w.failed && (views > 1 || (!views && w.plain > 1) ||
                                  (views && w.plain && (w.direct || w.plain > 1 || w.plain_size != w.view_size)))) {
        WVDLOG("the partition is there more than once");
        nt_close(&s->src);
        return WVD_EAMBIG;
    }
    /* Where there is a decrypted one, the encrypted one below it is never written instead. */
    if (!s->disk || s->start % BLOCK || (writable && (w.failed || (views && !w.best)))) {
        r = !w.failed && w.locked && (!s->disk || (views && !w.best)) ? WVD_EROFS : WVD_EIO;
        w.disk = s->disk;               /* only to say whether there was one: s has it, and closes it */
        say_why_not(&w);
        nt_close(&s->src);
        return r;
    }
    r = our_disk(s->disk, &host);
    if (!r)
        r = partition_join(s);
    if (r) {
        nt_close(&s->src);
        return r;
    }
    WVDLOG("partition of %llu bytes on %s disk", s->src.size, w.best ? "the decrypted" : "a");
    if (writable) {
        if (read_blocks(s, 0, s->bounce, BLOCK, BLOCK)) {
            nt_close(&s->src);
            return WVD_EIO;
        }
        s->direct = foreign(s->bounce) ? SL_FORCE_DIRECT_WRITE : 0;
    }
    *out = &s->src;
    return WVD_OK;
}

/* path in the file system fs on dev, which goes with the file; on failure it is closed. */
static int open_in(wvd_source *dev, const char *fs, PCUNICODE_STRING path, BOOLEAN writable, wvd_source **out)
{
    ULONG bytes = 0, room = path->Length / 2 * 3 + 1;
    char *utf8;
    int r = WVD_ENOMEM;

    utf8 = ExAllocatePool2(POOL_FLAG_NON_PAGED, room, WVD_POOL);
    if (utf8) {
        r = RtlUnicodeToUTF8N(utf8, room - 1, &bytes, path->Buffer, path->Length) == STATUS_SUCCESS
                ? wvd_fs_open_file(dev, fs, utf8, writable, out) : WVD_EINVAL;
        ExFreePoolWithTag(utf8, WVD_POOL);
    }
    if (r)
        dev->close(dev);
    return r;
}

/* Read only, on the disk and range of n */
static int open_beside(const nt_source *n, const char *fs, PCUNICODE_STRING path, wvd_source **out)
{
    nt_source *s = source_alloc(FALSE);
    int r;

    if (!s)
        return WVD_ENOMEM;
    ObReferenceObject(n->disk);
    s->disk = n->disk;
    if (n->held) {
        InterlockedIncrement(&n->held->refs);
        s->held = n->held;
    }
    s->start = n->start;
    s->src.size = n->src.size;
    r = partition_join(s);
    if (r) {
        nt_close(&s->src);
        return r;
    }
    return open_in(&s->src, fs, path, FALSE, out);
}

int source_open_on_partition(const GUID *part, const char *fs, PCUNICODE_STRING path, BOOLEAN writable, ULONG *host,
                             PDEVICE_OBJECT *disk, wvd_source **out)
{
    wvd_source *dev;
    int r = source_open_partition(part, writable, &dev);

    if (r)
        return r;
    r = host ? our_disk(((nt_source *)dev->ctx)->disk, host) : WVD_OK;
    if (r) {
        dev->close(dev);
        return r;
    }
    *disk = ((nt_source *)dev->ctx)->disk;
    if (!path->Length) {
        /* All of the partition is written: no file of it is open meanwhile, and none is made or removed. */
        if (writable && !partition_claim(((nt_source *)dev->ctx)->part)) {
            dev->close(dev);
            return WVD_EBUSY;
        }
        *out = dev;
        return WVD_OK;
    }
    return open_in(dev, fs, path, writable, out);
}
