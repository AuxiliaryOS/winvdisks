/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The disk that is attached whenever the driver starts, see WVD_BOOT_KEY in include/wvd_ioctl.h.
 *
 * Looking for its partition is polling, as in f2fsvd.sys of winf2fs: while the boot drivers are started nobody
 * tells us about new disks, and that is when the boot disk has to appear.
 */
#include "drv.h"

#define WVD_REG_VALUE_MAX 65536u

static NTSTATUS open_subkey(HANDLE parent, const UNICODE_STRING *name, HANDLE *out)
{
    OBJECT_ATTRIBUTES oa;

    InitializeObjectAttributes(&oa, (PUNICODE_STRING)name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, parent, NULL);
    return ZwOpenKey(out, KEY_READ, &oa);
}

/* Open <service>\Parameters\Boot one level at a time so missing keys return STATUS_OBJECT_NAME_NOT_FOUND cleanly. */
static NTSTATUS open_boot_key(HANDLE *out)
{
    static const UNICODE_STRING params_name = RTL_CONSTANT_STRING(L"Parameters");
    static const UNICODE_STRING boot_name = RTL_CONSTANT_STRING(L"Boot");
    HANDLE svc = NULL, params = NULL;
    NTSTATUS status;

    *out = NULL;
    status = open_subkey(NULL, &g.service_key, &svc);
    if (!NT_SUCCESS(status))
        return status;
    status = open_subkey(svc, &params_name, &params);
    ZwClose(svc);
    if (!NT_SUCCESS(status))
        return status;
    status = open_subkey(params, &boot_name, out);
    ZwClose(params);
    return status;
}

/*
 * Query one registry value with its exact type and raw byte length.
 * STATUS_OBJECT_NAME_NOT_FOUND: the value truly does not exist.
 */
static NTSTATUS query_value(HANDLE key, const WCHAR *name, PKEY_VALUE_PARTIAL_INFORMATION *out)
{
    UNICODE_STRING uname;
    ULONG need = 0;
    PKEY_VALUE_PARTIAL_INFORMATION info;
    NTSTATUS status;

    *out = NULL;
    RtlInitUnicodeString(&uname, name);
    status = ZwQueryValueKey(key, &uname, KeyValuePartialInformation, NULL, 0, &need);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (status != STATUS_BUFFER_TOO_SMALL && status != STATUS_BUFFER_OVERFLOW)
        return NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    if (need < (ULONG)FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) || need > WVD_REG_VALUE_MAX)
        return STATUS_INVALID_PARAMETER;
    info = ExAllocatePool2(POOL_FLAG_PAGED, need, WVD_POOL);
    if (!info)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = ZwQueryValueKey(key, &uname, KeyValuePartialInformation, info, need, &need);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(info, WVD_POOL);
        /* Value existed on size probe; if it vanished mid-read, do not mistake the race for never configured. */
        return status == STATUS_OBJECT_NAME_NOT_FOUND ? STATUS_INVALID_PARAMETER : status;
    }
    *out = info;
    return STATUS_SUCCESS;
}

static BOOLEAN guid_is_zero(const GUID *guid)
{
    static const GUID zero = { 0 };

    return IsEqualGUID(guid, &zero) != 0;
}

static NTSTATUS parse_sz(const KEY_VALUE_PARTIAL_INFORMATION *v, WCHAR *out, ULONG out_chars)
{
    const WCHAR *s = (const WCHAR *)v->Data;
    ULONG chars;

    if (v->Type != REG_SZ || v->DataLength < sizeof(WCHAR) || (v->DataLength % sizeof(WCHAR)))
        return STATUS_INVALID_PARAMETER;
    chars = v->DataLength / sizeof(WCHAR);
    if (s[chars - 1] || chars > out_chars)
        return STATUS_INVALID_PARAMETER;
    for (ULONG i = 0; i < chars - 1; i++)
        if (!s[i])
            return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(out, s, chars * sizeof(WCHAR));
    return STATUS_SUCCESS;
}

