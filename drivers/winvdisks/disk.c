/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The virtual disk: a PDO that disk.sys and classpnp use like one of a SCSI port driver, through storage
 * property queries and SRBs.
 *
 * Where the data is in place already, on a partition, the pages of the caller go to the disk below at once, on the
 * processor that asks. The rest goes to a thread, which does one after the other through a buffer: probing the pages again,
 * as a request of the I/O manager would, corrupts the state of those that belong to a paging read. The image belongs to who
 * holds queue_lock, or to the thread while slow is set.
 */
#include "drv.h"

#define VENDOR "ClassFun"             /* as in the INF; 8 characters */
#define PRODUCT "VIRTUAL DISK    "
#define REVISION "0.1 "

static const GUID bus_type_guid = { 0x8f0d3f5a, 0x2c1e, 0x4c57, { 0xa1, 0x0b, 0x4e, 0x93, 0x66, 0xd2, 0x70, 0x1b } };

static ULONG be16(const UCHAR *p) { return (ULONG)p[0] << 8 | p[1]; }
static ULONG be32(const UCHAR *p) { return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3]; }
static ULONGLONG be64(const UCHAR *p) { return (ULONGLONG)be32(p) << 32 | be32(p + 4); }
static void put_be32(UCHAR *p, ULONG v) { p[0] = (UCHAR)(v >> 24); p[1] = (UCHAR)(v >> 16); p[2] = (UCHAR)(v >> 8); p[3] = (UCHAR)v; }
static void put_be64(UCHAR *p, ULONGLONG v) { put_be32(p, (ULONG)(v >> 32)); put_be32(p + 4, (ULONG)v); }

/* ---- SRB completion ---- */

static void srb_done(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR srb_status, NTSTATUS status)
{
    srb->SrbStatus = srb_status;
    if (srb_status == SRB_STATUS_SUCCESS)
        srb->ScsiStatus = SCSISTAT_GOOD;
    wvd_complete(irp, status, NT_SUCCESS(status) ? srb->DataTransferLength : 0);
}

static void srb_ok(PIRP irp, PSCSI_REQUEST_BLOCK srb, ULONG transferred)
{
    srb->DataTransferLength = transferred;
    srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
}

/* CHECK CONDITION with fixed-format sense data */
static void srb_sense2(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR key, UCHAR asc, UCHAR ascq)
{
    UCHAR status = SRB_STATUS_ERROR;

    srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    srb->DataTransferLength = 0;
    if (srb->SenseInfoBuffer && !(srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE) &&
        srb->SenseInfoBufferLength >= RTL_SIZEOF_THROUGH_FIELD(SENSE_DATA, AdditionalSenseCodeQualifier)) {
        SENSE_DATA sense = { 0 };
        ULONG n = min(srb->SenseInfoBufferLength, (ULONG)sizeof(sense));

        sense.ErrorCode = SCSI_SENSE_ERRORCODE_FIXED_CURRENT;
        sense.SenseKey = key;
        sense.AdditionalSenseLength = sizeof(sense) - RTL_SIZEOF_THROUGH_FIELD(SENSE_DATA, AdditionalSenseLength);
        sense.AdditionalSenseCode = asc;
        sense.AdditionalSenseCodeQualifier = ascq;
        RtlCopyMemory(srb->SenseInfoBuffer, &sense, n);
        srb->SenseInfoBufferLength = (UCHAR)n;
        status |= SRB_STATUS_AUTOSENSE_VALID;
    }
    srb_done(irp, srb, status, STATUS_IO_DEVICE_ERROR);
}

static void srb_sense(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR key, UCHAR asc)
{
    srb_sense2(irp, srb, key, asc, 0);
}

static UCHAR *srb_buffer(PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    UCHAR *sys;

    if (!irp->MdlAddress)
        return srb->DataBuffer;
    sys = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
    return sys ? sys + ((UCHAR *)srb->DataBuffer - (UCHAR *)MmGetMdlVirtualAddress(irp->MdlAddress)) : NULL;
}

static void srb_data_in(PIRP irp, PSCSI_REQUEST_BLOCK srb, const UCHAR *data, ULONG len, ULONG alloc)
{
    UCHAR *buf = srb_buffer(irp, srb);
    ULONG n = min(min(len, alloc), srb->DataTransferLength);

    if (!buf && n) {
        srb_done(irp, srb, SRB_STATUS_ERROR, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    if (n)
        RtlCopyMemory(buf, data, n);
    srb_ok(irp, srb, n);
}

/* ---- SCSI commands ---- */

#define UNMAP_RANGES 256
#define COMPACT_AFTER (1ull << 30)      /* discarded bytes from which on the file is made smaller ... */
/* Windows says what it does not need any more by and by. What comes within this time after a run belongs to the same deletion. */
#define COMPACT_EAGER (5 * 60 * 10000000ull)
#define COMPACT_EAGER_AFTER (64ull << 20)
#define COMPACT_DELAY 3                 /* ... when nothing more was discarded for so many seconds */

static void scsi_inquiry(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    ULONG alloc = be16(cdb + 3), n = (ULONG)strlen(d->serial);
    UCHAR r[64] = { 0 };

    if (!(cdb[1] & 1)) {
        if (cdb[2])
            goto unsupported;
        r[0] = DIRECT_ACCESS_DEVICE;
        r[2] = 5;                       /* SPC-3 */
        r[3] = 2;
        r[4] = 36 - 5;
        RtlCopyMemory(r + 8, VENDOR, 8);
        RtlCopyMemory(r + 16, PRODUCT, 16);
        RtlCopyMemory(r + 32, REVISION, 4);
        srb_data_in(irp, srb, r, 36, alloc);
        return;
    }
    r[1] = cdb[2];
    switch (cdb[2]) {
    case 0x00:                          /* supported pages */
        r[3] = d->info.writable ? 5 : 3;
        r[5] = 0x80;
        r[6] = 0x83;
        r[7] = 0xB0;
        r[8] = 0xB2;
        srb_data_in(irp, srb, r, d->info.writable ? 9 : 7, alloc);
        return;
    case 0xB0:                          /* block limits: for UNMAP */
        if (!d->info.writable)
            break;
        r[3] = 0x3C;
        put_be32(r + 20, 0xFFFFFFFF);   /* blocks */
        put_be32(r + 24, UNMAP_RANGES);
        put_be32(r + 28, max(d->info.physical_sector_size, PAGE_SIZE) / d->info.sector_size);
        put_be32(r + 32, 0x80000000);   /* aligned to that from block 0 on */
        srb_data_in(irp, srb, r, 64, alloc);
        return;
    case 0xB2:                          /* logical block provisioning: UNMAP works, and what it leaves is not defined */
        if (!d->info.writable)
            break;
        r[3] = 4;
        r[5] = 0x80;
        srb_data_in(irp, srb, r, 8, alloc);
        return;
    case 0x80:                          /* serial number */
        r[3] = (UCHAR)n;
        RtlCopyMemory(r + 4, d->serial, n);
        srb_data_in(irp, srb, r, 4 + n, alloc);
        return;
    case 0x83:                          /* one T10 vendor ID descriptor */
        r[3] = (UCHAR)(12 + n);
        r[4] = 2;
        r[5] = 1;
        r[7] = (UCHAR)(8 + n);
        RtlCopyMemory(r + 8, VENDOR, 8);
        RtlCopyMemory(r + 16, d->serial, n);
        srb_data_in(irp, srb, r, 16 + n, alloc);
        return;
    }
unsupported:
    srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB);
}

static void scsi_mode_sense(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb, BOOLEAN ten)
{
    const UCHAR *cdb = srb->Cdb;
    UCHAR page = cdb[2] & 0x3F, r[32] = { 0 };
    ULONG n = ten ? 8 : 4, alloc = ten ? be16(cdb + 7) : cdb[4];

    if (page == MODE_PAGE_CACHING || page == MODE_SENSE_RETURN_ALL) {
        r[n] = MODE_PAGE_CACHING;
        r[n + 1] = 0x12;
        /* A write cache: Windows flushes it. Asked what can be changed (page control 1): nothing. */
        r[n + 2] = d->info.writable && cdb[2] >> 6 != 1 ? 4 : 0;
        n += 20;
    } else if (page) {
        srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB);
        return;
    }
    r[ten ? 1 : 0] = (UCHAR)(n - (ten ? 2 : 1));
    r[ten ? 3 : 2] = d->info.writable ? 0x10 : 0x80;    /* FUA works, or write protected */
    srb_data_in(irp, srb, r, n, alloc);
}

