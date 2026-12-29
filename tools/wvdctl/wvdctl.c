/* SPDX-License-Identifier: GPL-2.0-or-later */
/* wvdctl: install winvdisks.sys; make images; attach, detach and list its virtual disks; choose the one for booting. */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <winioctl.h>
#include <objbase.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <newdev.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include "../../include/wvd_ioctl.h"
#include "../../core/wvd.h"

static int usage(void)
{
    fwprintf(stderr,
             L"wvdctl attach [-w] [-f FORMAT] FILE\n"
             L"wvdctl attach [-w] [-f FORMAT] [-t FILESYSTEM] -p {PARTITION-GUID} /PATH/ON/IT\n"
             L"wvdctl attach [-w] [-f FORMAT] -p {PARTITION-GUID} --whole\n"
             L"wvdctl boot   [-w] [-f FORMAT] [-t FILESYSTEM] -p {PARTITION-GUID} /PATH/ON/IT\n"
             L"wvdctl boot   [-w] [-f FORMAT] -p {PARTITION-GUID} --whole\n"
             L"wvdctl boot   off\n"
             L"wvdctl detach [-f] ID\n"
             L"wvdctl create [-f FORMAT] [-b SECTOR-SIZE] SIZE[K|M|G|T] FILE\n"
             L"wvdctl create [-f FORMAT] [-b SECTOR-SIZE] [-t FILESYSTEM] -p {PARTITION-GUID} SIZE[K|M|G|T] /PATH/ON/IT\n"
             L"wvdctl create -P PARENT [-t FILESYSTEM] -p {PARTITION-GUID} /PATH/ON/IT\n"
             L"wvdctl remove [-t FILESYSTEM] -p {PARTITION-GUID} /PATH/ON/IT\n"
             L"wvdctl list\n"
             L"wvdctl install WINVDISKS.INF\n"
             L"-w: writable. boot: attach it at every start of Windows, early enough to boot from it.\n"
             L"detach -f: at once, even if something on the disk is in use. What Windows has not written yet is lost.\n"
             L"--whole: the partition itself is the disk. Without -w it is not a snapshot: others may write it meanwhile.\n"
             L"FORMAT: raw, vhd, vhdx, qcow2. Without it the format is detected, except raw.\n"
             L"create: a new image without data; the format is that of the name, or else raw. All but raw grow while they are used.\n"
             L"-P: a vhdx that has only what differs from PARENT, a vhdx by its path from the new one; PARENT must not change any more.\n"
             L"On a partition, which has to be ext4 or f2fs, folders are made, too, and the sectors of a vhdx have 4096 bytes.\n"
             L"FILESYSTEM: fat32, ext4, f2fs, ntfs.\n");
    return 2;
}

static HANDLE open_driver(void)
{
    HANDLE h = CreateFileW(WVD_DEVICE_WIN32, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);

    if (h == INVALID_HANDLE_VALUE)
        fwprintf(stderr, L"cannot open winvdisks.sys: error %lu\n", GetLastError());
    return h;
}

static BOOL to_ansi(const wchar_t *in, char *out, int size)
{
    return WideCharToMultiByte(CP_UTF8, 0, in, -1, out, size, NULL, NULL) > 0;
}

