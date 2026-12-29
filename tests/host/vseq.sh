#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# vseq.sh TREE OUT DIR [f2fs] [ext4] [files]: the sequential writes of vseq.c with the power cut after each write. files:
# images that are files of their own; f2fs, ext4: the image is a file on such a file system, and the cuts are those of the
# partition, its growth and the shrinking at the end included. Needs qemu-img, and root for loop mounts: run it in
# f2fs_guest.sh. OUT has wvdcore.a (build.sh).
tree=$(realpath "$1"); out=$(realpath "$2"); here=$(realpath "$(dirname "$0")"); mkdir -p "$3/mnt"; cd "$3" || exit 1; shift 3
mnt=$PWD/mnt; loop=; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"; [ -z "$loop" ] || losetup -d "$loop"' EXIT
check() { local what=$1; shift; if "$@"; then passed=$((passed + 1)); echo "ok   $what"; else failed=$((failed + 1)); echo "FAIL $what"; fi; }
gcc -g -O1 -std=gnu11 -D_GNU_SOURCE -fsanitize=address,undefined -I$tree/core $here/vseq.c $out/wvdcore.a -o vseq || exit 1
export ASAN_OPTIONS=detect_leaks=0
sound() { qemu-img check -q "$1" > check.log 2>&1 || { sed 's/^/     /' check.log | head -5; return 1; }; }
one() { # DESCRIPTION SETTLE ARGUMENTS...
    local what=$1 settle=$2; shift 2
    env ${settle:+VSEQ_SETTLE=1} ./vseq "$@" > run.log 2>&1; local r=$?
    grep -v '^ended' run.log | head -6 | sed 's/^/     /'; sed -n 's/^ended/     ended/p' run.log
    check "$what${settle:+, settled}: $(sed -n 's/^ok //p' run.log)" test $r = 0
}
for c in ${@:-files f2fs ext4}; do
    for settle in '' 1; do
        case $c in
        files)
            rm -f made.vhdx; one "an image we made" "$settle" made.vhdx -c 96
            for bs in 2M 1M; do
                rm -f q.vhdx; qemu-img create -q -f vhdx -o subformat=dynamic,block_size=$bs q.vhdx 192M
                one "an image of qemu-img with blocks of $bs" "$settle" q.vhdx 96
                check "qemu-img check, blocks of $bs${settle:+, settled}" sound q.vhdx
            done;;
        *)
            rm -f p; truncate -s 256M p
            if [ $c = f2fs ]; then bash $tree/fs/mkfs_android.sh p > mkfs.log 2>&1; else mkfs.ext4 -q p; fi || { cat mkfs.log; exit 1; }
            loop=$(losetup -f --show p); mount $loop $mnt || exit 1
            qemu-img create -q -f vhdx -o subformat=dynamic,block_size=2M $mnt/x.vhdx 96M || exit 1
            umount $mnt; losetup -d $loop; loop=
            if [ $c = f2fs ]; then judge="fsck.f2fs --dry-run p > fsck.log 2>&1 && ! grep -q '\[Fail\|ASSERT' fsck.log"
            else judge="e2fsck -fn p > fsck.log 2>&1"; fi
            VSEQ_FS=/x.vhdx VSEQ_FSCK="$judge" one "a file on $c" "$settle" p 40;;
        esac
    done
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
