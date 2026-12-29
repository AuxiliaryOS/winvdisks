#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# make_realdisk.sh BOOTDIR UFSDIR: after make_bootdisk.sh BOOTDIR, make BOOTDIR/target.raw: the same system with wvdufs.sys
# installed as a boot driver, by the DISM of that system running in QEMU. UFSDIR: the signed wvdufs.sys, .inf, .cat.
# target.raw is replaced only if DISM of this run succeeded and the system said so; the one before it stays as
# target.raw.old. Everything on the way is in a folder of this run, BOOTDIR/realdisk.*, which stays with the screen and the
# serial port of the start and, if the run fails, with what the system wrote.
set -euo pipefail
ufs=$(realpath "$2"); here=$(dirname "$(realpath "$0")"); cd "$1"
[ -s "$here/offline.cmd" ] && ! grep -qv $'\r$' "$here/offline.cmd" || { echo "make_realdisk: $here/offline.cmd is not there with CR LF line ends" >&2; exit 1; }
w=$(mktemp -d "$PWD/realdisk.XXXXXX")
# Only what this run has mounted or attached is noted, and only that is released.
mounted=; loop=; published=     # not $? in cleanup: it is 0 when a signal ends the script
keep=; state="target.raw, target.raw.old and result.txt are as they were"
cleanup() {
    if [ -n "$keep" ] && [ "$keep" -ef target.raw ]; then rm -f "$keep"; fi     # the second name made by this run
    if [ -n "$mounted" ] && umount "$w/m"; then mounted=; fi
    if [ -n "$loop" ] && losetup -d "$loop"; then loop=; fi
    [ -n "$mounted" ] || rm -f "$w/target.raw.part" "$w/after.raw"
    rmdir "$w/m" "$w" 2>/dev/null || true
    [ -n "$published" ] || [ ! -d "$w" ] || printf 'make_realdisk: %s\nmake_realdisk: the files of this run are in %s\n' "$state" "$w" >&2
}
trap cleanup EXIT
run=$(date +%m%d%H%M%S)$RANDOM
# The result is read from disk.raw below as f2fs and VHDX: of make_bootdisk.sh with another FILESYSTEM or FORMAT it cannot be.
mkdir "$w/m"
[ "$(blkid -p -o value -s TYPE --offset 1048576 disk.raw)" = f2fs ] || { echo "make_realdisk: disk.raw is not of FILESYSTEM f2fs" >&2; exit 1; }
loop=$(losetup -f --show -o 1048576 disk.raw); mount -t f2fs "$loop" "$w/m"; mounted=1
[ -f "$w/m/Virtual Disks/Windows.vhdx" ] || { echo "make_realdisk: disk.raw is not of FORMAT vhdx" >&2; exit 1; }
umount "$w/m"; mounted=; losetup -d "$loop"; loop=
cp --sparse=always pristine.raw "$w/target.raw.part"
loop=$(losetup -fP --show "$w/target.raw.part"); mount -t ntfs3 "${loop}p2" "$w/m"; mounted=1
mkdir -p "$w/m/wvd/ufs" "$w/m/wvd/tmp"; cp "$ufs"/wvdufs.{sys,inf,cat} "$w/m/wvd/ufs/"
cp "$here/offline.cmd" "$w/m/wvd/offline.cmd"
printf '%s\r\n' "$run" > "$w/m/wvd/run.txt"
umount "$w/m"; mounted=; losetup -d "$loop"; loop=
# In a folder of its own: boot_vm.sh does not start where an earlier start has left its files.
vm=$w/vm; mkdir "$vm"; ln -s ../../disk.raw ../../firmware.raw ../target.raw.part "$vm/"
PRISTINE=target.raw.part bash "$here/boot_vm.sh" "$vm" 1500
echo "the screen and the serial port of that start: $vm"
# What the system wrote is on its virtual disk.
loop=$(losetup -f --show -o 1048576 disk.raw); mount -t f2fs "$loop" "$w/m"; mounted=1
qemu-img convert -O raw "$w/m/Virtual Disks/Windows.vhdx" "$w/after.raw"; umount "$w/m"; mounted=; losetup -d "$loop"; loop=
loop=$(losetup -fP --show -r "$w/after.raw"); mount -o ro -t ntfs3 "${loop}p2" "$w/m"; mounted=1
cp "$w/m/wvd/result.txt" "$w/"; umount "$w/m"; mounted=; losetup -d "$loop"; loop=; rm "$w/after.raw"
# The GUIDs of firmware.raw again: its boot configuration names them.
python3 - "$w/target.raw.part" <<'EOF'
import json, sys, subprocess as s
t = json.loads(s.check_output(['sfdisk', '-J', 'firmware.raw']))['partitiontable']
s.check_call(['sfdisk', '-q', '--disk-id', sys.argv[1], t['id']])
for i, p in enumerate(t['partitions'], 1):
    s.check_call(['sfdisk', '-q', '--part-uuid', sys.argv[1], str(i), p['uuid']])
EOF
iconv -f gbk -t utf-8 -c "$w/result.txt" | tr -d '\r' || true     # -c drops what it cannot convert, and may say so
no() { echo "make_realdisk: $1, see $w/result.txt: target.raw is not replaced" >&2; exit 1; }
grep -aq "^OFFLINE run=$run " "$w/result.txt" || no "OFFLINE of this run did not run"
grep -aqE "^OFFLINE run=$run rc=0.?$" "$w/result.txt" || no "DISM did not add wvdufs"
grep -aq "^RESULT done" "$w/result.txt" || no "the system reports a failure"
# The one before gets a second name, which then becomes target.raw.old, and the new one takes its name: each step is one
# rename, there is a target.raw at every moment and the last .old is not lost before the next one is there. result.txt comes
# last, so it never speaks of a target.raw that is not there.
if [ -e target.raw ] && ! [ target.raw -ef target.raw.old ]; then
    keep=target.raw.${w##*.}
    ln target.raw "$keep"
    mv -f "$keep" target.raw.old
    state="target.raw and result.txt are as they were; target.raw.old is now a second name of that target.raw"
fi
mv "$w/target.raw.part" target.raw
state="target.raw is of this run; result.txt is NOT, that of this run is $w/result.txt"
cp "$w/result.txt" result.txt; published=1
grep -a '^DriverVer' "$ufs/wvdufs.inf" | tr -d '\r' | sed 's/^/wvdufs.inf: /' || echo "wvdufs.inf has no DriverVer line"     # what is tested
