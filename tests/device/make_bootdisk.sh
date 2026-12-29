#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# make_bootdisk.sh PE.iso DRIVERDIR OUTDIR [FILESYSTEM] [FORMAT]
# Make the two disks for starting Windows from a virtual disk in QEMU (boot_vm.sh):
# OUTDIR may not have any of what this makes: nothing there is overwritten or removed.
#   OUTDIR/firmware.raw  what the virtual disk holds. The firmware and the boot manager read it, through virtio, which
#                        Windows has no driver for. In real life the firmware finds the image by itself.
#   OUTDIR/disk.raw      a disk with one partition, of FILESYSTEM (f2fs), and on it "/Virtual Disks/Windows.vhdx" with
#                        the same content. Windows can only get at its system through winvdisks.sys.
# The system is the PE, unpacked onto NTFS ("flat boot"), so it writes to its disk like any other Windows.
# DRIVERDIR: winvdisks.sys, signed, and the tools. Needs root, wimlib, ntfs-3g, hivexregedit, qemu-img.
set -euo pipefail
here=$(dirname "$(realpath "$0")")     # boot.cmd and winpeshl-boot.ini are next to this, with the CR LF line ends they need
for f in "$here/boot.cmd" "$here/winpeshl-boot.ini"; do
    [ -s "$f" ] && ! grep -qv $'\r$' "$f" || { echo "make_bootdisk: $f is not there with CR LF line ends" >&2; exit 1; }
done
iso=$(realpath "$1"); drv=$(realpath "$2"); mkdir -p "$3"; cd "$3"; fs=${4:-f2fs}; format=${5:-vhdx}
part=77766469-736b-4000-9000-000000000001
for f in m i t firmware.raw disk.raw pristine.raw; do [ ! -e $f ] || { echo "$3 has $f already: nothing is made" >&2; exit 1; }; done
loop=
done=
cleanup() { [ -n "$done" ] || rm -f firmware.raw disk.raw pristine.raw; for m in m i; do mountpoint -q $m && umount $m; done; [ -z "$loop" ] || losetup -d "$loop"; rm -rf m i t; }
trap cleanup EXIT
mkdir m i t
mount -o ro,loop "$iso" i
wim=$(find i -iname boot.wim)
# make_winpe.sh changes the image that boots: what is unpacked here has to be that one.
boot=$(wimlib-imagex info "$wim" | sed -n 's/^Boot Index: *//p')
[ "$boot" = 1 ] || { echo "boot.wim boots image ${boot:-none}, and this unpacks image 1" >&2; exit 1; }
truncate -s 3900M firmware.raw
printf 'label: gpt\nsize=200M, type=uefi, name=EFI\ntype=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=Windows\n' | sfdisk -q firmware.raw
loop=$(losetup -fP --show firmware.raw)
mkfs.vfat -F 32 -n ESP "${loop}p1" >/dev/null; mkfs.ntfs -q -F -f -L Windows "${loop}p2"
wimlib-imagex apply "$wim" 1 "${loop}p2" >/dev/null 2>&1

if modinfo ntfs3 >/dev/null 2>&1; then mount -t ntfs3 "${loop}p2" m; else ntfs-3g "${loop}p2" m; fi    # not every kernel has it
sys=$(find m -ipath 'm/windows/system32' -maxdepth 2)
cp "$drv/winvdisks.sys" "$sys/drivers/"
mkdir m/wvd; cp "$drv"/{wvdctl,disksum,kdlog}.exe m/wvd/
cp "$here/boot.cmd" m/wvd/boot.cmd
cp "$here/winpeshl-boot.ini" "$sys/winpeshl.ini"
hive=$(find "$sys/config" -maxdepth 1 -iname SYSTEM)
sz() { python3 -c "import sys;print('hex(%s):'%sys.argv[1]+','.join('%02x'%b for b in (sys.argv[2].replace('|','\0')+'\0').encode('utf-16le')))" "$1" "$2"; }
cat > t/sys.reg <<EOF
Windows Registry Editor Version 5.00

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\winvdisks]
"Type"=dword:00000001
"Start"=dword:00000000
"ErrorControl"=dword:00000001
"Group"=$(sz 1 "Extended Base")
"ImagePath"=$(sz 2 'System32\drivers\winvdisks.sys')

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\winvdisks\\Parameters]

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\winvdisks\\Parameters\\Boot]
"Disk"=$(sz 7 "partition={$part}|path=/Virtual Disks/Windows.$format|format=$format|writable|")

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ROOT\\WINVDISKS]

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ROOT\\WINVDISKS\\0000]
"DeviceDesc"=$(sz 1 "AuxiliaryOS Virtual Disk Bus")
"HardwareID"=$(sz 7 'ROOT\winvdisks|')
"ClassGUID"=$(sz 1 '{4d36e97d-e325-11ce-bfc1-08002be10318}')
"Service"=$(sz 1 winvdisks)
"ConfigFlags"=dword:00000000
"Capabilities"=dword:00000000

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Control\\CrashControl]
"AutoReboot"=dword:00000000
"DisplayParameters"=dword:00000001
EOF
cp "$hive" t/SYSTEM; hivexregedit --merge --prefix 'HKEY_LOCAL_MACHINE\SYSTEM' t/SYSTEM t/sys.reg; cat t/SYSTEM > "$hive"
umount m