/* The options of attach and boot; FALSE: wrong */
static BOOL parse(int argc, wchar_t **argv, WVD_ATTACH *a)
{
    const wchar_t *path = NULL;
    BOOL whole = FALSE;

    for (int i = 0; i < argc; i++) {
        /* An empty argument is one that got lost, such as a variable of a script that is not set. */
        if (!*argv[i])
            return FALSE;
        if (!wcscmp(argv[i], L"--whole")) {
            whole = TRUE;
        } else if (!wcscmp(argv[i], L"-f") && i + 1 < argc && *argv[i + 1]) {
            if (!to_ansi(argv[++i], a->Format, sizeof(a->Format)))
                return FALSE;
        } else if (!wcscmp(argv[i], L"-t") && i + 1 < argc && *argv[i + 1]) {
            if (!to_ansi(argv[++i], a->FileSystem, sizeof(a->FileSystem)))
                return FALSE;
        } else if (!wcscmp(argv[i], L"-p") && i + 1 < argc) {
            a->Source = WvdSourcePartition;
            if (FAILED(CLSIDFromString(argv[++i], &a->Partition)))
                return FALSE;
        } else if (!wcscmp(argv[i], L"-w")) {
            a->Flags |= WVD_ATTACH_WRITABLE;
        } else if (argv[i][0] != L'-' && !path) {
            path = argv[i];
        } else {
            return FALSE;
        }
    }
    if (a->Source == WvdSourcePartition) {
        /* The partition itself is the disk only when that is said: a path that got lost must not mean it. */
        if (path ? whole || wcslen(path) >= WVD_PATH_CHARS : !whole || *a->FileSystem)
            return FALSE;
        wcscpy(a->Path, path ? path : L"");
    } else {
        wchar_t full[WVD_PATH_CHARS - 8];
        DWORD len = path && !whole ? GetFullPathNameW(path, ARRAYSIZE(full), full, NULL) : 0;

        if (!len || len >= ARRAYSIZE(full))
            return FALSE;
        if (!wcsncmp(full, L"\\\\?\\", 4))
            swprintf(a->Path, WVD_PATH_CHARS, L"\\??\\%ls", full + 4);
        else if (!wcsncmp(full, L"\\\\", 2))
            swprintf(a->Path, WVD_PATH_CHARS, L"\\??\\UNC\\%ls", full + 2);
        else
            swprintf(a->Path, WVD_PATH_CHARS, L"\\??\\%ls", full);
    }
    return TRUE;
}

static int attach(int argc, wchar_t **argv)
{
    static WVD_ATTACH a = { WVD_IOCTL_VERSION, WvdSourceFile };
    WVD_ATTACH_RESULT res = { 0 };
    HANDLE h;
    DWORD n;

    if (!parse(argc, argv, &a))
        return usage();
    h = open_driver();
    if (h == INVALID_HANDLE_VALUE)
        return 1;
    if (!DeviceIoControl(h, IOCTL_WVD_ATTACH, &a, sizeof(a), &res, sizeof(res), &n, NULL)) {
        fwprintf(stderr, L"attach: error %lu\n", GetLastError());
        return 1;
    }
    if (res.Error) {
        fwprintf(stderr, L"attach: %hs\n", wvd_strerror(res.Error));
        return 1;
    }
    wprintf(L"disk %lu\n", res.Id);
    return 0;
}

static BOOL parse_size(const wchar_t *text, ULONGLONG *size)
{
    wchar_t *end;
    int shift = 0;

    *size = wcstoull(text, &end, 10);
    if (*end) {
        const wchar_t *units = L"KMGT", *u = wcschr(units, towupper(*end));

        if (!u || end[1])
            return FALSE;
        shift = 10 * (int)(u - units + 1);
    }
    if (*size > (ULLONG_MAX >> shift))
        return FALSE;
    *size <<= shift;
    return *size != 0;
}

static int create(int argc, wchar_t **argv, BOOL remove)
{
    static const wchar_t *const formats[] = { L"vhd", L"vhdx", L"qcow2" };
    static WVD_ATTACH a = { WVD_IOCTL_VERSION, WvdSourceFile };
    static WVD_CREATE c = { WVD_IOCTL_VERSION };
    wchar_t *rest[16];
    const wchar_t *dot;
    LONG result = 0;
    int n = 0;
    HANDLE h;
    DWORD got;

    /* As for attach, but for the size and the sectors */
    for (int i = 0; i < argc; i++) {
        BOOL value = argv[i][0] == L'-' && i + 1 < argc;

        if (n + 2 > (int)ARRAYSIZE(rest))
            return usage();
        if (!remove && value && !wcscmp(argv[i], L"-b")) {
            c.SectorSize = wcstoul(argv[++i], NULL, 10);
        } else if (!remove && value && !wcscmp(argv[i], L"-P")) {
            if (wcslen(argv[++i]) >= WVD_PATH_CHARS)
                return usage();
            wcscpy(c.Parent, argv[i]);
        } else if (value && wcscmp(argv[i], L"-w")) {
            rest[n++] = argv[i];
            rest[n++] = argv[++i];
        } else if (!remove && !c.Size && !*c.Parent) {
            if (!parse_size(argv[i], &c.Size))
                return usage();
        } else {
            rest[n++] = argv[i];
        }
    }
    if ((!remove && !c.Size == !*c.Parent) || !parse(n, rest, &a) || a.Flags || !*a.Path || (remove && a.Source != WvdSourcePartition))
        return usage();
    c.Source = a.Source;
    c.Partition = a.Partition;
    strcpy(c.Format, a.Format);
    strcpy(c.FileSystem, a.FileSystem);
    wcscpy(c.Path, a.Path);
    dot = wcsrchr(c.Path, L'.');
    if (!*c.Format) {
        strcpy(c.Format, "raw");
        for (int i = 0; dot && i < (int)ARRAYSIZE(formats); i++)
            if (!_wcsicmp(dot + 1, formats[i]))
                to_ansi(formats[i], c.Format, sizeof(c.Format));
    }
    if (!c.SectorSize)
        c.SectorSize = c.Source == WvdSourcePartition && !strcmp(c.Format, "vhdx") ? 4096 : 512;
    h = open_driver();
    if (h == INVALID_HANDLE_VALUE)
        return 1;
    if (!DeviceIoControl(h, remove ? IOCTL_WVD_REMOVE : IOCTL_WVD_CREATE, &c, sizeof(c), &result, sizeof(result), &got, NULL)) {
        fwprintf(stderr, L"%ls: error %lu\n", remove ? L"remove" : L"create", GetLastError());
        return 1;
    }
    if (result)
        fwprintf(stderr, L"%ls: %hs\n", remove ? L"remove" : L"create", wvd_strerror(result));
    return result != 0;
}

