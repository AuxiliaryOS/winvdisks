#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# vm_test.sh PE.iso PAYLOAD DIR [SECONDS]: PAYLOAD (the signed driver, cert.reg, the tools) with vmtest.cmd in WinPE, in QEMU, emulated. Its
# ONLY="f2fs:102 vhd qcow2" leaves out other cases of getting smaller. Its
# disk has a FAT for the output, an ext4 and an f2fs. Afterwards fsck and QEMU look at what is there. Needs root for loop devices.
# DIR has to be new or empty. Exit 1: failed; 2: cases were left out; 3: passed, but for the stop code, which nobody has seen yet.
# SCRIPT=test.cmd runs that instead, with the images of make_payload.sh and make_grow.sh, which it makes here; its disk has only
# the FAT for the output. Exit 0: passed; 1: failed; 2: cases were left out.
set -euo pipefail
script=${SCRIPT:-vmtest.cmd}
case $script in vmtest.cmd|test.cmd) ;; *) echo "SCRIPT is vmtest.cmd or test.cmd, not $script" >&2; exit 1;; esac
here=$(dirname "$(realpath "$0")"); iso=$(realpath "$1"); pay=$(realpath "$2"); mkdir -p "$3"; cd "$3"; limit=${4:-5400}
[ -z "$(ls -A)" ] || { echo "$3 is not empty" >&2; exit 1; }
mkdir -p payload m; cp "$pay"/{winvdisks.sys,winvdisks.inf,winvdisks.cat,cert.reg,wvdctl.exe,disksum.exe,kdlog.exe} payload/; cp "$here/$script" payload/test.cmd
if [ $script = test.cmd ]; then
    bash "$here/make_payload.sh" payload > payload.log; bash "$here/make_grow.sh" "$PWD/payload/grow.qcow2" >> payload.log
else
    cp "$pay/threadio.exe" payload/
    [ -z "${ONLY:-}" ] || printf '%s\r\n' "$ONLY" > payload/only.txt; : > payload/expected.txt
fi
out=wvd-out-$(date +%m%d%H%M%S)$RANDOM.txt; printf '%s\r\n' "$out" > payload/outname.txt     # the output of this run
bash "$here/make_winpe.sh" "$iso" payload pe.img 2>&1 | tail -1
fat='size=200M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n'
if [ $script = test.cmd ]; then
    truncate -s 210M disk.raw
    printf "$fat" | sfdisk -q --label gpt disk.raw
else
    truncate -s 9G disk.raw
    printf "${fat}size=4G, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=77766469-736b-4000-8000-000000000101\nsize=4G, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=77766469-736b-4000-8000-000000000102\n" | sfdisk -q --label gpt disk.raw
fi
d=$(losetup -fP --show disk.raw); trap 'mountpoint -q m && umount m; [ -n "$d" ] && losetup -j disk.raw | grep -q "^$d:" && losetup -d "$d" || true' EXIT; udevadm settle
mkfs.vfat -n WVDOUT ${d}p1 >/dev/null
mount ${d}p1 m; : > m/$out; umount m
if [ $script = vmtest.cmd ]; then
    mkfs.ext4 -q ${d}p2; bash "$here/../../fs/mkfs_android.sh" ${d}p3
    for p in 2 3; do mount ${d}p$p m; head -c 3G /dev/urandom > m/fill; sync -f m; rm m/fill; umount m; done
fi
losetup -d $d; d=
cp /usr/share/edk2/aarch64/QEMU_VARS.fd vars.fd
qemu-system-aarch64 -name winvdisks-vmtest -M virt,gic-version=3,highmem=on -cpu max,pauth-impdef=on -accel tcg,thread=multi -smp 4 -m 5G \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/edk2/aarch64/QEMU_CODE.fd -drive if=pflash,format=raw,file=vars.fd \
    -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
    -drive if=none,id=pe,format=raw,file=pe.img,snapshot=on -device virtio-blk-pci,drive=pe,bootindex=1 \
    -drive if=none,id=disk,format=raw,file=disk.raw,cache=writeback,discard=unmap,detect-zeroes=off -device nvme,drive=disk,serial=wvdtest \
    -serial file:serial.txt -monitor unix:mon,server,nowait &
