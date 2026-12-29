#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# trim_fixed.sh WVDTEST FSDIR DIR: TRIM on images of a fixed size changes the discarded contents and not one other byte of the
# partition: neither the rest of the image file nor anything of the file system, as its journal, tables and times. The same with
# an image that grows does change more, or this test would notice nothing. Needs root, python3 and qemu-img.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -DWVD_TESTING -g -O1 -fsanitize=address,undefined -w -I"$core" -I"$fs" -o trim_fixed \
    "$here/trim_fixed.c" "$out/wvdcore.a" || exit 1
check() { # NAME COMMAND...
    local what=$1; shift
    if "$@"; then passed=$((passed + 1)); echo "ok   $what"; else failed=$((failed + 1)); echo "FAIL $what"; fi
}
# Whole blocks, one with ends that are not on a block, less than a block, and the end of the disk
ranges="1048576 9437184  20972032 5243392  31457792 3072  66060288 1048576"
python3 -I - raw <<'P' || exit 1
import random, sys
r = random.Random(1)
with open(sys.argv[1], 'wb') as f:      # without a 0xDD, so that every discarded byte differs
    for i in range(64):
        f.write(r.randbytes(1 << 20).replace(b'\xdd', b'\xdc'))
P
qemu-img convert -f raw -O vpc -o subformat=fixed,force_size=on raw fixed.vhd || exit 1
qemu-img convert -f raw -O vhdx -o subformat=fixed raw fixed.vhdx || exit 1
qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=1M raw dynamic.vhdx || exit 1
cp raw fixed.raw
mounted() { mount -o loop"$1" p.img "$mnt" 2>/dev/null || mount -o loop"$1" p.img "$mnt"; }
look() { # NAME: where the file is, and its times and size
    mounted ,ro || return
    filefrag -v -b4096 "$mnt/$1" | awk '$1 ~ /^[0-9]+:$/ { gsub(/[.:]/, " "); print $2, $4, $6 }'
    stat -c '%s %b %Y %Z' "$mnt/$1" > stat.new
    cp "$mnt/$1" image.new
    umount "$mnt"
}
compare() { # FORMAT: exits with 0 only when just the discarded contents differ
    qemu-img convert -f $1 -O raw image.new raw.new || return
    python3 -I - "$ranges" <<'P'
import sys
v = [int(x) for x in sys.argv[1].split()]
want = bytearray(open('raw', 'rb').read())
much = 0
for at, n in zip(v[::2], v[1::2]):
    a, b = (at + 4095) // 4096 * 4096, (at + n) // 4096 * 4096
    if a < b:
        want[a:b] = b'\xdd' * (b - a)
        much += b - a
ok = open('raw.new', 'rb').read()[:len(want)] == want
print('the disk holds what it should:', ok)
extents = [[int(x) for x in l.split()] for l in open('where')]
inside = outside = other = at = 0
with open('before.img', 'rb') as f, open('p.img', 'rb') as g:
    while True:
        a, b = f.read(4096), g.read(4096)
        if not a and not b:
            break
        if a != b:
            n = sum(x != y for x, y in zip(a, b)) + abs(len(a) - len(b))
            if any(p <= at < p + c for _, p, c in extents):
                inside += n
                other += sum(x != y and y != 0xdd for x, y in zip(a, b))
            else:
                outside += n
                print('block', at, 'is not the file\'s and differs')
        at += 1
print(f'{much} bytes discarded; bytes that differ: {inside} in the file, {other} of them not discarded, {outside} elsewhere')
sys.exit(not (ok and extents and much and inside == much and not other and not outside))
P
}
try() { # NAME IMAGE FORMAT MKFS...
    local name="$1, $2" image=$2 format=$3; shift 3
    rm -f p.img before.img; truncate -s 300M p.img; "$@" p.img > mkfs.log 2>&1 && mounted "" || { check "$name: mkfs" false; return; }
    # In pieces with another file in between
    python3 -I - $image "$mnt" <<'P' || { check "$name: copy" false; return; }
import os, sys
data = open(sys.argv[1], 'rb').read()
f = os.open(sys.argv[2] + '/' + sys.argv[1], os.O_WRONLY | os.O_CREAT)
g = os.open(sys.argv[2] + '/between', os.O_WRONLY | os.O_CREAT)
for at in range(0, len(data), 3 << 20):
    os.pwrite(f, data[at:at + (3 << 20)], at)
    os.fsync(f)
    os.write(g, b'x' * 4096)
    os.fsync(g)
P
    umount "$mnt"
    look $image > where.was; mv stat.new stat.was
    ./trim_fixed p.img /$image before.img $ranges > run.log 2>&1 || { cat run.log; check "$name: it runs" false; return; }
    cp p.img after.img                  # what Linux writes when it looks does not count
    look $image > where
    mv after.img p.img
    sed "s/^/     /" run.log
    if [ $image = dynamic.vhdx ]; then
        check "$name: the file is smaller, and this test notices" sh -c \
            '[ $(cut -d" " -f1 stat.new) -lt $(cut -d" " -f1 stat.was) ]'
        check "$name: there were other writes" sh -c '! grep -q "^other writes: 0$" run.log'
        return
    fi
    check "$name: no other write reaches the partition" grep -q '^other writes: 0$' run.log
    check "$name: only the discarded contents differ" compare $format
    check "$name: the file is where it was" cmp where.was where
    check "$name: size, blocks and times are the same" cmp stat.was stat.new
}
for i in "fixed.raw raw" "fixed.vhd vpc" "fixed.vhdx vhdx" "dynamic.vhdx vhdx"; do
    try ext4 $i mkfs.ext4 -q -F -b 4096
    try "ext4 without a journal" $i mkfs.ext4 -q -F -b 4096 -O '^has_journal'
    try f2fs $i mkfs.f2fs -q -f
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