/* The device of the virtual disk id */
static BOOL find_device(ULONG id, DEVINST *inst)
{
    static const wchar_t name[] = L"SCSI\\DISK&VEN_CLASSFUN&PROD_VIRTUAL_DISK\\";
    HDEVINFO set = SetupDiGetClassDevsW(NULL, L"SCSI", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA dev = { sizeof(dev) };
    wchar_t path[MAX_DEVICE_ID_LEN];
    BOOL found = FALSE;
    DWORD address;

    if (set == INVALID_HANDLE_VALUE)
        return FALSE;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        found = CM_Get_Device_IDW(dev.DevInst, path, ARRAYSIZE(path), 0) == CR_SUCCESS &&
                !_wcsnicmp(path, name, ARRAYSIZE(name) - 1) &&
                SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_ADDRESS, NULL, (BYTE *)&address, sizeof(address), NULL) &&
                address == id;
    }
    *inst = dev.DevInst;
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

/* Have Windows write what it still has of the disk and let go of it. CR_REMOVE_VETOED: by is who refused, if that is known. */
static CONFIGRET let_go(ULONG id, wchar_t *by, ULONG chars)
{
    PNP_VETO_TYPE type = PNP_VetoTypeUnknown;
    DEVINST inst;

    *by = 0;
    if (!find_device(id, &inst))
        return CR_NO_SUCH_DEVNODE;
    return CM_Query_And_Remove_SubTreeW(inst, &type, by, chars, CM_REMOVE_NO_RESTART);
}

static int detach(const wchar_t *arg, BOOL pull)
{
    wchar_t *end, by[MAX_PATH] = L"";
    WVD_DETACH in = { wcstoul(arg, &end, 10), pull ? WVD_DETACH_PULL : 0 };
    CONFIGRET cr = CR_SUCCESS;
    DWORD err;
    HANDLE h;
    DWORD n;

    if (!in.Id || *end)
        return usage();
    h = open_driver();
    if (h == INVALID_HANDLE_VALUE)
        return 1;
    for (int tries = 0;; tries++) {             /* those who only look at new files are soon done */
        err = DeviceIoControl(h, IOCTL_WVD_DETACH, &in, sizeof(in), NULL, 0, &n, NULL) ? ERROR_SUCCESS : GetLastError();
        if (err != ERROR_OPEN_FILES || tries == 5)      /* the driver has its own reasons first, such as an image on this disk */
            break;
        cr = let_go(in.Id, by, ARRAYSIZE(by));
        if (cr)
            Sleep(500);
    }
    if (err) {
        if (err == ERROR_OPEN_FILES && cr && cr != CR_REMOVE_VETOED)
            fwprintf(stderr, L"detach: Windows cannot remove the disk, so it stays: configuration manager error %lu\n", cr);
        else if (err == ERROR_OPEN_FILES)
            fwprintf(stderr, L"detach: something on the disk is in use, so it stays. Close it, or pull the disk out with -f, "
                             L"which loses what is not written yet.%ls%ls\n", *by ? L" Refused by: " : L"", by);
        else if (err == ERROR_INVALID_FUNCTION)
            fwprintf(stderr, L"detach: the winvdisks.sys that is running is older than this wvdctl: install the new one and restart Windows\n");
        else if (err == ERROR_BUSY)
            fwprintf(stderr, L"detach: the disk stays: Windows started from it or has a page file on it, an attached image is on it, "
                             L"or another detach of it is under way\n");
        else if (err == ERROR_IO_DEVICE)
            fwprintf(stderr, L"detach: the disk is gone, but the last writes may not be in the image\n");
        else if (err == ERROR_SEM_TIMEOUT)
            fwprintf(stderr, L"detach: not finished, the disk is still open or slow to write; the same command again goes on waiting for it\n");
        else
            fwprintf(stderr, L"detach: error %lu\n", err);
        return 1;
    }
    return 0;
}