static void drain(disk_dev *d);

/*
 * There is no space left for what Windows writes. Going on would leave a disk behind that has some of the later writes and not this
 * one, so none is taken any more. What was written before goes to the disk. If Windows runs from this disk, or pages to it, it cannot
 * go on either: stop it now, while the disk is in order, and not when it finds out by itself.
 */
static void lock_disk(disk_dev *d, ULONGLONG offset)
{
    KIRQL irql;
    int r;

    KeAcquireSpinLock(&d->queue_lock, &irql);
    d->info.writable = FALSE;
    KeReleaseSpinLock(&d->queue_lock, irql);
    drain(d);
    r = wvd_flush(d->img);
    WVDLOG("disk %lu: no space for a write at %llu, now read only (flush: %s)", d->id, offset, wvd_strerror(r));
    if (d->boot || d->paging > 0)
        KeBugCheckEx(WVD_BUGCHECK_NO_SPACE, d->id, (ULONG_PTR)offset, (ULONG_PTR)d->info.size, (ULONG_PTR)(LONG_PTR)r);
}

static void scsi_error(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb, const char *what, ULONGLONG offset, int r)
{
    WVDLOG("disk %lu: %s at %llu: %s", d->id, what, offset, wvd_strerror(r));
    if (r == WVD_ENOSPC && d->info.writable)
        lock_disk(d, offset);
    if (r == WVD_ENOSPC)                /* thin provisioning: STATUS_DISK_FULL */
        srb_sense2(irp, srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT, 0x07);
    else if (r == WVD_EROFS)
        srb_sense(irp, srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT);
    else
        srb_sense(irp, srb, SCSI_SENSE_MEDIUM_ERROR, *what == 'r' ? 0x11 : 0x0C);
}

/* ---- requests that go straight to the disk below ---- */

#define PIECES 16

typedef struct fast_job {
    disk_dev *d;
    PIRP irp;
    PSCSI_REQUEST_BLOCK srb;
    ULONG len;
    LONG left;
    LONG failed;                        /* the first bad status */
    BOOLEAN write;
} fast_job;

/* The requests in the disk below end. Then nothing uses what the image said about its places. */
static void drain(disk_dev *d)
{
    for (;;) {
        KIRQL irql;
        LONG n;

        KeAcquireSpinLock(&d->queue_lock, &irql);
        n = d->inflight;
        KeReleaseSpinLock(&d->queue_lock, irql);
        if (!n)
            break;
        KeWaitForSingleObject(&d->idle, Executive, KernelMode, FALSE, NULL);
    }
}

static IO_COMPLETION_ROUTINE fast_done;
static NTSTATUS fast_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    fast_job *j = ctx;
    disk_dev *d = j->d;
    KIRQL irql;

    UNREFERENCED_PARAMETER(dev);
    if (!NT_SUCCESS(irp->IoStatus.Status))
        InterlockedCompareExchange(&j->failed, irp->IoStatus.Status, 0);
    else if (irp->IoStatus.Information != MmGetMdlByteCount(irp->MdlAddress))
        InterlockedCompareExchange(&j->failed, STATUS_IO_DEVICE_ERROR, 0);
    source_release(irp);
    if (InterlockedDecrement(&j->left))
        return STATUS_MORE_PROCESSING_REQUIRED;
    if (j->failed) {
        WVDLOG("disk %lu: a request of %lu bytes: %#lx", d->id, j->len, j->failed);
        srb_sense(j->irp, j->srb, SCSI_SENSE_MEDIUM_ERROR, j->write ? 0x0C : 0x11);
    } else {
        srb_ok(j->irp, j->srb, j->len);
    }
    ExFreePoolWithTag(j, WVD_POOL);
    KeAcquireSpinLock(&d->queue_lock, &irql);
    if (!--d->inflight)
        KeSetEvent(&d->idle, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&d->queue_lock, irql);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* FALSE: nothing was done, and the thread has to do it. thread: this is the thread, which has the image. */
static BOOLEAN fast_rw(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb, BOOLEAN write, BOOLEAN through, ULONGLONG offset, ULONG len,
                       BOOLEAN thread)
{
    struct { PIRP irp; PDEVICE_OBJECT dev; } p[PIECES];
    ULONG n = 0, done = 0;
    fast_job *j;
    KIRQL irql = PASSIVE_LEVEL;

    if (!irp->MdlAddress || !len)
        return FALSE;
    j = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*j), WVD_POOL);
    if (!j)
        return FALSE;
    if (!thread)
        KeAcquireSpinLock(&d->queue_lock, &irql);
    if (write && (d->halted & HALT_SHUTDOWN))
        through = TRUE;                 /* no flush may follow: each write is on the disk when it ends */
    /* Under the lock: a full volume may have locked the disk since try_now looked. Writes pass nothing but reads that waits. */
    while (done < len && !(through && d->unflushed) &&
           (thread || (!d->slow && !d->stopping && !d->info.heavy && (!write || (d->info.writable && !d->barriers))))) {
        wvd_extent e;
        wvd_source *src;
        ULONGLONG at, size;

        if (n == PIECES || (write ? wvd_map_write(d->img, offset + done, len - done, &e) : wvd_map(d->img, offset + done, len - done, &e)) ||
            e.type != WVD_EXT_DATA)
            break;
        src = e.source;
        at = e.offset;
        size = e.length;
        while (src->place && size) {
            wvd_source *below = NULL;
            ULONGLONG there = 0;

            if (src->place(src, at, &size, &below, &there))
                size = 0;
            src = size ? below : src;
            at = there;
        }
        if (!size)
            break;
        /* The thread of the disk ends only after a drain. */
        p[n].irp = source_prepare(src, write, through, at, irp->MdlAddress, (UCHAR *)srb->DataBuffer + done, (ULONG)size, d->thread,
                                  fast_done, j, &p[n].dev);
        if (!p[n].irp)
            break;
        n++;
        done += (ULONG)size;
    }
    if (done < len) {
        if (!thread)
            KeReleaseSpinLock(&d->queue_lock, irql);
        while (n)
            source_release(p[--n].irp);
        ExFreePoolWithTag(j, WVD_POOL);
        return FALSE;
    }
    j->d = d;
    j->irp = irp;
    j->srb = srb;
    j->len = len;
    j->write = write;
    j->left = (LONG)n;
    if (thread)
        KeAcquireSpinLock(&d->queue_lock, &irql);
    else
        IoMarkIrpPending(irp);
    d->inflight++;
    KeReleaseSpinLock(&d->queue_lock, irql);
    for (ULONG i = 0; i < n; i++)
        IoCallDriver(p[i].dev, p[i].irp);
    return TRUE;
}

