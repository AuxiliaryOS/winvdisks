#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# make_payload.sh DIR: the test images of test.cmd, and expected.txt with the sum that QEMU gives for each. Needs root for
# loop mounts, and gcc for the host test, which makes the differencing images. DIR may hold the driver and the tools already,
# but none of what this makes.
set -euo pipefail
here=$(dirname "$(realpath "$0")")
mkdir -p "$1"; cd "$1"
for f in m tmp.* part.* expected.txt disk.raw dyn.vhd fixed.vhd disk.vhdx zlib.qcow2 zstd.qcow2 empty.vhdx fsdisk.qcow2 par.sum par-*.vhdx dup.sum dup-*.qcow2; do
    [ ! -e "$f" ] || { echo "$1 has $f already: nothing is made" >&2; exit 1; }
done
mkdir m
loop=
trap 'mountpoint -q m && umount m; [ -z "$loop" ] || losetup -d "$loop"; rm -rf m tmp.* part.*' EXIT
add() { # NAME QEMU-FORMAT KIND [GUID PATH]: a line of expected.txt
    qemu-img convert -f "$2" -O raw "$1" tmp.sum
    echo "$3 $(sha256sum < tmp.sum | cut -d' ' -f1) $(stat -c %s tmp.sum) ${4:-$1} ${5:-}" >> tmp.expected
}
: > tmp.expected
truncate -s 64M disk.raw
for i in 0 9 31 50; do dd if=/dev/urandom of=disk.raw bs=1M seek=$i count=2 conv=notrunc status=none; done
add disk.raw raw file
qemu-img convert -f raw -O vpc -o subformat=dynamic disk.raw dyn.vhd; add dyn.vhd vpc file
qemu-img convert -f raw -O vpc -o subformat=fixed,force_size=on disk.raw fixed.vhd; add fixed.vhd vpc file
qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=1M disk.raw disk.vhdx; add disk.vhdx vhdx file
qemu-img convert -f raw -O qcow2 -c disk.raw zlib.qcow2; add zlib.qcow2 qcow2 file
qemu-img convert -f raw -O qcow2 -c -o compression_type=zstd disk.raw zstd.qcow2; add zstd.qcow2 qcow2 file
qemu-img create -q -f vhdx -o subformat=dynamic,block_size=1M empty.vhdx 400M

# The differencing images of the three cases of test.cmd that keep the disk of a parent attached. Each is made where the others
# are relative to it as in the guest; par.sum is what all of them read as.
truncate -s 32M tmp.par
for i in 0 9 31; do dd if=/dev/urandom of=tmp.par bs=1M seek=$i count=1 conv=notrunc status=none; done
echo "$(sha256sum < tmp.par | cut -d' ' -f1) $(stat -c %s tmp.par)" > par.sum
mkdir -p tmp.tree/{a/mnt,b/g,b/p,b/c,c/mnt}
for f in a/mnt b/g c/mnt; do qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=1M tmp.par tmp.tree/$f/base.vhdx; done
WRITERS=none bash "$here/../host/build.sh" "$PWD/tmp.build" >/dev/null
child() { "$PWD/tmp.build/wvdtest" child "tmp.tree/$1" "$2"; }
child a/child.vhdx mnt/base.vhdx
child b/p/mid.vhdx ../g/base.vhdx
child b/c/top.vhdx ../p/mid.vhdx
child c/one.vhdx mnt/base.vhdx
child c/two.vhdx mnt/base.vhdx
cp tmp.tree/a/mnt/base.vhdx par-a-base.vhdx; cp tmp.tree/a/child.vhdx par-a-child.vhdx
cp tmp.tree/b/g/base.vhdx par-b-base.vhdx; cp tmp.tree/b/p/mid.vhdx par-b-mid.vhdx; cp tmp.tree/b/c/top.vhdx par-b-top.vhdx
cp tmp.tree/c/mnt/base.vhdx par-c-base.vhdx; cp tmp.tree/c/one.vhdx par-c-one.vhdx; cp tmp.tree/c/two.vhdx par-c-two.vhdx