static LSTATUS delete_value(HKEY key, const wchar_t *name)
{
    LSTATUS r = RegDeleteValueW(key, name);

    return r == ERROR_FILE_NOT_FOUND ? 0 : r;
}

/* All of it goes into one value, so the driver reads the old configuration or the new one, never a mix. */
static LSTATUS set_disk(HKEY key, const WVD_ATTACH *a)
{
    wchar_t disk[WVD_PATH_CHARS + 128], guid[40];
    int n = 0;

    StringFromGUID2(&a->Partition, guid, ARRAYSIZE(guid));
    n += swprintf(disk + n, ARRAYSIZE(disk) - n, L"partition=%ls", guid) + 1;
    if (*a->Path)
        n += swprintf(disk + n, ARRAYSIZE(disk) - n, L"path=%ls", a->Path) + 1;
    else
        n += swprintf(disk + n, ARRAYSIZE(disk) - n, L"whole") + 1;
    if (*a->Format)
        n += swprintf(disk + n, ARRAYSIZE(disk) - n, L"format=%hs", a->Format) + 1;
    if (*a->FileSystem)
        n += swprintf(disk + n, ARRAYSIZE(disk) - n, L"filesystem=%hs", a->FileSystem) + 1;
    if (a->Flags & WVD_ATTACH_WRITABLE)
        n += swprintf(disk + n, ARRAYSIZE(disk) - n, L"writable") + 1;
    disk[n++] = 0;
    return RegSetValueExW(key, WVD_BOOT_VALUE, 0, REG_MULTI_SZ, (const BYTE *)disk, (DWORD)(n * sizeof(wchar_t)));
}

/* What to attach when the driver starts, and when it starts. */
static int boot(int argc, wchar_t **argv)
{
    static WVD_ATTACH a = { WVD_IOCTL_VERSION, WvdSourceFile };
    BOOL off = argc == 1 && !wcscmp(argv[0], L"off"), ok;
    static const wchar_t *old[] = { L"Partition", L"Path", L"Format", L"FileSystem", L"Writable" };
    SC_HANDLE scm, svc;
    LSTATUS r;
    HKEY key;

    if (!off && (!parse(argc, argv, &a) || a.Source != WvdSourcePartition))
        return usage();
    r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\winvdisks\\" WVD_BOOT_KEY, 0, NULL, 0,
                        KEY_SET_VALUE, NULL, &key, NULL);
    if (!r) {
        if (!off)
            r = set_disk(key, &a);
        /* The values of older versions, which count only without the new one; "off" removes that one after them. */
        for (size_t i = 0; i < ARRAYSIZE(old); i++)
            r = r ? r : delete_value(key, old[i]);
        if (!r && off)
            r = delete_value(key, WVD_BOOT_VALUE);
        RegCloseKey(key);
    }
    if (r) {
        fwprintf(stderr, L"boot: registry error %ld\n", r);
        return 1;
    }
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    svc = scm ? OpenServiceW(scm, L"winvdisks", SERVICE_CHANGE_CONFIG) : NULL;
    ok = svc && ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, off ? SERVICE_DEMAND_START : SERVICE_BOOT_START,
                                     SERVICE_NO_CHANGE, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    if (!ok)
        fwprintf(stderr, L"boot: service error %lu\n", GetLastError());
    return !ok;
}