static BOOLEAN to_ascii(const WCHAR *from, CHAR *out, ULONG size)
{
    ULONG i = 0;

    for (; from[i] && i < size - 1; i++) {
        if (from[i] > 0x7F)
            return FALSE;
        out[i] = (CHAR)from[i];
    }
    out[i] = 0;
    return !from[i];
}

static NTSTATUS parse_ascii_sz(const KEY_VALUE_PARTIAL_INFORMATION *v, CHAR *out, ULONG out_size)
{
    WCHAR buf[16];
    NTSTATUS status = parse_sz(v, buf, RTL_NUMBER_OF(buf));

    if (!NT_SUCCESS(status) || !buf[0])
        return NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    return to_ascii(buf, out, out_size) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static NTSTATUS parse_dword(const KEY_VALUE_PARTIAL_INFORMATION *v, ULONG *out)
{
    if (v->Type != REG_DWORD || v->DataLength != sizeof(ULONG))
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(out, v->Data, sizeof(*out));
    return STATUS_SUCCESS;
}

typedef struct boot_disk {
    WVD_ATTACH *a;
    BOOLEAN partition, path, whole, writable, format, filesystem;
} boot_disk;

/* Called once for each string of WVD_BOOT_VALUE */
static NTSTATUS boot_line(const WCHAR *line, boot_disk *b)
{
    WVD_ATTACH *a = b->a;
    UNICODE_STRING guid;

    if (!wcsncmp(line, L"partition=", 10)) {
        NTSTATUS st;

        if (b->partition)
            return STATUS_INVALID_PARAMETER;
        RtlInitUnicodeString(&guid, line + 10);
        st = RtlGUIDFromString(&guid, &a->Partition);
        if (!NT_SUCCESS(st) || guid_is_zero(&a->Partition))
            return NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st;
        b->partition = TRUE;
        return STATUS_SUCCESS;
    }
    if (!wcsncmp(line, L"path=", 5) && line[5]) {
        if (b->path)
            return STATUS_INVALID_PARAMETER;
        b->path = TRUE;
        return RtlStringCbCopyW(a->Path, sizeof(a->Path), line + 5);
    }
    if (!wcscmp(line, L"whole")) {
        if (b->whole)
            return STATUS_INVALID_PARAMETER;
        b->whole = TRUE;
    } else if (!wcscmp(line, L"writable")) {
        if (b->writable)
            return STATUS_INVALID_PARAMETER;
        b->writable = TRUE;
        a->Flags = WVD_ATTACH_WRITABLE;
    } else if (!wcsncmp(line, L"format=", 7)) {
        if (b->format || !line[7])
            return STATUS_INVALID_PARAMETER;
        b->format = TRUE;
        return to_ascii(line + 7, a->Format, sizeof(a->Format)) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    } else if (!wcsncmp(line, L"filesystem=", 11)) {
        if (b->filesystem || !line[11])
            return STATUS_INVALID_PARAMETER;
        b->filesystem = TRUE;
        return to_ascii(line + 11, a->FileSystem, sizeof(a->FileSystem)) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    } else {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS parse_multi_sz(const KEY_VALUE_PARTIAL_INFORMATION *v, WVD_ATTACH *a)
{
    const WCHAR *p = (const WCHAR *)v->Data;
    ULONG chars, pos = 0;
    BOOLEAN saw_end = FALSE;
    boot_disk b = { .a = a };

    if (v->Type != REG_MULTI_SZ || v->DataLength < 2 * sizeof(WCHAR) || (v->DataLength % sizeof(WCHAR)))
        return STATUS_INVALID_PARAMETER;
    chars = v->DataLength / sizeof(WCHAR);
    if (p[chars - 1])
        return STATUS_INVALID_PARAMETER;
    while (pos < chars) {
        ULONG end = pos;
        NTSTATUS status;

        if (!p[pos]) {
            if (pos + 1 != chars)
                return STATUS_INVALID_PARAMETER;
            saw_end = TRUE;
            break;
        }
        while (end < chars && p[end])
            end++;
        if (end >= chars)
            return STATUS_INVALID_PARAMETER;
        status = boot_line(p + pos, &b);
        if (!NT_SUCCESS(status))
            return status;
        pos = end + 1;
    }
    /* Exactly one of a path and "whole": that one got lost does not make it all of the partition. */
    return saw_end && b.partition && (b.whole != b.path) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

/* STATUS_OBJECT_NAME_NOT_FOUND: there is no configuration. Another failure: there may be one, and what it says is not known. */
static NTSTATUS read_config(WVD_ATTACH **config)
{
    static const WCHAR *const legacy_names[5] = { L"Partition", L"Path", L"Format", L"FileSystem", L"Writable" };
    PKEY_VALUE_PARTIAL_INFORMATION disk = NULL, legacy[5] = { 0 };
    NTSTATUS legacy_st[5];
    WVD_ATTACH *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), WVD_POOL);
    HANDLE key = NULL;
    BOOLEAN any_legacy = FALSE;
    NTSTATUS status;

    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    a->Version = WVD_IOCTL_VERSION;
    a->Source = WvdSourcePartition;
    status = open_boot_key(&key);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(a, WVD_POOL);
        return status;
    }
    status = query_value(key, WVD_BOOT_VALUE, &disk);
    if (status != STATUS_OBJECT_NAME_NOT_FOUND) {
        if (NT_SUCCESS(status)) {
            status = parse_multi_sz(disk, a);
            ExFreePoolWithTag(disk, WVD_POOL);
        }
        ZwClose(key);
        if (NT_SUCCESS(status)) {
            *config = a;
            return STATUS_SUCCESS;
        }
        WVDLOG("boot disk: the configuration is not valid: %#lx", status);
        ExFreePoolWithTag(a, WVD_POOL);
        return status;
    }
    /* As older versions wrote it: inspect every legacy value explicitly so partial or corrupt keys never look absent. */
    for (ULONG i = 0; i < RTL_NUMBER_OF(legacy_names); i++) {
        legacy_st[i] = query_value(key, legacy_names[i], &legacy[i]);
        if (NT_SUCCESS(legacy_st[i]))
            any_legacy = TRUE;
        else if (legacy_st[i] != STATUS_OBJECT_NAME_NOT_FOUND) {
            status = legacy_st[i];
            goto fail;
        }
    }
    if (!any_legacy) {
        status = STATUS_OBJECT_NAME_NOT_FOUND;
        goto fail;
    }
    status = STATUS_INVALID_PARAMETER;
    if (!NT_SUCCESS(legacy_st[0]) || !NT_SUCCESS(legacy_st[1])) {
        WVDLOG("boot disk: incomplete legacy configuration");
        goto fail;
    }
    {
        WCHAR text[40];
        UNICODE_STRING guid;
        ULONG writable = 0;

        if (!NT_SUCCESS(parse_sz(legacy[0], text, RTL_NUMBER_OF(text)))) {
            WVDLOG("boot disk: invalid Partition value");
            goto fail;
        }
        RtlInitUnicodeString(&guid, text);
        if (!NT_SUCCESS(RtlGUIDFromString(&guid, &a->Partition)) || guid_is_zero(&a->Partition)) {
            WVDLOG("boot disk: %ws is not a valid partition GUID", text);
            goto fail;
        }
        if (!NT_SUCCESS(parse_sz(legacy[1], a->Path, RTL_NUMBER_OF(a->Path))) || !a->Path[0]) {
            WVDLOG("boot disk: invalid Path value");
            goto fail;
        }
        if (legacy[2] && !NT_SUCCESS(parse_ascii_sz(legacy[2], a->Format, sizeof(a->Format)))) {
            WVDLOG("boot disk: invalid Format value");
            goto fail;
        }
        if (legacy[3] && !NT_SUCCESS(parse_ascii_sz(legacy[3], a->FileSystem, sizeof(a->FileSystem)))) {
            WVDLOG("boot disk: invalid FileSystem value");
            goto fail;
        }
        if (legacy[4]) {
            if (!NT_SUCCESS(parse_dword(legacy[4], &writable)) || writable > 1) {
                WVDLOG("boot disk: invalid Writable value");
                goto fail;
            }
            a->Flags = writable ? WVD_ATTACH_WRITABLE : 0;
        }
    }
    status = STATUS_SUCCESS;
    *config = a;
    a = NULL;
fail:
    for (ULONG i = 0; i < RTL_NUMBER_OF(legacy); i++)
        if (legacy[i])
            ExFreePoolWithTag(legacy[i], WVD_POOL);
    ZwClose(key);
    if (a)
        ExFreePoolWithTag(a, WVD_POOL);
    return status;
}

/* "/a/b": no empty name, no "." or "..", nothing after the last name */
static BOOLEAN plain_path(const WCHAR *path)
{
    if (*path != '/')
        return FALSE;
    while (*path) {
        const WCHAR *name = ++path;

        while (*path && *path != '/')
            path++;
        if (path == name || (path == name + 1 && name[0] == '.') || (path == name + 2 && name[0] == '.' && name[1] == '.'))
            return FALSE;
    }
    return TRUE;
}

/*
 * What the firmware says it has started, see WVD_BOOT_IMAGE_NAME: into partition and path (WVD_PATH_CHARS).
 * STATUS_VARIABLE_NOT_FOUND: it says nothing. Another failure: it may say something, and what that is is not known.
 */
static NTSTATUS read_firmware(GUID *partition, WCHAR *path, BOOLEAN *read_only)
{
    static const GUID vendor = WVD_BOOT_IMAGE_GUID;
    UNICODE_STRING name = RTL_CONSTANT_STRING(WVD_BOOT_IMAGE_NAME);
    ULONG size = WVD_BOOT_IMAGE_MOST, attributes = 0, chars = 0;
    WVD_BOOT_IMAGE *v = ExAllocatePool2(POOL_FLAG_PAGED, WVD_BOOT_IMAGE_MOST, WVD_POOL);
    NTSTATUS status;

    C_ASSERT(sizeof(WVD_BOOT_IMAGE) == 36);
    if (!v)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = ExGetFirmwareEnvironmentVariable(&name, (GUID *)&vendor, v, &size, &attributes);
    if (status == STATUS_NOT_IMPLEMENTED)       /* no UEFI, or it has no variables */
        status = STATUS_VARIABLE_NOT_FOUND;
    if (NT_SUCCESS(status)) {
        status = STATUS_INVALID_PARAMETER;
        if (attributes == WVD_BOOT_IMAGE_ATTRIBUTES && size >= sizeof(*v) &&
            v->Signature == WVD_BOOT_IMAGE_SIGNATURE && v->Version == WVD_BOOT_IMAGE_VERSION && v->TotalSize == size &&
            !(v->Flags & ~WVD_BOOT_IMAGE_READ_ONLY) &&
            v->HeaderSize == sizeof(*v) && v->HeaderSize < size && v->PathSize == size - v->HeaderSize &&
            !guid_is_zero(&v->Partition) &&
            !memchr((UCHAR *)v + v->HeaderSize, 0, v->PathSize) &&
            /* Not STATUS_SOME_NOT_MAPPED, which is a success: that would be the name of another file. */
            RtlUTF8ToUnicodeN(path, (WVD_PATH_CHARS - 1) * sizeof(WCHAR), &chars, (CHAR *)v + v->HeaderSize, v->PathSize) ==
                STATUS_SUCCESS) {
            path[chars / sizeof(WCHAR)] = 0;
            if (plain_path(path)) {
                *partition = v->Partition;
                *read_only = (v->Flags & WVD_BOOT_IMAGE_READ_ONLY) != 0;
                status = STATUS_SUCCESS;
            }
        }
    }
    ExFreePoolWithTag(v, WVD_POOL);
    return status;
}

/*
 * The boot disk: from the registry, but which file it is from the firmware, if that says so. NULL: there is none, or it is not
 * sure which one, or whether it may be written. Then Windows stops for want of its disk, and no image is touched.
 */
static WVD_ATTACH *boot_config(void)
{
    WVD_ATTACH *a = NULL, *b = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*b), WVD_POOL);
    NTSTATUS config = read_config(&a), firmware = STATUS_INSUFFICIENT_RESOURCES;
    BOOLEAN read_only = FALSE;

    if (b)
        firmware = read_firmware(&b->Partition, b->Path, &read_only);
    if (firmware == STATUS_VARIABLE_NOT_FOUND) {
        ExFreePoolWithTag(b, WVD_POOL);
        return a;                               /* as in all versions before */
    }
    if (!NT_SUCCESS(firmware) || (!NT_SUCCESS(config) && config != STATUS_OBJECT_NAME_NOT_FOUND)) {
        WVDLOG("boot disk: none, as it is not known which: the firmware's variable %#lx, the registry %#lx", firmware, config);
        if (a)
            ExFreePoolWithTag(a, WVD_POOL);
        if (b)
            ExFreePoolWithTag(b, WVD_POOL);
        return NULL;
    }
    if (a && IsEqualGUID(&a->Partition, &b->Partition) && !wcscmp(a->Path, b->Path)) {
        if (read_only)
            a->Flags &= ~WVD_ATTACH_WRITABLE;
        ExFreePoolWithTag(b, WVD_POOL);
        return a;
    }
    b->Version = WVD_IOCTL_VERSION;
    b->Source = WvdSourcePartition;
    b->Flags = read_only ? 0 : a ? a->Flags : WVD_ATTACH_WRITABLE;
    if (a) {
        WVDLOG("boot disk: the registry names %ws, the firmware has started another one", a->Path[0] ? a->Path : L"a whole partition");
        ExFreePoolWithTag(a, WVD_POOL);
    }
    return b;
}