mount "${loop}p1" m
mkdir -p m/EFI/Boot m/EFI/Microsoft/Boot
cp "$(find i -ipath '*/efi/boot/bootaa64.efi')" m/EFI/Boot/bootaa64.efi
cp "$(find i -ipath '*/efi/microsoft/boot/bcd')" t/bcd; chmod u+w t/bcd
hivexregedit --export t/bcd '\' > t/bcd.txt
entry=$(sed -n 's/^\[\\Objects\\\({[^}]*}\)\\Elements\\22000002\]\r*$/\1/p' t/bcd.txt)
# The PE is started from its partition instead of a RAM disk: device and osdevice name it by its GUIDs.
sfdisk -J firmware.raw > t/parts.json
device=$(python3 - <<'EOF'
import json, uuid
t = json.load(open('t/parts.json'))['partitiontable']
part, disk = uuid.UUID(t['partitions'][1]['uuid']).bytes_le, uuid.UUID(t['id']).bytes_le
b = bytes(16) + bytes([6, 0, 0, 0, 0, 0, 0, 0, 0x48, 0, 0, 0, 0, 0, 0, 0]) + part + bytes(8) + disk + bytes(16)
print('hex(3):' + ','.join('%02x' % x for x in b))
EOF
)
{ echo 'Windows Registry Editor Version 5.00'
  for e in "11000001 $device" "21000001 $device" "16000049 hex(3):01" "26000091 hex(3):01" "250000e0 hex(3):01,00,00,00,00,00,00,00"; do
      printf '\n[\\Objects\\%s\\Elements\\%s]\n"Element"=%s\n' "$entry" "${e%% *}" "${e#* }"; done; } > t/bcd.reg
hivexregedit --merge t/bcd t/bcd.reg; cp t/bcd m/EFI/Microsoft/Boot/BCD
umount m; losetup -d "$loop"; loop=

# The same with other GUIDs, as Windows would not take two disks with the same ones.
cp --sparse=always firmware.raw pristine.raw; sgdisk -G pristine.raw >/dev/null
case $format in
    vhdx) qemu-img create -q -f vhdx -o subformat=dynamic,block_size=32M t/w.vhdx 3900M; opt="-n -O vhdx";;
    vhd) opt="-O vpc -o subformat=fixed,force_size=on";;
    qcow2) opt="-O qcow2 -o preallocation=full";;
    raw) opt="-O raw";;
esac
# Every block of the image has to exist, as nothing can be allocated later: -S 0 writes the zeros, too.
qemu-img convert -f raw -S 0 $opt firmware.raw t/w.$format
truncate -s 6G disk.raw
printf 'label: gpt\nsize=5900M, type=linux, uuid=%s, name=data\n' "$part" | sfdisk -q disk.raw
loop=$(losetup -fP --show disk.raw); p=${loop}p1
case $fs in
    f2fs) mkfs.f2fs -q -f -g android $p; type=f2fs;;
    ext4) mkfs.ext4 -q $p; type=ext4;;
    ntfs) mkfs.ntfs -q -F -f $p; type=ntfs3;;
    fat32) mkfs.vfat -F 32 $p; type=vfat;;
esac >/dev/null
mount -t $type $p m; mkdir "m/Virtual Disks"
ls -l t/w.$format; df -m m | tail -1
cp --sparse=never t/w.$format "m/Virtual Disks/Windows.$format"; sync; umount m
losetup -d "$loop"; loop=
done=1
ls -l
# What is tested
grep -a '^DriverVer' "$drv/winvdisks.inf" 2>/dev/null | tr -d '\r' | sed 's/^/winvdisks.inf: /' || echo "DRIVERDIR has no winvdisks.inf with a DriverVer: version unknown"
