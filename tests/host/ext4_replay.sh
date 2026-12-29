#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# ext4_replay.sh WVDTEST FSDIR DIR [STEP]: a change of the writer fails half way while other files are open, and the writer
# opens the volume again. A file that is open must keep its place: what is written to it then must be what Linux reads, and
# no other file changes. See ext4_replay.c. FSDIR: fs/ after mkv.sh. Needs root.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; step=${4:-1}; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -O1 -g -fsanitize=address,undefined -DWVD_TESTING -std=c11 -D_GNU_SOURCE -w -o replay "$here/ext4_replay.c" \
    "$out/wvdcore.a" || exit 1
head -c 3000000 /dev/urandom > a.raw
head -c 3000000 /dev/urandom > pattern.raw
for args in "-b 4096" "-b 1024" "-b 4096 -O ^has_journal"; do
    rm -f base.img; truncate -s 64M base.img; mkfs.ext4 -q -F $args base.img || exit 1
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    for f in a b c d; do cp a.raw "$mnt/$f.img"; done
    umount "$mnt"
    cuts=0; bad=0; recovered=0; text=
    for ((n = 0; ; n += step)); do
        cp base.img p.img
        line=$(./replay p.img pattern.raw $n 2>&1); r=$?
        [ $r = 9 ] && break
        cuts=$((cuts + 1))
        [[ $line == *"c: ok"* ]] && recovered=$((recovered + 1))
        why=
        [ $r = 0 ] || why="$line"
        e2fsck -fy p.img > fsck.log 2>&1
        if ! mount -o loop,ro p.img "$mnt" && ! mount -o loop,ro p.img "$mnt"; then why="cannot mount"
        else
            cmp -s pattern.raw "$mnt/a.img" || why="$why a.img is not what was written"
            cmp -s a.raw "$mnt/d.img" || why="$why d.img changed"
            cmp -s -n 3000000 a.raw "$mnt/c.img" || why="$why the start of c.img changed"
            umount "$mnt"
        fi
        if [ -n "$why" ]; then bad=$((bad + 1)); [ -n "$text" ] || text="n=$n: $why ($line)"; fi
    done
    if [ $bad = 0 ] && [ $cuts != 0 ]; then passed=$((passed + 1)); echo "ok   $args: $cuts failure points, the writer opened again in $recovered"
    else failed=$((failed + 1)); echo "FAIL $args: $bad of $cuts. $text"; fi
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
