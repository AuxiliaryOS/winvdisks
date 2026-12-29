#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# shrink_fail.sh WVDTEST FSDIR DIR: a dynamic VHD is to get smaller, and its file cannot be made shorter: on ext4 without a
# journal for want of a free block, on f2fs because a write fails. The file is as long as before, ends in its footer and can be
# read, and nothing behind the new end was discarded. Needs root, python3, qemu-img and qemu-io.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -DWVD_TESTING -g -O1 -fsanitize=address,undefined -w -I"$core" -I"$fs" -o shrink_fail \
    "$here/shrink_fail.c" "$out/wvdcore.a" || exit 1
MiB=1048576
qemu-img create -q -f vpc -o subformat=dynamic d.vhd 64M || exit 1
for i in 0 1 2 3 4 5 6 7; do
    qemu-io -f vpc -c "write -P $((0x10 + i)) $((i * 2))M 2M" d.vhd > /dev/null || exit 1
done
# The footer ends on a boundary of 4 KiB: a discard of whole blocks behind the new end takes all of it, or none.
length=$(stat -c %s d.vhd)
dd if=d.vhd of=footer.was bs=512 skip=$((length / 512 - 1)) status=none
dd if=d.vhd of=copy.was bs=512 count=1 status=none
truncate -s $((length - 512 + (4096 - length % 4096) % 4096)) d.vhd && cat footer.was >> d.vhd || exit 1
length=$(stat -c %s d.vhd)
[ $((length % 4096)) = 0 ] || exit 1
check() { # NAME COMMAND...
    local what=$1; shift
    if "$@"; then passed=$((passed + 1)); echo "ok   $what"; else failed=$((failed + 1)); echo "FAIL $what"; fi
}
take() { # out.vhd: /d.vhd of p.img
    mount -o loop,ro p.img "$mnt" 2>/dev/null || mount -o loop,ro p.img "$mnt" || return
    cp "$mnt/d.vhd" $1
    umount "$mnt"
}
try() { # NAME WRITE-FAILS EXPECTED MKFS...
    local name=$1 write=$2 expected=$3; shift 3
    rm -f base.img out.vhd; truncate -s 500M base.img; "$@" base.img > mkfs.log 2>&1 || { check "$name: mkfs" false; return; }
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    # In small pieces with another file in between, so that the file has a tree on ext4.
    python3 -I - d.vhd "$mnt" <<'P'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
def take(f, at, n):                     # blocks are given out at once, unlike for a write
    if libc.fallocate(f, 0, ctypes.c_long(at), ctypes.c_long(n)):
        raise OSError(ctypes.get_errno(), 'fallocate')
data = open(sys.argv[1], 'rb').read()
f = os.open(sys.argv[2] + '/d.vhd', os.O_WRONLY | os.O_CREAT)
g = os.open(sys.argv[2] + '/between', os.O_WRONLY | os.O_CREAT)
for n, at in enumerate(reversed(range(0, len(data), 1 << 20))):   # backwards: no piece lies behind the one in front of it
    size = min(1 << 20, len(data) - at)
    take(f, at, size)
    take(g, 8192 * n, 4096)
    os.pwrite(f, data[at:at + size], at)
    os.fsync(f)
    os.fsync(g)
P
    if [ $name = ext4 ]; then
        # Every block is taken, those kept for root too.
        echo 0 > /sys/fs/ext4/$(basename $(findmnt -n -o SOURCE "$mnt"))/reserved_clusters
        python3 -I - "$mnt" <<'P'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
f = os.open(sys.argv[1] + '/fill', os.O_RDWR | os.O_CREAT)
size = 0
while True:
    libc.syncfs(f)                      # this volume only: a sync of all would wait for any other that hangs
    have = os.statvfs(sys.argv[1]).f_bfree
    if have <= 0:
        break
    step = max(1, have // 2)
    if libc.fallocate(f, 0, ctypes.c_long(size), ctypes.c_long(step * 4096)):
        break
    size += step * 4096
P
        echo "$name: $(stat -f -c %f "$mnt") blocks free, $(filefrag "$mnt/d.vhd" | sed 's/.*: //')"
    fi
    umount "$mnt"
    cp base.img p.img
    ./shrink_fail p.img /d.vhd $((2 * MiB)) $((12 * MiB)) $write > run.log 2>&1; cat run.log
    check "$name: the file could not be made shorter" grep -q "^shorten to [0-9]*: $expected\$" run.log
    check "$name: nothing behind the new end was discarded" grep -q '^discards while shortening: 0$' run.log
    check "$name: the footer at the end was not discarded" grep -q '^the footer at the end among them: no$' run.log
    # The bytes of the file, before anything opens the image again.
    take out.vhd
    check "$name: the file has its old length" test "$(stat -c %s out.vhd)" = $length
    check "$name: the footer at the end is as it was" cmp footer.was \
        <(dd if=out.vhd bs=512 skip=$((length / 512 - 1)) status=none)
    check "$name: the copy at the front is as it was" cmp copy.was <(dd if=out.vhd bs=512 count=1 status=none)
    check "$name: qemu-img reads it" sh -c 'qemu-img info -f vpc out.vhd > info.log 2>&1'
}
# What the driver does with an end that is not right: a footer that can be read and is not valid gives way to the copy at the
# front; an end that cannot be read is an error at once.
./shrink_fail open d.vhd 1 > run.log 2>&1
check "a footer that is not valid: the copy is used" grep -q '^open: ok$' run.log
./shrink_fail open d.vhd 2 > run.log 2>&1
check "an end that cannot be read: an error" grep -q '^open: I/O error$' run.log
try ext4 0 "the image file cannot grow" mkfs.ext4 -q -F -b 4096 -m 0 -O '^has_journal'      # blocks as large as a discard's
try f2fs 1 "I/O error" mkfs.f2fs -q -f
echo "$passed passed, $failed failed"; [ $failed = 0 ]
