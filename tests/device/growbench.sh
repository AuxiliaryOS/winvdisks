#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# growbench.sh PE.iso DRIVERS DIR [COUNT]: how fast an empty dynamic VHDX with blocks of 2 MiB grows in Windows (WinPE, KVM), on an
# f2fs made as Android does. COUNT images, one after the other: "seq write 1M qd1" is the growing, "qd8" writes over what is there.
# For comparing versions of the drivers on one machine that does nothing else: a flush costs there what the disk of the host needs.
# DRIVERS: winvdisks.{inf,sys,cat}, cert.reg, wvdctl.exe, bench.exe, kdlog.exe. CPUS, MEM: of the machine. Needs root.
set -euo pipefail
here=$(dirname "$(realpath "$0")"); iso=$(realpath "$1"); drv=$(realpath "$2"); mkdir -p "$3"; cd "$3"; count=${4:-3}
[ -z "$(ls -A)" ] || { echo "$3 is not empty" >&2; exit 2; }
d=; q=
cleanup() { [ -z "$q" ] || kill "$q" 2>/dev/null || true; ! mountpoint -q m || umount m; [ -z "$d" ] || losetup -d "$d" || true; }
trap cleanup EXIT
mkdir payload m
cp "$drv"/{winvdisks.sys,winvdisks.inf,winvdisks.cat,cert.reg,wvdctl.exe,bench.exe,kdlog.exe,disksum.exe} payload/
cp "$here/growbench.cmd" payload/test.cmd
truncate -s 14G disk.raw
printf 'size=200M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\ntype=linux, uuid=77766469-736b-4000-9000-000000000001\n' | sfdisk -q --label gpt disk.raw
d=$(losetup -fP --show disk.raw); udevadm settle
mkfs.vfat -n WVDOUT "${d}p1" > /dev/null
bash "$here/../../fs/mkfs_android.sh" "${d}p2"
mount "${d}p2" m
sum=$(head -c 4G /dev/zero | sha256sum | cut -d' ' -f1)
for i in $(seq "$count"); do
    qemu-img create -q -f vhdx -o subformat=dynamic,block_size=2M "m/g$i.vhdx" 4G
    printf '%s %s /g%d.vhdx\r\n' "$sum" $((4 << 30)) "$i" >> payload/grow.txt
done
sync -f m; umount m
printf 'growbench.txt\r\n' > payload/outname.txt
mount "${d}p1" m; : > m/growbench.txt; umount m; losetup -d "$d"; d=
bash "$here/make_winpe.sh" "$iso" payload pe.img > make.log 2>&1
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
taskset -c "${CPUS:-4-7}" qemu-system-aarch64 -name winvdisks-growbench -M virt,gic-version=host,highmem=on -cpu host -accel kvm -smp 4 -m "${MEM:-4G}" \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd -drive if=pflash,format=raw,file=vars.fd \
    -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
    -drive if=none,id=pe,format=raw,file=pe.img,snapshot=on -device virtio-blk-pci,drive=pe,bootindex=1 \
    -drive if=none,id=disk,format=raw,file=disk.raw,cache=none,discard=unmap -device nvme,drive=disk,serial=wvdtest \
    -serial file:serial.txt -monitor unix:mon,server,nowait &
q=$!; SECONDS=0; n=0
ask() { printf '%s\n' "$1" | timeout 5 socat - unix-connect:mon; }
while kill -0 $q 2>/dev/null && [ $SECONDS -lt 600 ]; do
    sleep 5; n=$((n + 1)); ask "screendump screen-$(printf %03d $n).ppm" > /dev/null 2>&1 || true
done
if kill -0 $q 2>/dev/null; then
    echo "FAIL: time is up, see the last screen and state.txt"
    { ask 'info registers -a'; ask 'info blockstats'; } > state.txt 2>&1 || true
fi
kill $q 2>/dev/null || true; wait $q 2>/dev/null || true; q=
d=$(losetup -rfP --show disk.raw); udevadm settle
mount -o ro "${d}p1" m; tr -d '\r' < m/growbench.txt > out.txt; umount m; losetup -d "$d"; d=
grep "^GROW\|^FAIL\|^RESULT" out.txt || true
grep -q '^RESULT done' out.txt