/* While the disk is stopped or powered down, or Windows shuts down, the thread starts nothing by itself. Requests still go through. */
static void set_halted(disk_dev *d, ULONG why, BOOLEAN halted)
{
    KIRQL irql;
    BOOLEAN go;

    KeAcquireSpinLock(&d->queue_lock, &irql);
    d->halted = halted ? d->halted | why : d->halted & ~why;
    go = !d->halted;
    KeReleaseSpinLock(&d->queue_lock, irql);
    if (go)                             /* it may have something left to do */
        KeReleaseSemaphore(&d->wake, IO_NO_INCREMENT, 1, FALSE);
}

static void scsi_flush(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    int r;

    if (srb->Function == SRB_FUNCTION_SHUTDOWN)
        set_halted(d, HALT_SHUTDOWN, TRUE);
    drain(d);
    /* The disk that Windows runs from is never detached: after a shutdown, each flush leaves the image closed. */
    r = d->halted & HALT_SHUTDOWN ? wvd_settle(d->img) : wvd_flush(d->img);
    if (!r)
        d->unflushed = FALSE;

    if (r)
        scsi_error(d, irp, srb, "flush", 0, r);
    else
        srb_ok(irp, srb, 0);
}

/* The bytes that a READ or WRITE is about; FALSE: they are not on the disk, or more than fits the buffer */
static BOOLEAN rw_range(const disk_dev *d, const SCSI_REQUEST_BLOCK *srb, ULONGLONG *offset, ULONGLONG *len)
{
    const UCHAR *cdb = srb->Cdb;
    ULONG bs = d->info.sector_size;
    ULONGLONG lba, blocks, last = d->info.size / bs;

    switch (cdb[0]) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
        lba = (ULONGLONG)(cdb[1] & 0x1F) << 16 | be16(cdb + 2);
        blocks = cdb[4] ? cdb[4] : 256;
        break;
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        lba = be32(cdb + 2);
        blocks = be16(cdb + 7);
        break;
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
        lba = be32(cdb + 2);
        blocks = be32(cdb + 6);
        break;
    default:
        lba = be64(cdb + 2);
        blocks = be32(cdb + 10);
        break;
    }
    if (lba > last || blocks > last - lba)
        return FALSE;
    *len = blocks * bs;
    *offset = lba * bs;
    return *len <= srb->DataTransferLength;
}

/* On the processor of the caller, at up to DISPATCH_LEVEL. FALSE: for the thread, also what is wrong with it */
static BOOLEAN try_now(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    ULONGLONG offset, len;
    BOOLEAN write;

    switch (cdb[0]) {
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
        write = FALSE;
        break;
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        write = TRUE;
        break;
    default:
        return FALSE;
    }
    return !srb->Lun && !srb->TargetId && !srb->PathId && (!write || d->info.writable) && rw_range(d, srb, &offset, &len) &&
           len <= MAXLONG && fast_rw(d, irp, srb, write, write && (cdb[1] & 8), offset, (ULONG)len, FALSE);
}

static void scsi_rw(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb, BOOLEAN write)
{
    const UCHAR *cdb = srb->Cdb;
    ULONGLONG offset, len;
    UCHAR *buf;

    if (!rw_range(d, srb, &offset, &len)) {
        srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK);
        return;
    }
    if (len <= MAXLONG && fast_rw(d, irp, srb, write, write && cdb[0] != SCSIOP_WRITE6 && (cdb[1] & 8), offset, (ULONG)len, TRUE))
        return;
    if (write) {
        drain(d);
        d->unflushed = TRUE;
    }
    buf = len ? srb_buffer(irp, srb) : NULL;
    if (len && !buf) {
        srb_done(irp, srb, SRB_STATUS_ERROR, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    for (ULONGLONG done = 0; done < len;) {
        ULONG n = (ULONG)min(len - done, WVD_MAX_TRANSFER);
        int r;

        if (write)
            RtlCopyMemory(d->buffer, buf + done, n);
        r = write ? wvd_write(d->img, offset + done, d->buffer, n) : wvd_read(d->img, offset + done, d->buffer, n);
        if (r) {
            scsi_error(d, irp, srb, write ? "write" : "read", offset + done, r);
            return;
        }
        if (!write)
            RtlCopyMemory(buf + done, d->buffer, n);
        done += n;
    }
    /* FUA, or behind a shutdown, where no flush may follow */
    if (write && ((d->halted & HALT_SHUTDOWN) || (cdb[0] != SCSIOP_WRITE6 && (cdb[1] & 8)))) {
        int r = d->halted & HALT_SHUTDOWN ? wvd_settle(d->img) : wvd_flush(d->img);

        if (r) {
            scsi_error(d, irp, srb, "flush", offset, r);
            return;
        }
        d->unflushed = FALSE;
    }
    srb_ok(irp, srb, (ULONG)len);
}

static void scsi_unmap(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    ULONG len = min(srb->DataTransferLength, (ULONG)be16(srb->Cdb + 7)), bs = d->info.sector_size, n;
    ULONGLONG blocks = d->info.size / bs;
    const UCHAR *p = len ? srb_buffer(irp, srb) : NULL;

    if (!len) {
        srb_ok(irp, srb, 0);
        return;
    }
    if (!p) {
        srb_done(irp, srb, SRB_STATUS_ERROR, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    n = len >= 8 ? be16(p + 2) / 16 : 0;
    if (len < 8 || n > UNMAP_RANGES || 8 + n * 16 > len) {
        srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB);
        return;
    }
    for (ULONG i = 0; i < n; i++) {     /* all of it is right, or nothing is done */
        ULONGLONG lba = be64(p + 8 + i * 16);

        if (lba > blocks || be32(p + 16 + i * 16) > blocks - lba) {
            srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK);
            return;
        }
    }
    drain(d);                           /* writes in the disk below might come after it, to the same place */
    for (ULONG i = 0; i < n; i++) {
        ULONGLONG at = be64(p + 8 + i * 16) * bs, size = (ULONGLONG)be32(p + 16 + i * 16) * bs;
        int r = size ? wvd_discard(d->img, at, size) : WVD_OK;

        if (r) {
            scsi_error(d, irp, srb, "unmap", at, r);
            return;
        }
    }
    srb_ok(irp, srb, len);
}

/* Read it through, as a READ would. Comparing with data of the caller (BYTCHK) is not done. */
static void scsi_verify(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    BOOLEAN wide = cdb[0] == SCSIOP_VERIFY16;
    ULONGLONG lba = wide ? be64(cdb + 2) : be32(cdb + 2), blocks = wide ? be32(cdb + 10) : be16(cdb + 7);
    ULONG bs = d->info.sector_size;
    ULONGLONG last = d->info.size / bs;

    if (cdb[1] & 6) {
        srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB);
        return;
    }
    if (lba > last || blocks > last - lba) {
        srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK);
        return;
    }
    for (ULONGLONG done = 0; done < blocks * bs;) {
        ULONG n = (ULONG)min(blocks * bs - done, WVD_MAX_TRANSFER);
        int r = wvd_read(d->img, lba * bs + done, d->buffer, n);

        if (r) {
            scsi_error(d, irp, srb, "read", lba * bs + done, r);
            return;
        }
        done += n;
    }
    srb_ok(irp, srb, 0);
}

