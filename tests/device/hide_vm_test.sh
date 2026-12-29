#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# hide_vm_test.sh PE.iso PAYLOAD DIR [SECONDS]: hidetest.cmd in WinPE, in QEMU, emulated, as vm_test.sh. The second disk stands for
# the userdata disk, with the vendor ClassFun and the product "Android userdata" and one ext4 partition with an image.
# STANDIN=ahci (default): a SATA disk behind ich9-ahci (storahci is boot-start in the PE), 512-byte sectors, as QEMU has no
# other for it. STANDIN=usb-bot: a scsi-hd behind usb-bot, 4096-byte sectors; usbstor names it USBSTOR\..., which wvdhide.inf
# does not. Exit 2: no result, as the stand-in was not there as the drivers need it.
# PAYLOAD: winvdisks.sys .inf .cat, wvdhide.sys .inf .cat (both signed by the certificate of cert.reg), cert.reg, wvdctl.exe,
# disksum.exe, kdlog.exe. BADGPT=backup or BADGPT=primary: that copy of the partition table of the disk is damaged; the other
# one has to be used, with all checks as without damage. The damaged copy must still be damaged at the end.
# Needs root for loop devices. DIR has to be new or empty. Exit 1: failed.
set -euo pipefail
here=$(dirname "$(realpath "$0")"); iso=$(realpath "$1"); pay=$(realpath "$2"); mkdir -p "$3"; cd "$3"; limit=${4:-5400}
[ -z "$(ls -A)" ] || { echo "$3 is not empty" >&2; exit 1; }
part=77766469-736b-4000-8000-0000000000e1
mkdir -p payload m
cp "$pay"/{winvdisks.sys,winvdisks.inf,winvdisks.cat,wvdhide.sys,wvdhide.inf,wvdhide.cat,cert.reg,wvdctl.exe,disksum.exe,kdlog.exe} payload/
cp "$here/hidetest.cmd" payload/test.cmd
case ${BADGPT:-} in ""|backup|primary) ;; *) echo "BADGPT is backup or primary, not $BADGPT" >&2; exit 1;; esac
case ${STANDIN:-ahci} in
    ahci) sector=512
          standin=(-device ich9-ahci,id=ahci -device 'ide-hd,bus=ahci.0,drive=ud,model=ClassFun Android userdata');;
    usb-bot) sector=4096
          standin=(-device usb-bot,id=bot -device
                   'scsi-hd,bus=bot.0,drive=ud,vendor=ClassFun,product=Android userdata,logical_block_size=4096,physical_block_size=4096');;
    virtio) sector=4096
          standin=(-device virtio-scsi-pci,id=scsi -device
                   'scsi-hd,bus=scsi.0,drive=ud,vendor=ClassFun,product=Android userdata,logical_block_size=4096,physical_block_size=4096')
          cp "${VIOSCSI:?}"/vioscsi.{sys,inf,cat} payload/;;
    *) echo "STANDIN is ahci or usb-bot, not $STANDIN" >&2; exit 1;;
esac

# The image and what it reads as
truncate -s 64M data.raw
for i in 0 17 40; do dd if=/dev/urandom of=data.raw bs=1M seek=$i count=1 conv=notrunc status=none; done
echo "$(sha256sum < data.raw | cut -d' ' -f1) $(stat -c %s data.raw)" > payload/expected.txt
qemu-img convert -f raw -S 0 -O vhdx -o subformat=fixed,block_size=1M data.raw data.vhdx
out=wvd-out-$(date +%m%d%H%M%S)$RANDOM.txt; printf '%s\r\n' "$out" > payload/outname.txt
bash "$here/make_winpe.sh" "$iso" payload pe.img 2>&1 | tail -1

# The disk for the output, and the one that stands for the decrypted userdata. Its partition is of the basic data type: without
# the filter it gets a volume, which Windows offers to format.
truncate -s 210M out.raw
printf 'size=200M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' | sfdisk -q --label gpt out.raw
truncate -s 600M ud.raw
loop=; cleanup() { mountpoint -q m && umount m; [ -z "$loop" ] || losetup -d "$loop"; }; trap cleanup EXIT
loop=$(losetup -fP --show out.raw); udevadm settle
mkfs.vfat -n WVDOUT ${loop}p1 >/dev/null
mount ${loop}p1 m; : > m/$out; umount m; losetup -d "$loop"; loop=
loop=$(losetup -b $sector -f --show ud.raw)
printf 'size=500M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, uuid=%s, name=userdata\n' "$part" | sfdisk -q --label gpt "$loop"
losetup -d "$loop"; loop=
loop=$(losetup -b $sector -fP --show ud.raw); udevadm settle
mkfs.ext4 -q -b 4096 ${loop}p1
mount ${loop}p1 m; mkdir m/winvdisks; cp --sparse=never data.vhdx m/winvdisks/data.vhdx; sync; umount m
losetup -d "$loop"; loop=
# The header of a table: the primary one is in sector 1, the backup in the last one.
damaged=
case ${BADGPT:-} in
    primary) damaged=1;;
    backup) damaged=$(($(stat -c %s ud.raw) / sector - 1));;
