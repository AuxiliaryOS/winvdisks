#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fat_last.sh WVDTEST DIR: a file whose last cluster the FAT has as free, bad or nothing, as a power cut may leave it
# between the directory and the FAT, is neither read nor written. Needs root for loop mounts.
test=$(realpath "$1"); mkdir -p "$2/mnt"; cd "$2" || exit 1
mnt=$PWD/mnt; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
run() {
    local what=$1 text; shift
    if text=$("$@" 2>&1); then passed=$((passed + 1)); echo "ok   $what"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -4)"; fi
}
head -c 1000000 /dev/urandom > a.raw
# IMAGE VALUE: the FAT entry of the last cluster of the only file, in every FAT. "longer": one more cluster behind it.
damage() {
    python3 -I - "$1" "$2" <<'P'
import struct, sys
image, value = sys.argv[1], sys.argv[2]
with open(image, 'r+b') as f:
    b = f.read(512)
    bps, reserved, fats = struct.unpack_from('<H', b, 11)[0], struct.unpack_from('<H', b, 14)[0], b[16]
    size16 = struct.unpack_from('<H', b, 22)[0]
    size = size16 or struct.unpack_from('<I', b, 36)[0]
    width, code, end = (2, '<H', 0xfff8) if size16 else (4, '<I', 0x0ffffff8)
    f.seek(reserved * bps)
    table = f.read(size * bps)
    entry = lambda c: struct.unpack_from(code, table, c * width)[0]
    # the last cluster of the longest chain
    best, length = 0, 0
    for c in range(2, len(table) // width):
        n, at = 0, c
        while 2 <= at < end - 8 and at < len(table) // width and entry(at):
            n, last, at = n + 1, at, entry(at)
        if n > length:
            best, length = last, n
    free = next(c for c in range(best + 1, len(table) // width) if not entry(c))
    changes = {'free': [(best, 0)], 'bad': [(best, end - 1)], 'one': [(best, 1)],
               'longer': [(best, free), (free, end + 7)]}[value]
    for i in range(fats):
        for cluster, v in changes:
            f.seek((reserved + i * size) * bps + cluster * width)
            f.write(struct.pack(code, v))
P
}
for bits in 16 32; do
    rm -f p.img; truncate -s 300M p.img; mkfs.vfat -F $bits p.img > mkfs.log 2>&1 || exit 1
    mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
    cp a.raw "$mnt/a.img"; umount "$mnt"
    for v in free bad one; do
        cp p.img q.img; damage q.img $v
        run "fat$bits last cluster $v: read" "$test" fsfail q.img /a.img "corrupt image"
        run "fat$bits last cluster $v: write" "$test" fsrofail q.img /a.img "corrupt image"
    done
    cp p.img q.img; damage q.img longer; cp a.raw new.raw
    run "fat$bits a chain longer than the file" "$test" fswrite q.img /a.img new.raw 5
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