static void execute_scsi(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    ULONGLONG last = d->info.size / d->info.sector_size - 1;
    UCHAR r[32] = { 0 };

    if (srb->Lun || srb->TargetId || srb->PathId) {
        srb_done(irp, srb, SRB_STATUS_NO_DEVICE, STATUS_NO_SUCH_DEVICE);
        return;
    }
    switch (cdb[0]) {
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_MEDIUM_REMOVAL:
        srb_ok(irp, srb, 0);
        return;
    case SCSIOP_VERIFY:
    case SCSIOP_VERIFY16:
        scsi_verify(d, irp, srb);
        return;
    case SCSIOP_START_STOP_UNIT: {
        /* Without a power condition the START bit says it; with one, only ACTIVE (1) is started. */
        BOOLEAN stop = cdb[4] >> 4 ? cdb[4] >> 4 != 1 : !(cdb[4] & 1);

        set_halted(d, HALT_UNIT, stop);
        if (stop)
            scsi_flush(d, irp, srb);    /* what was written is on the disk when it has stopped */
        else
            srb_ok(irp, srb, 0);
        return;
    }
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_SYNCHRONIZE_CACHE16:
        scsi_flush(d, irp, srb);
        return;
    case SCSIOP_INQUIRY:
        scsi_inquiry(d, irp, srb);
        return;
    case SCSIOP_READ_CAPACITY:
        put_be32(r, last > 0xFFFFFFFF ? 0xFFFFFFFF : (ULONG)last);
        put_be32(r + 4, d->info.sector_size);
        srb_data_in(irp, srb, r, 8, 8);
        return;
    case SCSIOP_SERVICE_ACTION_IN16:
        if ((cdb[1] & 0x1F) != SERVICE_ACTION_READ_CAPACITY16)
            break;
        put_be64(r, last);
        put_be32(r + 8, d->info.sector_size);
        for (ULONG s = d->info.sector_size; s < d->info.physical_sector_size; s *= 2)
            r[13]++;                    /* logical blocks per physical block, as an exponent */
        r[14] = d->info.writable ? 0x80 : 0;    /* there is UNMAP */
        srb_data_in(irp, srb, r, 32, be32(cdb + 10));
        return;
    case SCSIOP_MODE_SENSE:
        scsi_mode_sense(d, irp, srb, FALSE);
        return;
    case SCSIOP_MODE_SENSE10:
        scsi_mode_sense(d, irp, srb, TRUE);
        return;
    case SCSIOP_REPORT_LUNS:
        put_be32(r, 8);                 /* one LUN, number 0 */
        srb_data_in(irp, srb, r, 16, be32(cdb + 6));
        return;
    case SCSIOP_READ6:
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
        scsi_rw(d, irp, srb, FALSE);
        return;
    case SCSIOP_UNMAP:
        if (d->info.writable)
            scsi_unmap(d, irp, srb);
        else
            srb_sense(irp, srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT);
        return;
    case SCSIOP_WRITE6:
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        if (d->info.writable)
            scsi_rw(d, irp, srb, TRUE);
        else
            srb_sense(irp, srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT);
        return;
    }
    srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_COMMAND);
}

/* ---- the queue and its thread ---- */

static KSTART_ROUTINE disk_thread;
/* A piece of the work of making the image smaller, when nobody waits. */
static void compact(disk_dev *d)
{
    BOOLEAN stop;
    KIRQL irql;
    PIRP irp;
    bool more;
    int r;

    KeAcquireSpinLock(&d->queue_lock, &irql);
    d->slow = TRUE;
    stop = d->stopping || d->halted;
    KeReleaseSpinLock(&d->queue_lock, irql);
    if (!stop) {
        drain(d);
        /* Again: the disk may have been powered down or stopped meanwhile. From here on a power-down waits for us. */
        KeAcquireSpinLock(&d->queue_lock, &irql);
        stop = d->stopping || d->halted;
        d->stepping = !stop;
        KeReleaseSpinLock(&d->queue_lock, irql);
    }
    if (!stop) {
        if (!d->compacting)
            WVDLOG("disk %lu: %llu MiB discarded, making the image smaller", d->id, wvd_discarded(d->img) >> 20);
        d->unflushed = TRUE;
        r = wvd_compact(d->img, &more);
        d->compacting = more;
        /* After an error, not again before more is discarded. An image that takes no writes any more gets no more. */
        d->refused = r ? wvd_discarded(d->img) : 0;
        if (r)
            WVDLOG("disk %lu: the image stays as large as it is: %s", d->id, wvd_strerror(r));
        else if (!more)
            WVDLOG("disk %lu: the image has %llu MiB now", d->id, d->src->size >> 20);
        if (!more)
            d->eager = KeQueryInterruptTime() + COMPACT_EAGER;
    }
    KeAcquireSpinLock(&d->queue_lock, &irql);
    d->slow = FALSE;
    d->stepping = FALSE;
    irp = d->power_irp;
    d->power_irp = NULL;
    KeReleaseSpinLock(&d->queue_lock, irql);
    if (irp)
        wvd_complete(irp, STATUS_SUCCESS, 0);
}

static BOOLEAN compact_wanted(disk_dev *d)
{
    d->discarded = wvd_discarded(d->img);
    return !d->halted && d->info.writable &&
           (d->compacting || (d->discarded > d->refused && (d->discarded >= COMPACT_AFTER ||
                              (d->discarded >= COMPACT_EAGER_AFTER && KeQueryInterruptTime() < d->eager))));
}

/* All but a READ: what comes later must not write before it is done, as it may be a flush, an UNMAP or a write of the same. */
static BOOLEAN is_barrier(const SCSI_REQUEST_BLOCK *srb)
{
    return srb->Function != SRB_FUNCTION_EXECUTE_SCSI || (srb->Cdb[0] != SCSIOP_READ6 && srb->Cdb[0] != SCSIOP_READ &&
                                                          srb->Cdb[0] != SCSIOP_READ12 && srb->Cdb[0] != SCSIOP_READ16);
}

