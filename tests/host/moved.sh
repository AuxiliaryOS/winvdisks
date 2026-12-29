#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# moved.sh WVDTEST VTEST DIR [SEED]: files whose blocks are not where one would think. ext4 files with a tree that is not full,
# as Linux leaves it when a file is written out of order, get longer and shorter. Files that were only fsynced after the last
# checkpoint are changed in place. An image gets smaller, and the disk fails in the middle of it. Needs root for loop mounts.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")"); test=$(realpath "$1"); vtest=$(realpath "$2"); mkdir -p "$3/mnt"; cd "$3" || exit 1
seed=${4:-1}; passed=0; failed=0; mnt=$PWD/mnt; loop=
trap 'mountpoint -q "$mnt" && umount "$mnt"; [ -z "$loop" ] || losetup -d "$loop"' EXIT
run() {
    local what=$1 text; shift
    if text=$("$@" 2>&1); then passed=$((passed + 1)); echo "ok   $what: $(echo "$text" | sed -n '$p' | cut -c1-150)"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -8)"; fi
}
whole() { # TYPE FILE
    local text
    if [ "$1" = ext4 ]; then e2fsck -fn "$2"; return; fi
    text=$(fsck.f2fs --dry-run "$2" 2>&1) || { echo "$text"; return 1; }; echo "$text" | grep -E "\[Fail|ASSERT" && return 1; echo "$text" | grep -c "Ok"
}
refused() { # TEXT ARGS...: wvdtest says that, and nothing worse
    local text r want=$1; shift
    text=$("$test" "$@" 2>&1); r=$?; echo "$text"; [ $r = 1 ] && echo "$text" | grep -q "$want"
}
prefix() { # FILE WANT SIZE: as long as SIZE, starting as WANT does, and zeros after it
    [ "$(stat -c %s "$1")" = "$3" ] && python3 - "$1" "$2" <<'P'
import sys
got, want = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
n = min(len(got), len(want))
bad = next((i for i in range(0, n, 1024) if got[i:min(i + 1024, n)] != want[i:min(i + 1024, n)]), -1)
assert bad < 0, 'differs at %d' % bad
assert not any(got[n:]), 'not zero after the end'
print(len(got), 'bytes')
P
}

export -f whole

# ---- an ext4 tree with gaps ----
for block in 1024 4096; do
    p=loose.$block; rm -f $p; truncate -s $((block * 60000)) $p; mkfs.ext4 -q -b $block $p && mount -o loop $p "$mnt" || exit 1
    python3 - "$mnt" $block "$seed" <<'P'
import ctypes, os, random, sys
mnt, block, r = sys.argv[1], int(sys.argv[2]), random.Random(int(sys.argv[3]))
libc = ctypes.CDLL(None, use_errno=True)
def fallocate(f, mode, at, n): assert not libc.fallocate(f, mode, ctypes.c_long(at), ctypes.c_long(n)), os.strerror(ctypes.get_errno())
# Free space in pieces of one block, so that no two blocks of the file are neighbours
v = os.statvfs(mnt); n = v.f_bavail - 1500
f = os.open(mnt + '/fill', os.O_RDWR | os.O_CREAT); fallocate(f, 0, 0, n * block)
for i in range(0, n, 2): fallocate(f, 3, i * block, block)
os.fsync(f); os.close(f)
order = list(range(4000)); r.shuffle(order)
want = r.randbytes(4000 * block)
f = os.open(mnt + '/a', os.O_RDWR | os.O_CREAT)
for k, i in enumerate(order):
    os.pwrite(f, want[i * block:(i + 1) * block], i * block)
    if k % 8 == 0: os.fsync(f)
os.fsync(f); os.close(f); open('a.want', 'wb').write(want)
P
    umount "$mnt"
    echo "     $block: $(debugfs -R 'ex /a' $p 2>/dev/null | awk '$2~/^[0-9]+$/||/\//{print $1,$2,$3,$4}' | grep -c .) lines of tree"
    for what in "grow 5000" "grow 4001" "grow 9000" "shrink 3990" "shrink 2000" "shrink 37" "shrink 0"; do
        set -- $what; cp $p q
        run "loose $block $what" sh -c "echo $1 /a $(($2 * block)) | '$vtest' q ext4"
        run "loose $block $what fsck" whole ext4 q
        mount -o loop,ro q "$mnt"; run "loose $block $what content" prefix "$mnt/a" a.want $(($2 * block)); umount "$mnt"
    done
    cp $p q         # and by steps: what one leaves, the next one finds
    run "loose $block steps" sh -c "for n in 4100 3900 4500 1000 6000 5990; do if [ \$n -gt \${o:-4000} ]; then echo grow /a \$((n * $block)); else echo shrink /a \$((n * $block)); fi; o=\$n; done | '$vtest' q ext4"
    run "loose $block steps fsck" whole ext4 q
done