static int list(void)
{
    WVD_DISK_INFO *d = NULL;
    HANDLE h = open_driver();
    DWORD n = 0, error = ERROR_MORE_DATA;

    if (h == INVALID_HANDLE_VALUE)
        return 1;
    /* The driver says when there are more: ask again with more room. */
    for (DWORD max = 64; error == ERROR_MORE_DATA; max *= 2) {
        free(d);
        d = calloc(max, sizeof(*d));
        if (!d)
            error = ERROR_OUTOFMEMORY;
        else
            error = DeviceIoControl(h, IOCTL_WVD_LIST, NULL, 0, d, (DWORD)(max * sizeof(*d)), &n, NULL) ? ERROR_SUCCESS : GetLastError();
    }
    if (error) {
        fwprintf(stderr, L"list: error %lu\n", error);
        return 1;
    }
    for (DWORD i = 0; i < n / sizeof(d[0]); i++)
        wprintf(L"%lu  %hs  %llu MiB  uses %llu MiB  (%llu MiB discarded)  %lu-byte sectors  %lu parents%ls%ls%ls  %ls\n", d[i].Id, d[i].Format, d[i].Size >> 20,
                d[i].FileSize >> 20, d[i].Discarded >> 20,
                d[i].SectorSize, d[i].Depth, d[i].Flags & WVD_DISK_READ_ONLY ? L"  read-only" : L"",
                d[i].Flags & WVD_DISK_DIRTY ? L"  not closed cleanly" : L"",
                d[i].Flags & WVD_DISK_COMPACTING ? L"  getting smaller" : L"", d[i].Path);
    return 0;
}

/* Create the root-enumerated bus device unless there is one, and give it the driver of the INF. */
static int install(const wchar_t *inf)
{
    static const wchar_t id[] = L"ROOT\\winvdisks\0";      /* a REG_MULTI_SZ */
    SP_DEVINFO_DATA dev = { sizeof(dev) };
    wchar_t full[MAX_PATH], cls[MAX_CLASS_NAME_LEN];
    BOOL reboot = FALSE, found = FALSE;
    ULONG status = 0, problem = 0;
    HDEVINFO set;
    GUID guid;
    DWORD len = GetFullPathNameW(inf, ARRAYSIZE(full), full, NULL);

    if (!len || len >= ARRAYSIZE(full))
        return usage();
    if (!SetupDiGetINFClassW(full, &guid, cls, ARRAYSIZE(cls), NULL)) {
        fwprintf(stderr, L"%ls: error 0x%lx\n", full, GetLastError());
        return 1;
    }
    set = SetupDiGetClassDevsW(&guid, L"ROOT", NULL, 0);
    if (set == INVALID_HANDLE_VALUE)
        goto fail;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        wchar_t have[256] = { 0 };

        found = SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, NULL, (BYTE *)have,
                                                  sizeof(have) - 2 * sizeof(wchar_t), NULL) && !_wcsicmp(have, id);
    }
    if (!found && (!SetupDiCreateDeviceInfoW(set, cls, &guid, NULL, NULL, DICD_GENERATE_ID, &dev) ||
                   !SetupDiSetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, (const BYTE *)id, sizeof(id)) ||
                   !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev)))
        goto fail;
    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, id, full, INSTALLFLAG_FORCE, &reboot)) {
        DWORD err = GetLastError();

        if (!found)
            SetupDiCallClassInstaller(DIF_REMOVE, set, &dev);
        SetLastError(err);
        goto fail;
    }
    if (reboot) {                       /* an older driver may still be the one that runs */
        wprintf(L"installed, restart needed\n");
        return ERROR_SUCCESS_REBOOT_REQUIRED;
    }
    if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS || !(status & DN_STARTED)) {
        fwprintf(stderr, L"installed, but the driver does not run: problem code %lu\n", problem);
        return 1;
    }
    wprintf(L"installed\n");
    return 0;
fail:
    fwprintf(stderr, L"install: error 0x%lx\n", GetLastError());
    return 1;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc >= 3 && !wcscmp(argv[1], L"attach"))
        return attach(argc - 2, argv + 2);
    if (argc >= 3 && !wcscmp(argv[1], L"boot"))
        return boot(argc - 2, argv + 2);
    if (argc >= 4 && !wcscmp(argv[1], L"create"))
        return create(argc - 2, argv + 2, FALSE);
    if (argc >= 5 && !wcscmp(argv[1], L"remove"))
        return create(argc - 2, argv + 2, TRUE);
    if (argc == 3 && !wcscmp(argv[1], L"detach"))
        return detach(argv[2], FALSE);
    if (argc == 4 && !wcscmp(argv[1], L"detach") && !wcscmp(argv[2], L"-f"))
        return detach(argv[3], TRUE);
    if (argc == 3 && !wcscmp(argv[1], L"install"))
        return install(argv[2]);
    if (argc == 2 && !wcscmp(argv[1], L"list"))
        return list();
    return usage();
}
