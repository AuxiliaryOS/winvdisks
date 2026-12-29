/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Between wvdhide.sys, which keeps the disk of the decrypted userdata from Windows, and winvdisks.sys, which reads the images
 * on it. Kernel mode only. Either one works without the other, and with an older or newer one.
 */
#ifndef WVDHIDE_H
#define WVDHIDE_H

/*
 * winvdisks.sys that can use a hidden disk has this callback object while it is loaded. Without it wvdhide.sys hides nothing:
 * a disk that nobody can read would be lost, and Windows would not start when its image is on it.
 */
#define WVDHIDE_READER L"\\Callback\\AuxVdisksReader1"

/* The control device of wvdhide.sys */
#define WVDHIDE_DEVICE L"\\Device\\AuxVdisksHide"

/* in: ULONG WVDHIDE_VERSION, out: WVDHIDE_LIST */
#define IOCTL_WVDHIDE_LIST CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS)
/*
 * in: ULONG WVDHIDE_VERSION. winvdisks.sys is being unloaded: the hidden disks become ordinary ones, as whatever is loaded
 * next may not know of this. They stay so until they are started again. An error: at least one was not given back in full; that is
 * tried again with the next call, and State\Disk says "not given back: restart" until then.
 */
#define IOCTL_WVDHIDE_RELEASE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define WVDHIDE_VERSION 1u
#define WVDHIDE_MOST 8

typedef struct WVDHIDE_DISK {
    PDEVICE_OBJECT disk;                /* of disk.sys: requests go here */
    PVOID context;
    void (*release)(PVOID context);     /* once, at PASSIVE_LEVEL; until then the disk is not removed by request */
} WVDHIDE_DISK;

typedef struct WVDHIDE_LIST {
    ULONG count;                        /* all there are; what is over WVDHIDE_MOST is not in disks */
    WVDHIDE_DISK disks[WVDHIDE_MOST];
} WVDHIDE_LIST;

#endif
