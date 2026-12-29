#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# ntfs_names.sh WVDTEST DIR: names on NTFS that differ in case only, in a small directory and in one with index blocks,
# and journals that do not say "clean" in the usual place. Needs root for loop mounts, ntfs-3g and mkntfs.
test=$(realpath "$1"); mkdir -p "$2/mnt"; cd "$2" || exit 1
mnt=$PWD/mnt; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
run() {
    local what=$1 text; shift
    if text=$("$@" 2>&1); then passed=$((passed + 1)); echo "ok   $what"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -4)"; fi
}
for f in upper lower other; do head -c 2000000 /dev/urandom > $f.raw; done
rm -f p.img; truncate -s 100M p.img; mkntfs -q -F -f p.img > mkfs.log 2>&1 || exit 1
ntfs-3g p.img "$mnt" || exit 1
mkdir "$mnt/small" "$mnt/large" "$mnt/Dir" "$mnt/dir"
for d in small large; do
    cp upper.raw "$mnt/$d/Disk.raw"; cp lower.raw "$mnt/$d/disk.raw"; cp other.raw "$mnt/$d/Other.raw"
done
for i in $(seq 1 400); do : > "$mnt/large/a file that fills the index of the directory, number $i"; done
cp upper.raw "$mnt/Dir/a.raw"; cp lower.raw "$mnt/dir/a.raw"
umount "$mnt"

for d in small large; do
    run "$d: the name as spelled, upper" "$test" fs p.img /$d/Disk.raw upper.raw
    run "$d: the name as spelled, lower" "$test" fs p.img /$d/disk.raw lower.raw
    run "$d: two differ in case only" "$test" fsfail p.img /$d/DISK.RAW "no such file"
    run "$d: one differs in case only" "$test" fs p.img /$d/oTHER.RAW other.raw
done
run "a directory as spelled, upper" "$test" fs p.img /Dir/a.raw upper.raw
run "a directory as spelled, lower" "$test" fs p.img /dir/a.raw lower.raw
run "directories that differ in case only" "$test" fsfail p.img /DIR/a.raw "no such file"
cp p.img q.img; cp lower.raw new.raw
run "write to one of two" "$test" fswrite q.img /large/disk.raw new.raw 3
ntfs-3g -o ro q.img "$mnt" || exit 1
run "write: that one has it" cmp new.raw "$mnt/large/disk.raw"
run "write: the other is as it was" cmp upper.raw "$mnt/large/Disk.raw"
umount "$mnt"

# The restart pages of $LogFile, written by hand: 0xFFFF in the list of clients in use says that nothing is open.
first=$(ntfsinfo -f -i 2 -v p.img | awk '/Runlist:/ {getline; print $2; exit}')
cluster=$(ntfsinfo -f -m p.img | awk '/Cluster Size:/ {print $3; exit}')
restart() { # IMAGE OFFSET PAGE-SIZE CLIENTS
    python3 -I - "$1" $((first * cluster + $2)) "$3" "$4" <<'P'
import struct, sys
image, at, size, clients = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
page = bytearray(size)
page[0:4] = b'RSTR'
struct.pack_into('<II', page, 16, size, size)
struct.pack_into('<H', page, 24, 48)
struct.pack_into('<HHH', page, 48 + 8, 1, 0xffff, clients)
with open(image, 'r+b') as f:
    f.seek(at); f.write(page)
P
}
if [ -z "$first" ] || [ -z "$cluster" ]; then echo "FAIL cannot find \$LogFile"; failed=$((failed + 1))
else
    cp p.img q.img; restart q.img 0 4096 65535; restart q.img 4096 4096 65535
    cp lower.raw new.raw
    run "journal closed, two pages" "$test" fswrite q.img /large/disk.raw new.raw 4
    cp p.img q.img; restart q.img 0 4096 65535; printf CHKD | dd of=q.img bs=1 seek=$((first * cluster + 4096)) conv=notrunc status=none
    run "second restart page is CHKD" "$test" fsrofail q.img /large/disk.raw "unsupported image feature"
    cp p.img q.img; restart q.img 0 512 65535; restart q.img 512 512 0
    run "pages of 512 bytes, the second one open" "$test" fsrofail q.img /large/disk.raw "unsupported image feature"
fi
echo "$passed passed, $failed failed"; [ $failed = 0 ]