# Disks that have a partition of one and the same GUID, each with a base.vhdx of its own and a child.vhdx of it: dup-a and
# dup-b of the same size, dup-c smaller. dup.sum: what the child of dup-a reads as, and that of dup-b and dup-c.
dup_disk() { # NAME PARTITION-MiB CONTENT
    mkdir "tmp.dup-$1"
    qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=1M "$3" "tmp.dup-$1/base.vhdx"
    "$PWD/tmp.build/wvdtest" child "tmp.dup-$1/child.vhdx" base.vhdx
    truncate -s 150M tmp.dup
    printf 'label: gpt\nsize=%sM, type=linux, uuid=77766469-736b-4000-8000-0000000000d1\n' "$2" | sfdisk -q tmp.dup
    loop=$(losetup -fP --show tmp.dup)
    mkfs.ext4 -q "${loop}p1"; mount -t ext4 "${loop}p1" m; cp "tmp.dup-$1"/{base,child}.vhdx m/; sync; umount m
    losetup -d "$loop"; loop=
    qemu-img convert -f raw -O qcow2 -c tmp.dup "dup-$1.qcow2"; rm tmp.dup
}
truncate -s 32M tmp.other
dd if=/dev/urandom of=tmp.other bs=1M count=1 conv=notrunc status=none
dup_disk a 120 tmp.par
dup_disk b 120 tmp.other
dup_disk c 100 tmp.other
printf '%s %s\n%s %s\n' "$(sha256sum < tmp.par | cut -d' ' -f1)" "$(stat -c %s tmp.par)" "$(sha256sum < tmp.other | cut -d' ' -f1)" "$(stat -c %s tmp.other)" > dup.sum

# A disk with a partition for each file system, and an image on each, allocated in full.
truncate -s 500M tmp.disk
printf 'label: gpt\n' > tmp.parts
n=0; for fs in f2fs ext4 ntfs fat32; do n=$((n + 1))
    echo "size=120M, type=linux, uuid=77766469-736b-4000-8000-00000000000$n, name=$fs" >> tmp.parts; done
sfdisk -q tmp.disk < tmp.parts
loop=$(losetup -fP --show tmp.disk)
n=0; for fs in f2fs ext4 ntfs fat32; do n=$((n + 1)); p=${loop}p$n
    head -c 25165824 /dev/urandom > tmp.raw          # each partition its own, so that one taken for another shows
    qemu-img convert -f raw -O vhdx -o subformat=fixed,block_size=1M tmp.raw tmp.vhdx
    case $fs in
        f2fs) mkfs.f2fs -q -f -g android $p; type=f2fs;;
        ext4) mkfs.ext4 -q $p; type=ext4;;
        ntfs) mkfs.ntfs -q -F -f $p; type=ntfs3;;
        fat32) mkfs.vfat -F 32 $p; type=vfat;;
    esac > /dev/null 2>&1
    fuse=
    if [ $type = ntfs3 ] && ! grep -qw ntfs3 /proc/filesystems && ! modprobe -q ntfs3; then
        # FUSE instead: umount returns before ntfs-3g has written all, so it stays in the foreground, to be waited for.
        ntfs-3g -o no_detach $p m > ntfs-3g.log 2>&1 & fuse=$!
        until mountpoint -q m; do kill -0 $fuse; sleep 0.1; done
    else
        mount -t $type $p m
    fi
    mkdir "m/Virtual Disks"; cp tmp.vhdx "m/Virtual Disks/Windows.vhdx"; sync; umount m
    [ -z "$fuse" ] || wait $fuse
    add tmp.vhdx vhdx part "{77766469-736b-4000-8000-00000000000$n}" "/Virtual_Disks/Windows.vhdx"
done
losetup -d $loop; loop=
qemu-img convert -f raw -O qcow2 -c tmp.disk fsdisk.qcow2
mv tmp.expected expected.txt
cat expected.txt