esac
[ -z "$damaged" ] || dd if=/dev/zero of=ud.raw bs=$sector seek=$damaged count=1 conv=notrunc status=none

cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
taskset -c "${CPUS:-0-3}" qemu-system-aarch64 -name winvdisks-hidetest -M virt,gic-version=host,highmem=on -cpu host -accel kvm -smp 4 -m 3G \
    -smbios "type=4,manufacturer=Qualcomm,version=winvdisks test" \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.fd -drive if=pflash,format=raw,file=vars.fd \
    -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
    -drive if=none,id=pe,format=raw,file=pe.img,snapshot=on -device virtio-blk-pci,drive=pe,bootindex=1 \
    -drive if=none,id=out,format=raw,file=out.raw,cache=writeback -device nvme,drive=out,serial=wvdout \
    -drive if=none,id=ud,format=raw,file=ud.raw,cache=writeback "${standin[@]}" \
    -serial file:serial.txt -monitor unix:mon,server,nowait &
q=$!; n=0; SECONDS=0
while kill -0 $q 2>/dev/null && [ $SECONDS -lt $limit ]; do
    sleep 2; n=$(((n + 1) % 40)); echo "screendump screen-$(printf %02d $n).ppm" | timeout 5 socat - unix-connect:mon >/dev/null 2>&1 || true
done
bad=0
[ $SECONDS -lt $limit ] || { echo "TIME IS UP"; bad=1; }
kill $q 2>/dev/null || true; wait $q 2>/dev/null || true; echo "ended after $SECONDS s"

loop=$(losetup -fP --show out.raw); udevadm settle
# The words of Windows in it are in the code page of the PE, 936 for the one in use.
mount -o ro ${loop}p1 m; iconv -f GBK -t UTF-8 -c m/$out | tr -d '\r' > out.txt || true; umount m; losetup -d "$loop"; loop=
if grep '^ENVIRONMENT:' out.txt; then
    exit 2                     # nothing was tested
fi
grep '^FAIL' out.txt && bad=1
grep -q '^END flush 0' out.txt || { echo "FAIL: the run did not finish: no END line of run.cmd, or its flush failed"; bad=1; }
result=$(grep '^RESULT ' out.txt || true); echo "${result:-no RESULT from the guest}"
case $result in *" failed=0 "*" verdict=OK") ;; *) bad=1;; esac
# If Windows has written that copy anew, the run has shown nothing about reading without it.
if [ -n "$damaged" ] && ! cmp -s <(dd if=ud.raw bs=$sector skip=$damaged count=1 status=none) <(head -c $sector /dev/zero); then
    echo "FAIL: the damaged partition table was written anew during the run"; bad=1
fi
# The disk as the host finds it: the file system is whole, and the image is what the guest wrote last. The partition by its
# place (1 MiB in), as Linux does not take a table with a damaged copy by itself.
loop=$(losetup -b $sector -o 1048576 --sizelimit 524288000 -f --show ud.raw)
e2fsck -p -E journal_only $loop >/dev/null 2>&1 || true
e2fsck -fn $loop > fsck.ext4 2>&1 || { echo "FAIL fsck ext4"; head -5 fsck.ext4; bad=1; }
mount -o ro $loop m; qemu-img check -q -f vhdx m/winvdisks/data.vhdx || { echo "FAIL data.vhdx"; bad=1; }
qemu-img convert -f vhdx -O raw m/winvdisks/data.vhdx after.raw; umount m; losetup -d "$loop"; loop=
want=$(sed -n 's/^final-sum \([0-9a-f]*\).*/\1/p' out.txt)
if [[ ! $want =~ ^[0-9a-f]{64}$ ]]; then
    echo "FAIL: the guest did not name the sum of what it wrote"; bad=1
elif [ "$(sha256sum < after.raw | cut -d' ' -f1)" != "$want" ]; then
    echo "FAIL: data.vhdx on the disk is not what the guest says"; bad=1
fi
[ $bad = 0 ] && echo PASSED || echo FAILED
exit $bad
