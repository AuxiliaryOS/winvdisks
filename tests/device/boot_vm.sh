#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# boot_vm.sh DIR [SECONDS]: start the disks of make_bootdisk.sh in QEMU, emulated, and show what the system wrote.
# PRISTINE: another file for the second disk, which is written to then.
# DIR/screen-*.png shows the screen on the way, DIR/result.txt is the end.
# Exit status 0 only if the system shut QEMU down in time.
cd "$1" || exit 1
limit=${2:-3600}; fs=$(blkid -p -o value -s TYPE --offset 1048576 disk.raw)
# Nothing that is there is removed or written over: move what an earlier run left.
for f in mon vars.fd serial.txt screen-*; do
    [ ! -e "$f" ] && [ ! -L "$f" ] || { echo "boot_vm: $PWD has $f already: nothing is started" >&2; exit 1; }
done
trap 'rm -f mon vars.fd' EXIT     # made by this run
cp /usr/share/edk2/aarch64/QEMU_VARS.fd vars.fd
qemu-system-aarch64 -name winvdisks-boot -M virt,gic-version=3,highmem=on -cpu max,pauth-impdef=on -accel tcg,thread=multi -smp 4 -m 4G \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/edk2/aarch64/QEMU_CODE.fd -drive if=pflash,format=raw,file=vars.fd \
    -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
    -drive if=none,id=fw,format=raw,file=firmware.raw,snapshot=on -device virtio-blk-pci,drive=fw,bootindex=1 \
    -drive if=none,id=disk,format=raw,file=disk.raw,cache=writeback -device nvme,drive=disk,serial=wvdtest \
    -drive if=none,id=pristine,format=raw,file=${PRISTINE:-pristine.raw,snapshot=on} -device nvme,drive=pristine,serial=pristine \
    -serial file:serial.txt -monitor unix:mon,server,nowait &
q=$!; n=0
while kill -0 $q 2>/dev/null && [ $SECONDS -lt $limit ]; do
    sleep 30; n=$((n + 1))
    echo "screendump screen-$(printf %03d $n).ppm" | timeout 5 socat - unix-connect:mon >/dev/null 2>&1
done
if kill -0 $q 2>/dev/null; then
    kill $q; wait $q 2>/dev/null
    echo "boot_vm: TIME IS UP after $SECONDS s" >&2; exit 1
fi
wait $q || { r=$?; echo "boot_vm: QEMU failed with $r after $SECONDS s" >&2; exit $r; }
echo "ended after $SECONDS s"