static VOID disk_thread(PVOID ctx)
{
    LARGE_INTEGER delay;
    disk_dev *d = ctx;

    for (;;) {
        PLIST_ENTRY e = NULL;
        BOOLEAN stop;
        KIRQL irql;
        PIRP irp = NULL;
        PSCSI_REQUEST_BLOCK srb;

        delay.QuadPart = d->compacting ? 0 : -(LONGLONG)COMPACT_DELAY * 10000000;
        if (KeWaitForSingleObject(&d->wake, Executive, KernelMode, FALSE,
                                  compact_wanted(d) ? &delay : NULL) == STATUS_TIMEOUT) {
            compact(d);
            continue;
        }
        KeAcquireSpinLock(&d->queue_lock, &irql);
        if (!IsListEmpty(&d->queue)) {
            e = RemoveHeadList(&d->queue);
            irp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
            if (is_barrier(IoGetCurrentIrpStackLocation(irp)->Parameters.Scsi.Srb))
                d->barriers--;          /* slow holds writes back from here on */
        }
        d->slow = e != NULL;
        stop = d->stopping;
        KeReleaseSpinLock(&d->queue_lock, irql);
        if (!e) {
            if (stop) {
                drain(d);
                break;
            }
            continue;
        }
        srb = IoGetCurrentIrpStackLocation(irp)->Parameters.Scsi.Srb;
        if (srb->Function == SRB_FUNCTION_EXECUTE_SCSI) {
            execute_scsi(d, irp, srb);
        } else if (srb->Function == SRB_FUNCTION_FLUSH || srb->Function == SRB_FUNCTION_SHUTDOWN) {
            scsi_flush(d, irp, srb);
        } else {                        /* a reset, or emptying the queue: all that was before is done now */
            drain(d);
            srb_ok(irp, srb, 0);
        }
        KeAcquireSpinLock(&d->queue_lock, &irql);
        d->slow = FALSE;
        KeReleaseSpinLock(&d->queue_lock, irql);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS queue_srb(disk_dev *d, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    BOOLEAN stopping;
    KIRQL irql;

    KeAcquireSpinLock(&d->queue_lock, &irql);
    stopping = d->stopping;
    if (!stopping) {
        IoMarkIrpPending(irp);
        InsertTailList(&d->queue, &irp->Tail.Overlay.ListEntry);
        if (is_barrier(srb))
            d->barriers++;
    }
    KeReleaseSpinLock(&d->queue_lock, irql);
    if (stopping) {
        srb_done(irp, srb, SRB_STATUS_NO_DEVICE, STATUS_NO_SUCH_DEVICE);
        return STATUS_NO_SUCH_DEVICE;
    }
    KeReleaseSemaphore(&d->wake, IO_NO_INCREMENT, 1, FALSE);
    return STATUS_PENDING;
}

static NTSTATUS disk_scsi(disk_dev *d, PIRP irp)
{
    PSCSI_REQUEST_BLOCK srb = IoGetCurrentIrpStackLocation(irp)->Parameters.Scsi.Srb;

    switch (srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        if (try_now(d, irp, srb))
            return STATUS_PENDING;
        /* fall through */
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
    /* Nothing is aborted. These are done when what was queued before them has ended, so nothing of that is left. */
    case SRB_FUNCTION_FLUSH_QUEUE:
    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        return queue_srb(d, irp, srb);
    case SRB_FUNCTION_CLAIM_DEVICE:
        srb->DataBuffer = d->self;
        srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    case SRB_FUNCTION_RELEASE_DEVICE:
    case SRB_FUNCTION_RELEASE_QUEUE:    /* it is never frozen */
    /* classpnp locks around a change of power. Nothing is held back: the disk answers in every power state. */
    case SRB_FUNCTION_LOCK_QUEUE:
    case SRB_FUNCTION_UNLOCK_QUEUE:
    case SRB_FUNCTION_ATTACH_DEVICE:
        srb_ok(irp, srb, 0);
        return STATUS_SUCCESS;
    default:
        srb_done(irp, srb, SRB_STATUS_INVALID_REQUEST, STATUS_INVALID_DEVICE_REQUEST);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

/* ---- storage property queries ---- */

static NTSTATUS query_property(disk_dev *d, PIRP irp, PIO_STACK_LOCATION sp)
{
    PSTORAGE_PROPERTY_QUERY q = irp->AssociatedIrp.SystemBuffer;
    ULONG out = sp->Parameters.DeviceIoControl.OutputBufferLength, n;
    union {
        STORAGE_ADAPTER_DESCRIPTOR adapter;
        struct {
            STORAGE_DEVICE_DESCRIPTOR d;
            CHAR vendor[9], product[17], revision[5], serial[12];
        } device;
    } r = { 0 };

    if (sp->Parameters.DeviceIoControl.InputBufferLength < (ULONG)FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters))
        return wvd_complete(irp, STATUS_INVALID_PARAMETER, 0);
    if ((q->PropertyId != StorageDeviceProperty && q->PropertyId != StorageAdapterProperty) ||
        (q->QueryType != PropertyStandardQuery && q->QueryType != PropertyExistsQuery))
        return wvd_complete(irp, STATUS_NOT_SUPPORTED, 0);
    if (q->QueryType == PropertyExistsQuery)
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    if (q->PropertyId == StorageDeviceProperty) {
        n = sizeof(r.device);
        r.device.d.Version = sizeof(r.device.d);
        r.device.d.Size = n;
        r.device.d.DeviceType = DIRECT_ACCESS_DEVICE;
        r.device.d.BusType = BusTypeScsi;
        r.device.d.VendorIdOffset = (ULONG)((UCHAR *)r.device.vendor - (UCHAR *)&r);
        r.device.d.ProductIdOffset = (ULONG)((UCHAR *)r.device.product - (UCHAR *)&r);
        r.device.d.ProductRevisionOffset = (ULONG)((UCHAR *)r.device.revision - (UCHAR *)&r);
        r.device.d.SerialNumberOffset = (ULONG)((UCHAR *)r.device.serial - (UCHAR *)&r);
        RtlCopyMemory(r.device.vendor, VENDOR, sizeof(r.device.vendor));
        RtlCopyMemory(r.device.product, PRODUCT, sizeof(r.device.product));
        RtlCopyMemory(r.device.revision, REVISION, sizeof(r.device.revision));
        RtlCopyMemory(r.device.serial, d->serial, sizeof(r.device.serial));
    } else {
        n = sizeof(r.adapter);
        r.adapter.Version = r.adapter.Size = n;
        r.adapter.MaximumTransferLength = WVD_MAX_TRANSFER;
        r.adapter.MaximumPhysicalPages = WVD_MAX_TRANSFER / PAGE_SIZE + 1;
        r.adapter.BusType = BusTypeScsi;
        r.adapter.BusMajorVersion = 2;
        r.adapter.SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
        r.adapter.AddressType = STORAGE_ADDRESS_TYPE_BTL8;
    }
    n = min(n, out);
    RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, &r, n);
    return wvd_complete(irp, STATUS_SUCCESS, n);
}

static NTSTATUS disk_ioctl(disk_dev *d, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_STORAGE_QUERY_PROPERTY:
        return query_property(d, irp, sp);
    case IOCTL_SCSI_GET_ADDRESS: {
        SCSI_ADDRESS a = { sizeof(a) };

        if (sp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(a))
            return wvd_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        *(PSCSI_ADDRESS)irp->AssociatedIrp.SystemBuffer = a;
        return wvd_complete(irp, STATUS_SUCCESS, sizeof(a));
    }
    default:
        return wvd_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* ---- attach, detach, teardown ---- */

static disk_dev *find_disk(ULONG id);

/*
 * The disk that the image is on, referenced: any device of its stack. NULL: the image is a file on a volume that is on no disk of
 * ours; which disks such a volume has is not known here. It stays the same as long as the image is open.
 */
static PDEVICE_OBJECT disk_below(disk_dev *d)
{
    PDEVICE_OBJECT disk = d->below;
    disk_dev *host;

    if (disk) {
        ObReferenceObject(disk);
        return disk;
    }
    ExAcquireFastMutex(&g.lock);
    host = d->host ? find_disk(d->host) : NULL;
    if (host) {
        disk = host->self;
        ObReferenceObject(disk);
    }
    ExReleaseFastMutex(&g.lock);
    return disk;
}

/*
 * What Windows says about the use of a disk of ours holds for the disk that the image is on, and for our bus: each gets every
 * notification, or, when one of them refuses, none. The counters also serve when an image goes that Windows has not withdrawn
 * anything from. Two notifications may come at once: one from the PnP manager, and one from a disk of ours that has its image here.
 */
static NTSTATUS disk_usage(disk_dev *d, DEVICE_USAGE_NOTIFICATION_TYPE type, BOOLEAN in_path)
{
    PDEVICE_OBJECT disk, bus = NULL;
    NTSTATUS status = STATUS_SUCCESS, second = STATUS_SUCCESS;
    BOOLEAN valid;

    /* It counts from before the devices below are asked, so that nobody takes the disk away in the meantime. */
    ExAcquireFastMutex(&g.lock);
    valid = in_path ? !d->missing && !d->leaving && !d->ended : d->told[type] > 0;
    if (valid && in_path)
        d->paging++;
    else if (valid)
        d->told[type]--;
    if (valid && g.bus) {
        bus = g.bus->self;
        ObReferenceObject(bus);
    }
    ExReleaseFastMutex(&g.lock);
    if (!valid)                         /* a withdrawal of what was never said, or refused, is none */
        return in_path ? STATUS_DELETE_PENDING : STATUS_SUCCESS;

    disk = disk_below(d);
    if (disk)
        status = send_usage(disk, type, in_path);
    if (bus && (NT_SUCCESS(status) || !in_path)) {
        second = send_usage(bus, type, in_path);
        if (!NT_SUCCESS(second) && in_path && disk) {
            NTSTATUS undone = send_usage(disk, type, FALSE);

            if (!NT_SUCCESS(undone))
                WVDLOG("disk %lu: usage %d could not be withdrawn: %#lx", d->id, type, undone);
        }
    }
    if (NT_SUCCESS(status))
        status = second;
    if (!NT_SUCCESS(status))
        WVDLOG("disk %lu: usage %d, %d: %#lx from below", d->id, type, in_path, status);

    ExAcquireFastMutex(&g.lock);
    if (in_path && NT_SUCCESS(status))
        d->told[type]++;
    else
        d->paging--;
    ExReleaseFastMutex(&g.lock);
    if (disk)
        ObDereferenceObject(disk);
    if (bus)
        ObDereferenceObject(bus);
    return in_path ? status : STATUS_SUCCESS;   /* a withdrawal must not fail */
}

/*
 * What has to be awake as long as our disk is: the disk that the image is on. The power manager then turns it off after ours, and
 * on before it. Without that it was off in a shutdown when the last reads of files on our disk came, and those never ended.
 */
static NTSTATUS power_relations(disk_dev *d, PIRP irp)
{
    PDEVICE_RELATIONS old = (PDEVICE_RELATIONS)irp->IoStatus.Information, rel;
    PDEVICE_OBJECT disk = disk_below(d), needed;
    ULONG had = old ? old->Count : 0;

    if (!disk)
        return irp->IoStatus.Status;
    needed = IoGetDeviceAttachmentBaseRef(disk);        /* the PDO */
    ObDereferenceObject(disk);
    rel = ExAllocatePool2(POOL_FLAG_PAGED, FIELD_OFFSET(DEVICE_RELATIONS, Objects) + ((SIZE_T)had + 1) * sizeof(PDEVICE_OBJECT),
                          WVD_POOL);
    if (!rel) {
        ObDereferenceObject(needed);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (ULONG i = 0; i < had; i++)
        rel->Objects[rel->Count++] = old->Objects[i];
    rel->Objects[rel->Count++] = needed;
    if (old)
        ExFreePool(old);
    irp->IoStatus.Information = (ULONG_PTR)rel;
    return STATUS_SUCCESS;
}

/*
 * Nothing sends requests any more: all but the device object goes. A disk that is missing stays on the list until its image is
 * closed. The last flush: WVD_*
 */
static int disk_end(disk_dev *d)
{
    KIRQL irql;
    int r = WVD_OK;

    if (d->thread) {
        KeAcquireSpinLock(&d->queue_lock, &irql);
        d->stopping = TRUE;
        KeReleaseSpinLock(&d->queue_lock, irql);
        KeReleaseSemaphore(&d->wake, IO_NO_INCREMENT, 1, FALSE);
        KeWaitForSingleObject(d->thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(d->thread);
    }
    if (d->buffer)
        ExFreePoolWithTag(d->buffer, WVD_POOL);
    if (d->img) {
        r = wvd_settle(d->img);         /* close would write the rest, too, but nobody gets its errors */
        if (r)
            WVDLOG("disk %lu: last flush: %s", d->id, wvd_strerror(r));
    }
    wvd_close(d->img);
    for (ULONG type = 0; d->src && type < ARRAYSIZE(d->told); type++)
        while (d->told[type] > 0)
            (void)disk_usage(d, type, FALSE);
    if (d->src)
        d->src->close(d->src);
    if (d->missing) {
        ExAcquireFastMutex(&g.lock);
        RemoveEntryList(&d->link);
        if (d->waiter) {                /* under the lock: it gives up only with it */
            d->waiter->result = r;
            KeSetEvent(&d->waiter->done, IO_NO_INCREMENT, FALSE);
        } else {                        /* nobody waits any more: kept for the next one who asks */
            WVDLOG("disk %lu: closed: %s", d->id, wvd_strerror(r));
            g.late[g.lates % ARRAYSIZE(g.late)].id = d->id;
            g.late[g.lates++ % ARRAYSIZE(g.late)].result = r;
        }
        ExReleaseFastMutex(&g.lock);
    }
    return r;
}

/* One that the PnP manager does not know */
static int disk_destroy(disk_dev *d)
{
    int r = disk_end(d);

    IoDeleteDevice(d->self);
    return r;
}

/* g.lock: the one that is not detached with this id */
static disk_dev *find_disk(ULONG id)
{
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink) {
        disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

        if (d->id == id && !d->missing && !d->leaving)
            return d;
    }
    return NULL;
}

/* g.lock: is the image of another disk, or a parent of it, still open on this one? */
static BOOLEAN carries(ULONG id)
{
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink) {
        disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

        if (d->host == id || (d->id == id && d->parents))
            return TRUE;
    }
    return FALSE;
}

BOOLEAN disk_hold(ULONG id)
{
    disk_dev *d;

    ExAcquireFastMutex(&g.lock);
    d = find_disk(id);
    if (d)
        d->parents++;
    ExReleaseFastMutex(&g.lock);
    return d != NULL;
}

void disk_let_go(ULONG id)
{
    ExAcquireFastMutex(&g.lock);
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink) {
        disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

        if (d->id == id)                /* it may have been pulled out since */
            d->parents--;
    }
    ExReleaseFastMutex(&g.lock);
}

/* May an image on that disk be opened? With g.changing, that stays so. */
BOOLEAN disk_stays(ULONG id)
{
    BOOLEAN yes;

    ExAcquireFastMutex(&g.lock);
    yes = find_disk(id) != NULL;
    ExReleaseFastMutex(&g.lock);
    return yes;
}

int disk_attach(wvd_source *src, const WVD_ATTACH *a, BOOLEAN boot, ULONG host, PDEVICE_OBJECT below, ULONG *id)
{
    OBJECT_ATTRIBUTES oa = RTL_CONSTANT_OBJECT_ATTRIBUTES(NULL, OBJ_KERNEL_HANDLE);
    wvd_options opts = { .format = a->Format, .writable = a->Flags & WVD_ATTACH_WRITABLE, .open_parent = source_open_parent,
                         .ctx = (void *)a };
    PDEVICE_OBJECT pdo;
    disk_dev *d;
    HANDLE thread;
    NTSTATUS status;
    int r;

    /* A PDO needs a name. */
    status = IoCreateDevice(g.driver, sizeof(*d), NULL, FILE_DEVICE_MASS_STORAGE,
                            FILE_AUTOGENERATED_DEVICE_NAME | FILE_DEVICE_SECURE_OPEN, FALSE, &pdo);
    if (!NT_SUCCESS(status))
        return WVD_ENOMEM;
    pdo->Flags |= DO_DIRECT_IO;
    d = pdo->DeviceExtension;
    d->kind = KIND_DISK;
    d->self = pdo;
    d->id = (ULONG)InterlockedIncrement(&g.last_id);
    RtlStringCbPrintfA(d->serial, sizeof(d->serial), "WVD%08lX", d->id);
    RtlStringCbCopyW(d->path, sizeof(d->path), a->Path);
    d->boot = boot;
    d->direct = a->Source == WvdSourcePartition;
    KeInitializeSpinLock(&d->queue_lock);
    InitializeListHead(&d->queue);
    KeInitializeSemaphore(&d->wake, 0, MAXLONG);
    KeInitializeEvent(&d->idle, SynchronizationEvent, FALSE);

    r = wvd_open(src, &opts, &d->img);
    if (!r) {
        wvd_get_info(d->img, &d->info);
        d->buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, WVD_MAX_TRANSFER, WVD_POOL);
        if (!d->buffer)
            r = WVD_ENOMEM;
        else if (d->info.size < d->info.sector_size)
            r = WVD_EINVAL;             /* a disk has at least one sector */
    }
    if (!r) {
        status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, &oa, NULL, NULL, disk_thread, d);
        if (NT_SUCCESS(status)) {
            status = ObReferenceObjectByHandle(thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&d->thread, NULL);
            if (!NT_SUCCESS(status)) {  /* it ends before d goes; nobody else has the disk yet */
                d->thread = NULL;
                d->stopping = TRUE;
                KeReleaseSemaphore(&d->wake, IO_NO_INCREMENT, 1, FALSE);
                ZwWaitForSingleObject(thread, FALSE, NULL);
            }
            ZwClose(thread);
        }
        if (!NT_SUCCESS(status))
            r = WVD_ENOMEM;
    }
    if (r) {
        disk_destroy(d);                /* src stays with the caller */
        return r;
    }
    d->src = src;
    d->below = below;
    *id = d->id;
    WVDLOG("disk %lu: %s, %llu bytes, %lu parents, %s%s", d->id, d->info.format, d->info.size, d->info.depth,
           d->info.writable ? "writable" : "read only", d->info.dirty ? ", not closed cleanly" : "");
    pdo->Flags &= ~DO_DEVICE_INITIALIZING;
    ExAcquireFastMutex(&g.lock);
    /* The bus may be going, or the disk that the image is on may have been detached while it was opened. */
    if (!g.bus || g.removing || (host && !find_disk(host))) {
        r = WVD_EIO;
    } else {
        if (host) {
            d->host = host;
            d->direct = d->direct && find_disk(host)->direct;   /* a page file only if so all the way down */
        }
        InsertTailList(&g.disks, &d->link);
        IoInvalidateDeviceRelations(g.bus->pdo, BusRelations);
    }
    ExReleaseFastMutex(&g.lock);
    if (r) {
        d->src = NULL;                  /* stays with the caller */
        disk_destroy(d);
    }
    return r;
}