static KSTART_ROUTINE boot_thread;
static VOID boot_thread(PVOID ctx)
{
    WVD_ATTACH *a = ctx;
    LARGE_INTEGER delay;
    ULONG id;
    int r = WVD_OK;

    WVDLOG("boot disk: %ws", a->Path);
    for (ULONG i = 0; !KeReadStateEvent(&g.boot_stopping); i++) {
        LONG errors = g.read_errors;

        r = control_attach(a, TRUE, &id);
        /* An I/O error means that the partition is not there, or its disk not ready yet. */
        /* WVD_EROFS: only the write protected disk with the encrypted partition is there so far */
        /* A read that failed may come back as anything, such as a file system or a format that is not recognized. */
        if (!r || (r != WVD_EIO && r != WVD_EROFS && errors == g.read_errors) || !g.bus)
            break;
        if (i == 300)
            WVDLOG("still looking for the partition of the boot disk");
        /* Every 100 ms for the first 30 s, then every 5 s: it may never appear. */
        delay.QuadPart = (i < 300 ? -100LL : -5000LL) * 10000;
        if (KeWaitForSingleObject(&g.boot_stopping, Executive, KernelMode, FALSE, &delay) == STATUS_SUCCESS)
            break;
    }
    if (r)
        WVDLOG("boot disk %ws: %s", a->Path, wvd_strerror(r));
    ExFreePoolWithTag(a, WVD_POOL);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void boot_start(void)
{
    OBJECT_ATTRIBUTES oa = RTL_CONSTANT_OBJECT_ATTRIBUTES(NULL, OBJ_KERNEL_HANDLE);
    WVD_ATTACH *a = boot_config();
    HANDLE thread;

    if (!a)
        return;
    KeInitializeEvent(&g.boot_stopping, NotificationEvent, FALSE);
    if (!NT_SUCCESS(PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, &oa, NULL, NULL, boot_thread, a))) {
        ExFreePoolWithTag(a, WVD_POOL);
        return;
    }
    if (!NT_SUCCESS(ObReferenceObjectByHandle(thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&g.boot_thread, NULL))) {
        g.boot_thread = NULL;           /* boot_stop could not wait for it: it ends here */
        KeSetEvent(&g.boot_stopping, IO_NO_INCREMENT, FALSE);
        ZwWaitForSingleObject(thread, FALSE, NULL);
    }
    ZwClose(thread);
}

void boot_end(void)
{
    if (g.boot_thread)
        KeSetEvent(&g.boot_stopping, IO_NO_INCREMENT, FALSE);
}

void boot_stop(void)
{
    if (!g.boot_thread)
        return;
    boot_end();
    KeWaitForSingleObject(g.boot_thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(g.boot_thread);
    g.boot_thread = NULL;
}
