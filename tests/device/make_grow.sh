#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# make_grow.sh OUT.qcow2: a disk with an ext4 and an f2fs, both used by Linux before, for new images (test.cmd). Needs root for loop devices.
set -euo pipefail
out=$(realpath -m "$1"); t=$(mktemp -d); d=
trap 'mountpoint -q "$t/m" && umount "$t/m"; [ -z "$d" ] || losetup -d "$d"; rm -rf "${t:?}"' EXIT
mkdir "$t/m"; truncate -s 1300M "$t/disk"
printf 'size=640M, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=77766469-736b-4000-8000-000000000101\nsize=640M, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=77766469-736b-4000-8000-000000000102\n' | sfdisk -q --label gpt "$t/disk"
d=$(losetup -fP --show "$t/disk"); udevadm settle
mkfs.ext4 -q -E lazy_itable_init=0 "${d}p1"; mkfs.f2fs -q -O extra_attr,project_quota,inode_checksum,quota,verity,encrypt -C utf8 "${d}p2"
for p in "${d}p1" "${d}p2"; do mount "$p" "$t/m"; head -c 30M /dev/urandom > "$t/m/gone"; sync -f "$t/m"; rm "$t/m/gone"; head -c 1048576 < <(yes kept) > "$t/m/kept"; umount "$t/m"; done
losetup -d "$d"; d=
qemu-img convert -f raw -O qcow2 "$t/disk" "$out"; ls -l "$out"
