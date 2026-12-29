#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""hide_offline.py WINDOWS [DRIVERDIR] / hide_offline.py --undo WINDOWS

Put wvdhide.sys on an installed Windows that is not running, so that the disk of the decrypted userdata is hidden from the next
start on. WINDOWS: the folder that holds "Windows", mounted writable. DRIVERDIR: the signed wvdhide.sys and winvdisks.sys.
These are the steps for the App, in this order. --undo takes them back, in the reverse order: the value of the device goes first,
as a device whose UpperFilters names a missing driver does not start.

Exit 0: done. 3: files and services are there, but this system has not seen the disk yet (no Enum key): add wvdhide.inf with
dism /add-driver instead of the value. 1: failed, nothing more is done.
"""
import os
import shutil
import struct
import sys

import hivex

REG_SZ, REG_EXPAND_SZ, REG_DWORD, REG_MULTI_SZ = 1, 2, 4, 7
FILTER = "wvdhide"
HARDWARE = "SCSI\\DiskClassFunAndroid_userdata"


def child_of(folder, name):
    """A file or folder, whatever the case of its name on this file system."""
    for entry in os.listdir(folder):
        if entry.lower() == name.lower():
            return os.path.join(folder, entry)
    return None


def path_of(root, *names):
    for name in names:
        root = child_of(root, name)
        if root is None:
            sys.exit("hide_offline: no " + "/".join(names))
    return root


def text(value):
    return value.decode("utf-16le").rstrip("\0")


def multi(value):
    return [s for s in value.decode("utf-16le").split("\0") if s]


def value_of(h, node, key):
    """(type, bytes) or None"""
    for v in h.node_values(node):
        if h.value_key(v).lower() == key.lower():
            return h.value_value(v)
    return None


def dword(key, number):
    return {"key": key, "t": REG_DWORD, "value": struct.pack("<I", number)}


def string(key, s, kind=REG_SZ):
    return {"key": key, "t": kind, "value": (s + "\0").encode("utf-16le")}


def strings(key, items):
    return {"key": key, "t": REG_MULTI_SZ, "value": ("".join(s + "\0" for s in items) + "\0").encode("utf-16le")}


def child(h, node, name):
    found = h.node_get_child(node, name)
    return found if found else None


def control_sets(h):
    """The sets that the next start may take: Current and Default of Select."""
    select = child(h, h.root(), "Select")
    numbers = set()
    for key in ("Current", "Default"):
        v = value_of(h, select, key)
        if v:
            numbers.add(struct.unpack("<I", v[1])[0])
    return [child(h, h.root(), "ControlSet%03d" % n) for n in sorted(numbers)]


def devices(h, control_set):
    """The keys of every instance of the disk that this system has seen"""
    enum = child(h, control_set, "Enum")
    scsi = child(h, enum, "SCSI") if enum else None
    if not scsi:
        return
    for device in h.node_children(scsi):
        for instance in h.node_children(device):
            v = value_of(h, instance, "HardwareID")
            if v and any(s.lower().startswith(HARDWARE.lower()) for s in multi(v[1])):
                yield instance


def set_filter(h, instance, on):
    v = value_of(h, instance, "UpperFilters")
    have = multi(v[1]) if v else []
    want = [s for s in have if s.lower() != FILTER]
    if on:
        want.append(FILTER)
    if want == have:
        return
    # hivex has no call that removes one value: all others are written back.
    others = []
    for old in h.node_values(instance):
        key = h.value_key(old)
        if key.lower() != "upperfilters":
            kind, data = h.value_value(old)
            others.append({"key": key, "t": kind, "value": data})
    if want:
        others.append(strings("UpperFilters", want))
    h.node_set_values(instance, others)


def service(h, services, name):
    found = child(h, services, name)
    return found if found else h.node_add_child(services, name)


def main(argv):
    undo = argv[:1] == ["--undo"]
    if undo:
        argv = argv[1:]
    group = "Boot Bus Extender"
    if argv[:1] == ["--group"]:     # for the test of the load order only
        group, argv = argv[1], argv[2:]
    if not argv or len(argv) > 2:
        sys.exit(__doc__)
    system32 = path_of(argv[0], "Windows", "System32")
    drivers = path_of(system32, "drivers")
    hive = path_of(system32, "config", "SYSTEM")

    if not undo:    # 1. the files
        if len(argv) != 2:
            sys.exit(__doc__)
        for name in ("wvdhide.sys", "winvdisks.sys"):
            to = child_of(drivers, name) or os.path.join(drivers, name)
            shutil.copyfile(os.path.join(argv[1], name), to)

    h = hivex.Hivex(hive, write=True)
    seen = 0
    for control_set in control_sets(h):
        services = child(h, control_set, "Services")
        winvdisks = child(h, services, "winvdisks")
        if not winvdisks:
            sys.exit("hide_offline: winvdisks is not installed in this system")
        if not undo:
            # 2. the service of the filter
            key = service(h, services, FILTER)
            h.node_set_value(key, dword("Type", 1))
            h.node_set_value(key, dword("Start", 0))
            h.node_set_value(key, dword("ErrorControl", 1))
            h.node_set_value(key, string("Group", "PnP Filter"))
            h.node_set_value(key, string("ImagePath", "system32\\drivers\\wvdhide.sys", REG_EXPAND_SZ))
            # 3. winvdisks is loaded before the disk is started
            h.node_set_value(winvdisks, string("Group", group))
        # 4. the value of the device, last when it is added and first when it is removed
        for instance in list(devices(h, control_set)):
            set_filter(h, instance, not undo)
            seen += 1
        if undo:
            h.node_set_value(winvdisks, string("Group", "Extended Base"))
            key = child(h, services, FILTER)
            if key:
                h.node_delete_child(key)
    h.commit(None)

    if undo:
        old = child_of(drivers, "wvdhide.sys")
        if old:
            os.remove(old)
        return 0
    print("hide_offline: %d device keys" % seen)
    return 0 if seen else 3


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