# ---- fsynced after the last checkpoint ----
for kind in new rewritten longer; do
    p=synced.$kind; rm -f $p; truncate -s 600M $p; bash "$here/../../fs/mkfs_android.sh" $p > mkfs.log 2>&1 || exit 1
    loop=$(losetup -f --show $p); mount -t f2fs -o fsync_mode=nobarrier "$loop" "$mnt" || exit 1
    echo 16 > /sys/fs/f2fs/"${loop#/dev/}"/ipu_policy     # as on a large volume: on a small one all is written in place, with 32 what is written back by itself
    echo 100000 > /sys/fs/f2fs/"${loop#/dev/}"/cp_interval     # no checkpoint by the clock: it would leave nothing to recover
    python3 - "$mnt" $kind "$seed" <<'P'
import os, random, sys
mnt, kind, r = sys.argv[1], sys.argv[2], random.Random(int(sys.argv[3]))
open(mnt + '/other', 'wb').write(r.randbytes(3000000)); os.mkdir(mnt + '/empty')
old = r.randbytes(12000000)
if kind != 'new': open(mnt + '/a', 'wb').write(old)
open('a.old', 'wb').write(old)
import subprocess
subprocess.run(['sync', '-f', mnt], check=True)         # this volume only
want = {'new': r.randbytes(9000000), 'rewritten': r.randbytes(12000000), 'longer': old + r.randbytes(5000000)}[kind]
f = os.open(mnt + '/a', os.O_RDWR | os.O_CREAT); os.pwrite(f, want, 0); os.fsync(f); os.close(f)
open('a.want', 'wb').write(want)
P
    cp --sparse=always $p q; umount "$mnt"; losetup -d "$loop"; loop=
    # There is something to recover: without that the file is the old one, or there is none
    mount -o loop,ro,norecovery -t f2fs q "$mnt" || exit 1
    if [ $kind = new ]; then was="[ ! -e '$mnt/a' ]"; else was="cmp '$mnt/a' a.old"; fi
    run "synced $kind pending" sh -c "[ -d '$mnt/empty' ] && $was"; umount "$mnt"
    # The name is looked up once more after the recovery, and only files are removed. Each starts from the state before it.
    cp --sparse=always q q2 || exit 1
    run "synced $kind folder stays" refused "no such file" fsremove q2 /empty
    run "synced $kind folder stays fsck" whole f2fs q2
    mount -o loop -t f2fs q2 "$mnt" || exit 1
    run "synced $kind folder is there" sh -c "[ -d '$mnt/empty' ] && cmp '$mnt/a' a.want"; umount "$mnt"
    # A new file does not take the name of one that turns up with the recovery. That is found out before anything is made: this one
    # has no room, which another name shows.
    cp --sparse=always q q2 || exit 1
    run "synced $kind taken" refused "the file exists" -f raw fscreate q2 /a $((4 << 30)) 512
    run "synced $kind no room" refused "the image file cannot grow" -f raw fscreate q2 /b $((4 << 30)) 512
    run "synced $kind taken fsck" whole f2fs q2
    mount -o loop -t f2fs q2 "$mnt" || exit 1
    run "synced $kind taken content" sh -c "cmp '$mnt/a' a.want && [ \"\$(ls '$mnt')\" = \"\$(printf 'a\nempty\nother')\" ]"; umount "$mnt"
    cp --sparse=always q q2 || exit 1
    run "synced $kind remove" "$test" fsremove q2 /a
    run "synced $kind remove fsck" whole f2fs q2
    mount -o loop -t f2fs q2 "$mnt" || exit 1
    run "synced $kind removed" sh -c "[ -d '$mnt/empty' ] && [ ! -e '$mnt/a' ]"; umount "$mnt"
    run "synced $kind write" "$test" fswrite q /a a.want "$seed"
    run "synced $kind fsck" whole f2fs q
    mount -o loop -t f2fs q "$mnt" || exit 1
    run "synced $kind content" cmp "$mnt/a" a.want; umount "$mnt"
done

# ---- a disk that fails while an image gets smaller ----
for type in ext4 f2fs; do
    p=break.$type; rm -f $p; truncate -s 160M $p
    if [ $type = ext4 ]; then mkfs.ext4 -q $p; else bash "$here/../../fs/mkfs_android.sh" $p > mkfs.log 2>&1; fi
    mount -o loop -t $type $p "$mnt" || exit 1
    for i in $(seq 0 39); do
        dd if=/dev/urandom of="$mnt/a" bs=1M seek=$i count=1 conv=notrunc status=none
        dd if=/dev/urandom of="$mnt/b" bs=64K seek=$i count=1 conv=notrunc status=none; sync -f "$mnt"
    done
    umount "$mnt"
    run "break $type" "$test" fsbreak $p /a 2000000 "${STEP:-1}" "bash -c 'whole $type \"\$0\"' "
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
