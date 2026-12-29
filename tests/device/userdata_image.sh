#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# userdata_image.sh SERIAL put PAYLOAD | check PAYLOAD SUM | remove PAYLOAD
# A test image on the userdata of a rooted Android device, 64 MiB, allocated in full, in a folder of its own in
# /data/auxos/disks. Its path is in PAYLOAD/image.txt. /data/auxos has no encryption of its own, so its files are under the
# metadata key only. Others keep their disks there: only what put has made is written to or removed.
set -euo pipefail
A="adb -s $1"; su() { $A shell "su -c '$1'" | tr -d '\r'; }
image() { # PAYLOAD: sets f to the image that put has made
    f=$(cut -d' ' -f3 "$1/image.txt")
    case $f in /auxos/disks/wvd-run-*/test.vhdx) f=/data$f;; *) echo "$1/image.txt names no image of this script" >&2; exit 1;; esac
}
case $2 in
put)
    rm -f "$3/image.txt"
    run=wvd-run-$(date +%m%d%H%M%S)$RANDOM; d=/data/auxos/disks/$run; tmp=/data/local/tmp/$run
    t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
    head -c 67108864 /dev/urandom > $t/raw
    qemu-img create -q -f vhdx -o subformat=dynamic,block_size=1M $t/test.vhdx 64M
    qemu-img convert -n -f raw -O vhdx -S 0 $t/raw $t/test.vhdx
    $A shell "mkdir $tmp"                       # fails if it is there
    trap 'rm -rf "$t"; $A shell "rm -f $tmp/test.vhdx; rmdir $tmp"' EXIT
    $A push $t/test.vhdx $tmp/test.vhdx | tail -1
    su "mkdir -p /data/auxos/disks && mkdir $d && cp $tmp/test.vhdx $d/test.vhdx && sync && ls -l $d"
    [ "$(su "sha256sum $d/test.vhdx" | cut -d' ' -f1)" = "$(sha256sum < $t/test.vhdx | cut -d' ' -f1)" ]
    echo "$(sha256sum < $t/raw | cut -d' ' -f1) 67108864 /auxos/disks/$run/test.vhdx" > "$3/image.txt"
    echo "image is in place";;
check)
    image "$3"
    t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
    $A exec-out "su -c 'cat $f'" > $t/test.vhdx; ls -l $t/test.vhdx
    qemu-img check -f vhdx $t/test.vhdx | tail -1; qemu-img convert -f vhdx -O raw $t/test.vhdx $t/raw
    [ "$(sha256sum < $t/raw | cut -d' ' -f1)" = "$4" ] && echo "Android reads what Windows wrote" || { echo "different content"; exit 1; };;
remove)
    image "$3"
    su "rm $f && rmdir ${f%/*} && ls /data/auxos/disks";;
esac