/*
 * So that the image can be opened again when detaching returns. While somebody has the disk open, that takes until he closes it.
 * FALSE: it is still not closed, and w is not used any more.
 */
static BOOLEAN wait_closed(ULONG id, closing *w)
{
    LARGE_INTEGER limit = { .QuadPart = -10 * 10000000LL };     /* 10 s */
    BOOLEAN closed;

    if (KeWaitForSingleObject(&w->done, Executive, KernelMode, FALSE, &limit) == STATUS_SUCCESS)
        return TRUE;
    ExAcquireFastMutex(&g.lock);
    closed = KeReadStateEvent(&w->done) != 0;
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks && !closed; e = e->Flink) {
        disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

        if (d->id == id)
            d->waiter = NULL;
    }
    ExReleaseFastMutex(&g.lock);
    if (!closed)
        WVDLOG("disk %lu: detached, but not closed within 10 s: still open, or the last writes are slow", id);
    return closed;
}

/*
 * A disk that is just gone loses what Windows still has in memory for the volumes on it. So it goes only once Windows has let go
 * of it, for which user mode has to ask (CM_Query_And_Remove_SubTree): then the file systems write that, and refuse while
 * something is open. IoRequestDeviceEject would do for removable devices only, and a removable disk is cached and used otherwise.
 */