q=$!; n=0; SECONDS=0
while kill -0 $q 2>/dev/null && [ $SECONDS -lt $limit ]; do
    sleep 10; n=$(((n + 1) % 40)); echo "screendump screen-$(printf %02d $n).ppm" | timeout 5 socat - unix-connect:mon >/dev/null 2>&1 || true
done
bad=0
[ $SECONDS -lt $limit ] || { echo "TIME IS UP"; bad=1; }
kill $q 2>/dev/null || true; wait $q 2>/dev/null || true; echo "ended after $SECONDS s"
d=$(losetup -fP --show disk.raw); udevadm settle
mount -o ro ${d}p1 m; tr -d '\r' < m/$out > out.txt; [ ! -e m/$out.flush ] || tr -d '\r' < m/$out.flush > flush.txt; umount m
# test.cmd: all that it checks is in what the guest says. It counts its checks itself and says OK only for all of them.
if [ $script = test.cmd ]; then
    grep '^FAIL' out.txt && bad=1
    # The last line of run.cmd: without it the output may be cut off, and the run did not finish.
    grep -q '^END flush 0' out.txt || { echo "FAIL: the run did not finish: no END line of run.cmd, or its flush failed"; bad=1; }
    result=$(grep '^RESULT ' out.txt || true); echo "${result:-no RESULT from the guest}"
    case $result in
        *" verdict=INCOMPLETE") [ $bad = 1 ] || bad=2;;
        *" failed=0 "*" skipped=0 verdict=OK") ;;
        *) bad=1;;
    esac
    case $bad in 0) echo "PASSED";; 2) echo "INCOMPLETE: cases were left out";; *) echo "FAILED";; esac
    exit $bad
fi
e2fsck -p -E journal_only ${d}p2 >/dev/null 2>&1 || true; e2fsck -fn ${d}p2 > fsck.ext4 2>&1 && echo "ok fsck ext4" || { echo "FAIL fsck ext4"; head -5 fsck.ext4; bad=1; }
if fsck.f2fs --dry-run ${d}p3 > fsck.f2fs 2>&1 && ! grep -E '\[Fail|ASSERT' fsck.f2fs; then echo "ok fsck f2fs"; else echo "FAIL fsck f2fs"; bad=1; fi
for p in 2 3; do
    mount ${d}p$p m; ls -l m/t || true
    # The images that getting smaller leaves behind: all of them, or those of ONLY, which names one partition (101: p2)
    want="vhdx vhd qcow2"
    if [ -n "${ONLY:-}" ]; then read -r only rest <<< "$ONLY"; want=; [ "${only#*:}" != 10$((p - 1)) ] || want=$rest; fi
    for x in $want; do
        f=m/t/s.$x; r=0
        [ -e $f ] || { echo "FAIL $f of partition $p is not there"; bad=1; continue; }
        case $x in vhd) qemu-img info -f vpc $f >/dev/null || r=$?;; *) o=$(qemu-img check -f $x $f) || r=$?; echo "$o" | tail -3;; esac
        case $f:$r in *:0|*.qcow2:3) echo "ok $f";; *) echo "FAIL $f"; bad=1;; esac
    done
    umount m
done
# What the guest says about itself
verdict=$(sed -n 's/^RESULT .* verdict=//p' out.txt)
grep '^FAIL' out.txt && bad=1
case $verdict in
    OK) grep -q '^CRASH expected now' out.txt || { echo "FAIL: the last case did not get to its end"; bad=1; };;
    INCOMPLETE) [ $bad = 1 ] || bad=2;;      # the guest leaves the last case out then
    *) echo "FAIL: no clean result from the guest"; bad=1;;
esac
[ $bad != 0 ] || bad=3
last=$(ls -t screen-*.ppm 2>/dev/null | head -1) || true
case $bad in
    2) echo "INCOMPLETE: cases were left out";;
    3) echo "PASSED BUT FOR THE STOP CODE 0x57564446: look at ${last:-the screen, of which there is no dump}";;
    *) echo "FAILED"
       # A guest that did not get to its RESULT may have stopped: the screen says with which code.
       grep -q '^RESULT ' out.txt || echo "no RESULT from the guest: look at ${last:-the screen, of which there is no dump} for a stop code";;
esac
exit $bad
