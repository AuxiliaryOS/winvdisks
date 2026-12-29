#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# grow_close.sh WVDTEST FSDIR DIR: a dynamic VHDX of 100 MiB grows by a block on a volume with some 40 MiB free. The room kept
# ahead does not fit, after the file has passed what was needed; and the flush at the close of the volume fails. The write must
# say so. Without the failure it succeeds. Needs root, qemu-img and qemu-io.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -DWVD_TESTING -g -O1 -fsanitize=address,undefined -w -I"$core" -I"$fs" -o grow_close \
    "$here/grow_close.c" "$out/wvdcore.a" -Wl,--wrap=wvd_volume_close,--wrap=wvd_volume_grow || exit 1
MiB=1048576
qemu-img create -q -f vhdx -o subformat=dynamic,block_size=2M d.vhdx 1G || exit 1
blocks=0
while [ $(stat -c %s d.vhdx) -lt $((100 * MiB)) ]; do
    qemu-io -f vhdx -c "write -P 0x5a $((blocks * 2))M 2M" d.vhdx > /dev/null || exit 1
    blocks=$((blocks + 1))
done
length=$(stat -c %s d.vhdx)
check() { # NAME COMMAND...
    local what=$1; shift
    if "$@"; then passed=$((passed + 1)); echo "ok   $what"; else failed=$((failed + 1)); echo "FAIL $what"; fi
}
size() { # the length of /d.vhdx on p.img
    mount -o loop,ro p.img "$mnt" 2>/dev/null || mount -o loop,ro p.img "$mnt" || return
    stat -c %s "$mnt/d.vhdx"
    umount "$mnt"
}
try() { # NAME FSCK MKFS...
    local name=$1 fsck=$2 n; shift 2
    rm -f base.img; truncate -s 500M base.img; "$@" base.img > mkfs.log 2>&1 || { check "$name: mkfs" false; return; }
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    cp d.vhdx "$mnt/d.vhdx"; sync -f "$mnt"
    # All but 40 MiB is taken.
    have=$(($(stat -f -c '%f * %S' "$mnt")))             # as root has it, which the writer is
    fallocate -l $((have - 40 * MiB)) "$mnt/fill" || check "$name: fill" false
    sync -f "$mnt"
    echo "$name: a file of $length bytes, $(($(stat -f -c '%f * %S' "$mnt") / MiB)) MiB free"
    umount "$mnt"
    cp base.img p.img
    ./grow_close p.img /d.vhdx 0 > plain.log 2>&1; cat plain.log
    check "$name: the path is taken: no room for what is kept ahead" grep -q "^grow to .*: the image file cannot grow" plain.log
    check "$name: the path is taken: the file is past what was needed" grep -q "^grow to .*: invalid argument" plain.log
    check "$name: without a failure the write is done" grep -q '^write: ok' plain.log
    check "$name: without a failure the file is long enough" test "$(size)" -ge $((length + 2 * MiB))
    check "$name: without a failure fsck" sh -c "$fsck p.img > fsck.log 2>&1"
    n=$(sed -n 's/^flushes of the close: //p' plain.log)
    # Closing an f2fs volume writes and flushes nothing, and returns no error: there is nothing that could be lost.
    if [ $name = f2fs ]; then check "$name: the close does not flush" test "$n" = 0; return; fi
    check "$name: the close flushes" test "${n:-0}" -gt 0
    cp base.img p.img
    ./grow_close p.img /d.vhdx "${n:-0}" > fail.log 2>&1; cat fail.log
    check "$name: the failed flush at the close is reported" grep -q '^write: I/O error' fail.log
    check "$name: after the failure fsck" sh -c "$fsck p.img > fsck.log 2>&1"
}
try ext4 "e2fsck -fn" mkfs.ext4 -q -F
try f2fs "fsck.f2fs --dry-run -f" mkfs.f2fs -q -f
echo "$passed passed, $failed failed"; [ $failed = 0 ]