NTSTATUS disk_detach(ULONG id, BOOLEAN pull)
{
    NTSTATUS status = STATUS_NOT_FOUND;
    disk_dev *d = NULL;
    LARGE_INTEGER limit = { .QuadPart = -10 * 10000000LL };     /* 10 s */
    closing w = { .result = WVD_OK };

    KeInitializeEvent(&w.done, NotificationEvent, FALSE);
    /* An image that is being opened may be on this disk, which carries it only once that is done. */
    if (KeWaitForSingleObject(&g.changing, Executive, KernelMode, FALSE, &limit) != STATUS_SUCCESS)
        return STATUS_DEVICE_BUSY;
    ExAcquireFastMutex(&g.lock);
    for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks; e = e->Flink) {
        d = CONTAINING_RECORD(e, disk_dev, link);
        if (d->id != id)
            continue;
        if (d->missing)                 /* detached before, and still not closed: go on waiting */
            status = d->waiter ? STATUS_DEVICE_BUSY : STATUS_PENDING;
        else
            status = d->paging || d->boot || carries(id) ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
        break;
    }
    if (status == STATUS_NOT_FOUND) {   /* detached before, and closed after nobody waited any more */
        for (ULONG i = 0; i < ARRAYSIZE(g.late); i++) {
            if (g.late[i].id == id) {
                w.result = g.late[i].result;
                ExReleaseFastMutex(&g.lock);
                KeReleaseMutex(&g.changing, FALSE);
                return w.result ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
            }
        }
    }
    if (status == STATUS_PENDING) {
        d->waiter = &w;
        d = NULL;
    } else if (NT_SUCCESS(status) && d->started && !pull) {
        status = STATUS_FILES_OPEN;
    } else if (NT_SUCCESS(status)) {
        if (d->reported) {              /* IRP_MN_REMOVE_DEVICE does the rest */
            d->missing = TRUE;
            d->waiter = &w;
            if (g.bus)
                IoInvalidateDeviceRelations(g.bus->pdo, BusRelations);
            d = NULL;
        } else {
            d->missing = TRUE;          /* disk_destroy takes it off the list, once its image is closed */
        }
    }
    ExReleaseFastMutex(&g.lock);
    KeReleaseMutex(&g.changing, FALSE);
    if (!NT_SUCCESS(status))
        return status;
    if (d)
        w.result = disk_destroy(d);
    else if (!wait_closed(id, &w))
        return STATUS_IO_TIMEOUT;
    return w.result ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

/*
 * The bus is going. IRP_MN_REMOVE_DEVICE comes only for disks that the PnP manager knows; the others end here. No disk is added
 * any more, and with missing set, neither a detach nor bus_relations takes the same one.
 */
void disk_drop_unreported(void)
{
    for (;;) {
        disk_dev *found = NULL;

        ExAcquireFastMutex(&g.lock);
        for (PLIST_ENTRY e = g.disks.Flink; e != &g.disks && !found; e = e->Flink) {
            disk_dev *d = CONTAINING_RECORD(e, disk_dev, link);

            if (!d->reported && !d->missing) {
                d->missing = TRUE;
                found = d;
            }
        }
        ExReleaseFastMutex(&g.lock);
        if (!found)
            return;
        disk_destroy(found);
    }
}

/* ---- PnP ---- */

static NTSTATUS complete_string(PIRP irp, const WCHAR *text, SIZE_T bytes)
{
    PWCHAR p = ExAllocatePool2(POOL_FLAG_PAGED, bytes, WVD_POOL);

    if (!p)
        return wvd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    RtlCopyMemory(p, text, bytes);
    return wvd_complete(irp, STATUS_SUCCESS, (ULONG_PTR)p);
}

static NTSTATUS query_id(disk_dev *d, PIRP irp, BUS_QUERY_ID_TYPE type)
{
    static const WCHAR device_id[] = L"SCSI\\Disk&Ven_ClassFun&Prod_VIRTUAL_DISK";
    static const WCHAR hardware_ids[] = L"SCSI\\DiskClassFunVIRTUAL_DISK____0.1_\0"
                                        L"SCSI\\DiskClassFunVIRTUAL_DISK____\0"
                                        L"SCSI\\DiskClassFun\0"
                                        L"GenDisk\0";
    static const WCHAR compatible_ids[] = L"SCSI\\Disk\0SCSI\\RAW\0";
    WCHAR instance[12];

    switch (type) {
    case BusQueryDeviceID:
        return complete_string(irp, device_id, sizeof(device_id));
    case BusQueryHardwareIDs:
        return complete_string(irp, hardware_ids, sizeof(hardware_ids));
    case BusQueryCompatibleIDs:
        return complete_string(irp, compatible_ids, sizeof(compatible_ids));
    case BusQueryInstanceID:
        RtlStringCbPrintfW(instance, sizeof(instance), L"%lu", d->id);
        return complete_string(irp, instance, sizeof(instance));
    default:
        return wvd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
    }
}

static NTSTATUS disk_pnp(disk_dev *d, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    BOOLEAN gone, ended;
    NTSTATUS status;

    switch (sp->MinorFunction) {
    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        set_halted(d, HALT_PNP, TRUE);
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MN_START_DEVICE:
        set_halted(d, HALT_PNP, FALSE);
        /* fall through */
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        ExAcquireFastMutex(&g.lock);
        d->started = TRUE;
        d->leaving = FALSE;
        ExReleaseFastMutex(&g.lock);
        if (sp->MinorFunction == IRP_MN_START_DEVICE)
            IoInvalidateDeviceRelations(d->self, PowerRelations);       /* it is asked for only then */
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE: {
        LARGE_INTEGER now = { 0 };
        /* An image that is being opened may be on it. That may take a while, and need PnP: do not wait. */
        BOOLEAN used = KeWaitForSingleObject(&g.changing, Executive, KernelMode, FALSE, &now) != STATUS_SUCCESS;

        if (!used) {
            ExAcquireFastMutex(&g.lock);
            used = d->paging || d->boot || carries(d->id);
            d->leaving = !used;
            ExReleaseFastMutex(&g.lock);
            KeReleaseMutex(&g.changing, FALSE);
        }
        return wvd_complete(irp, used ? STATUS_DEVICE_BUSY : STATUS_SUCCESS, 0);
    }
    case IRP_MN_REMOVE_DEVICE:
        /*
         * As long as the PnP manager has it among the relations, it is only disabled, and may be started again: even if a detach
         * has asked for its end in the meantime, another IRP_MN_REMOVE_DEVICE comes after the relations without it.
         */
        ExAcquireFastMutex(&g.lock);
        gone = d->omitted && !d->ended;
        ended = d->ended;
        d->ended |= gone;
        d->started = FALSE;
        ExReleaseFastMutex(&g.lock);
        if (gone) {
            PDEVICE_OBJECT self = d->self;

            disk_end(d);
            wvd_complete(irp, STATUS_SUCCESS, 0);
            IoDeleteDevice(self);
            return STATUS_SUCCESS;
        }
        if (!ended) {
            /* What the stack above has said ends with it: Windows is not shutting down when it disables a device. */
            set_halted(d, HALT_PNP, TRUE);
            set_halted(d, HALT_SHUTDOWN | HALT_UNIT, FALSE);
        }
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MN_QUERY_DEVICE_RELATIONS: {
        PDEVICE_RELATIONS rel;

        if (sp->Parameters.QueryDeviceRelations.Type == PowerRelations) {
            status = power_relations(d, irp);
            return wvd_complete(irp, status, irp->IoStatus.Information);
        }
        if (sp->Parameters.QueryDeviceRelations.Type != TargetDeviceRelation)
            break;
        rel = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*rel), WVD_POOL);
        if (!rel)
            return wvd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
        rel->Count = 1;
        rel->Objects[0] = d->self;
        ObReferenceObject(d->self);
        return wvd_complete(irp, STATUS_SUCCESS, (ULONG_PTR)rel);
    }
    case IRP_MN_QUERY_ID:
        return query_id(d, irp, sp->Parameters.QueryId.IdType);
    case IRP_MN_QUERY_DEVICE_TEXT:
        if (sp->Parameters.QueryDeviceText.DeviceTextType == DeviceTextDescription ||
            sp->Parameters.QueryDeviceText.DeviceTextType == DeviceTextLocationInformation) {
            static const WCHAR text[] = L"AuxiliaryOS Virtual Disk";

            return complete_string(irp, text, sizeof(text));
        }
        break;
    case IRP_MN_QUERY_CAPABILITIES: {
        PDEVICE_CAPABILITIES caps = sp->Parameters.DeviceCapabilities.Capabilities;

        if (caps->Version != 1 || caps->Size < sizeof(*caps))
            return wvd_complete(irp, STATUS_UNSUCCESSFUL, 0);
        caps->SilentInstall = TRUE;
        caps->SurpriseRemovalOK = TRUE;
        caps->Address = d->id;
        caps->UINumber = MAXULONG;
        caps->DeviceState[PowerSystemWorking] = PowerDeviceD0;
        for (int s = PowerSystemSleeping1; s < PowerSystemMaximum; s++)
            caps->DeviceState[s] = PowerDeviceD3;
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    }
    case IRP_MN_QUERY_BUS_INFORMATION: {
        PPNP_BUS_INFORMATION bi = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*bi), WVD_POOL);

        if (!bi)
            return wvd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
        bi->BusTypeGuid = bus_type_guid;
        bi->LegacyBusType = Internal;
        return wvd_complete(irp, STATUS_SUCCESS, (ULONG_PTR)bi);
    }
    case IRP_MN_DEVICE_USAGE_NOTIFICATION:
        /* Paging through a file on a volume of Windows could wait for itself; dumps and hibernation need a dump driver. */
        if (sp->Parameters.UsageNotification.Type != DeviceUsageTypeBoot &&
            (sp->Parameters.UsageNotification.Type != DeviceUsageTypePaging || !d->direct || !d->info.writable))
            return wvd_complete(irp, STATUS_NOT_SUPPORTED, 0);
        status = disk_usage(d, sp->Parameters.UsageNotification.Type, sp->Parameters.UsageNotification.InPath);
        return wvd_complete(irp, status, 0);
    default:
        break;
    }
    return wvd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
}

/*
 * A power-down ends when no step of compaction runs: the thread completes it then. The shutdown is over only if the system
 * reaches S0 again, as after a fast startup; a device D0 does not say that.
 */
static NTSTATUS disk_power(disk_dev *d, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    KIRQL irql;

    if (sp->MinorFunction == IRP_MN_QUERY_POWER)
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    if (sp->MinorFunction != IRP_MN_SET_POWER)
        return wvd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
    if (sp->Parameters.Power.Type == SystemPowerState) {
        if (sp->Parameters.Power.State.SystemState == PowerSystemWorking)
            set_halted(d, HALT_SHUTDOWN, FALSE);
    } else if (sp->Parameters.Power.State.DeviceState == PowerDeviceD0) {
        set_halted(d, HALT_POWER, FALSE);
    } else {
        KeAcquireSpinLock(&d->queue_lock, &irql);
        d->halted |= HALT_POWER;
        if (d->stepping) {
            IoMarkIrpPending(irp);
            d->power_irp = irp;
            KeReleaseSpinLock(&d->queue_lock, irql);
            return STATUS_PENDING;
        }
        KeReleaseSpinLock(&d->queue_lock, irql);
    }
    return wvd_complete(irp, STATUS_SUCCESS, 0);
}

NTSTATUS disk_dispatch(disk_dev *d, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->MajorFunction) {
    case IRP_MJ_SCSI:                   /* the same code as IRP_MJ_INTERNAL_DEVICE_CONTROL */
        return disk_scsi(d, irp);
    case IRP_MJ_DEVICE_CONTROL:
        return disk_ioctl(d, irp);
    case IRP_MJ_PNP:
        return disk_pnp(d, irp);
    case IRP_MJ_POWER:
        return disk_power(d, irp);
    case IRP_MJ_CREATE:
    case IRP_MJ_CLOSE:
    case IRP_MJ_CLEANUP:
        return wvd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_SYSTEM_CONTROL:
        return wvd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
    default:
        return wvd_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}
