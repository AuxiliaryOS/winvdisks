#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# incr.sh TREE OUT DIR [CASE...]: a file that grows while it is open, on volumes that are nearly full (the cleaner runs) and
# fragmented, with holes and reserved places in the file. OUT has wvdcore.a (build.sh); build it with -DWVD_CHECK_REMAP to
# have every narrow proof compared with a whole one. Needs root for loop mounts; run it in f2fs_guest.sh. Cases: f2fs ext4
# powercut (the power cut at every write of a growth).
tree=$(realpath "$1"); out=$(realpath "$2"); here=$(realpath "$(dirname "$0")"); mkdir -p "$3/mnt"; cd "$3" || exit 1; shift 3
mnt=$PWD/mnt; loop=; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"; [ -z "$loop" ] || losetup -d "$loop"' EXIT
check() { local what=$1; shift; if "$@"; then passed=$((passed + 1)); echo "ok   $what"; else failed=$((failed + 1)); echo "FAIL $what"; fi; }
gcc -g -O1 -std=gnu11 -D_GNU_SOURCE -fsanitize=address,undefined ${EXTRA_CFLAGS:-} -I$tree/core $here/incr.c $out/wvdcore.a -o incr || exit 1
fsck() { case $1 in ext4*) e2fsck -fn $2 > fsck.log 2>&1;; *) fsck.f2fs --dry-run $2 > fsck.log 2>&1 && ! grep -q '\[Fail\|ASSERT' fsck.log;; esac; }

# /f: 24 or 8 MiB written in turns with fillers that go again, then holes and a reservation. The volume is filled up and
# then holes are made in it: what is free is scattered and the writer has to clean. With FILLER=15 (blocks of filler for
# each of /f) the segments of /f are the emptiest of all, the first that the cleaner takes: a writer that moves a block of
# an open file is then seen (tried with the pinned test taken out of shim.c: the comparison of the proofs stops it).
volume() { # TYPE IMAGE
    rm -f $2; truncate -s 700M $2
    case $1 in f2fs) bash $tree/fs/mkfs_android.sh $2 > mkfs.log 2>&1;; *) mkfs.ext4 -q $2;; esac || { cat mkfs.log; exit 1; }
    loop=$(losetup -f --show $2); mount $loop $mnt || exit 1
    python3 -I - $mnt ${FILLER:-1} <<'P' || exit 1
import ctypes, errno, os, random, sys
mnt = sys.argv[1]
r = random.Random(5)
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
os.mkdir(mnt + '/fill')
f = os.open(mnt + '/f', os.O_RDWR | os.O_CREAT)
filler = int(sys.argv[2])
count = 6144 if filler == 1 else 2048
for i in range(count):                              # one block of the file, then those of a filler that goes later
    os.pwrite(f, r.randbytes(4096), i * 4096)
    with open('%s/fill/g%d' % (mnt, i), 'wb') as g:
        g.write(r.randbytes(filler * 4096))
    if i % 64 == 63:
        os.sync()
os.ftruncate(f, 48 << 20)                           # holes
assert not libc.fallocate(f, 0, 32 << 20, 4 << 20)  # reserved
os.pwrite(f, r.randbytes(4096), 47 << 20)
os.fsync(f)
n = 0
try:
    while True:
        v = os.statvfs(mnt)
        if v.f_bavail * v.f_bsize < 4 << 20:
            break
        with open('%s/fill/b%d' % (mnt, n), 'wb') as g:
            g.write(r.randbytes(160 << 10))
        n += 1
except OSError as e:
    if e.errno != errno.ENOSPC:
        raise
os.sync()
for i in range(count):
    os.unlink('%s/fill/g%d' % (mnt, i))
for i in range(0, n, 3):
    os.unlink('%s/fill/b%d' % (mnt, i))
os.sync()
P
    umount $mnt; losetup -d $loop; loop=
}

grown() { # TYPE
    volume $1 $1.img
    cp $1.img q; rm -f done
    WVD_TEST_TRACE=1 ./incr q /f grow ${STEPS:-10} ${MIB:-8} done > run.log 2>&1; local r=$?
    echo "     exit $r, $(grep -c ^clean: run.log) cleanings"
    grep -v ^clean: run.log | head -30 | sed 's/^/     /' | cut -c1-160; grep -m3 ^clean: run.log | sed 's/^/     /'
    grep '^narrow proofs' run.log | sed 's/^/     /'
    check "$1: a file that grows ${STEPS:-10} times while open holds what was written${INCR_FILL_END:+, filled at the end}${INCR_NOSHARED:+, no list of open files}${INCR_SPARE:+, asking for more first}" test $r = 0
    check "$1: fsck" fsck $1 q
}
f2fs() { grown f2fs; FILLER=15 STEPS=60 grown f2fs; paths f2fs; }
ext4() { grown ext4; FILLER=15 STEPS=60 grown ext4; paths ext4; }

# Which proof is made when. OUT has to count, which a copy of core/fs.c is made to do for it, before build.sh:
#   sed -i -e '0,/^#include "wvd_int.h"$/s//&\n__attribute__((weak)) unsigned wvd_remap_narrow, wvd_remap_retry;/' \
#       -e 's/^    f->map = merged;$/    wvd_remap_narrow++;\n&/' \
#       -e 's/r = \(wvd_volume_grow(v, f->path, size)\);/r = (wvd_remap_retry++, \1);/' \
#       -e 's/r = \(wvd_volume_fill(v, f->path, g->offset, g->length)\);/r = (wvd_remap_retry++, \1);/' core/fs.c
paths() { # TYPE
    export INCR_COUNT=1
    INCR_FILL_END=1 grown $1
    INCR_NOSHARED=1 INCR_FILL_END=1 grown $1
    # steps larger than what is asked for beyond them, until the volume is too full for that but not for the step itself
    FILLER=15 STEPS=12 MIB=72 INCR_SPARE=1 grown $1
    unset INCR_COUNT
}

# The power goes after each write of the resize that makes one growth: on f2fs a growth in which the cleaner runs (AT: its
# number; else the first such from the third on). The growths before it are made once, and every cut starts from that
# state. JOBS cuts run side by side; each needs a copy of the volume in the memory of the guest (about 700 MiB).
cuts() { # TYPE AT JOB JOBS LAST
    local type=$1 at=$2 n tried=0 bad=
    mkdir -p j$3; cd j$3 || return
    for n in $(seq $3 $4 $5); do
        cp ../base.img q; cp ../base.done done; cp ../before.bin .
        ASAN_OPTIONS=detect_leaks=0 ../incr q /f more $at 8 done $n > run.log 2>&1 || bad="$bad $n:run"
        grep -q REMAP run.log && bad="$bad $n:remap"
        ../incr q /f check $at 8 done > run.log 2>&1 || bad="$bad $n:content($(sed -n '/FAIL\|line/p' run.log | sed -n 1p))"
        fsck $type q || bad="$bad $n:fsck"
        tried=$((tried + 1))
        [ -z "$bad" ] || { echo "     $type BAD:$bad" >&2; }
        [ $3 != 0 ] || [ $((tried % 25)) != 0 ] || echo "     $type: job 0 at write $n of $5, ${SECONDS}s" >&2
    done
    rm -f q before.bin
    echo "$tried $bad"
}
powercut() {
    local type at j jobs=${JOBS:-6}
    for type in ${TYPES:-f2fs ext4}; do
        volume $type $type.img
        at=${AT:-}
        if [ -z "$at" ]; then
            cp $type.img q; rm -f done; WVD_TEST_TRACE=1 ./incr q /f grow 8 8 done > run.log 2>&1
            at=$(awk '/^begin /{k = $2; c = 0} /^clean:/{c++} /^resize /{if (c && k >= 3) {print k; exit}}' run.log)
            at=${at:-4}
        fi
        cp $type.img q; rm -f done before.bin; ./incr q /f grow $((at - 1)) 8 done > run.log 2>&1
        check "cut, $type: the $((at - 1)) growths before the cut one go through" grep -q '^ok ' run.log
        mv q base.img; cp done base.done; rm $type.img
        cp base.img q; WVD_TEST_TRACE=1 ./incr q /f more $at 8 done > run.log 2>&1
        check "cut, $type: growth $at goes through" grep -q '^ok ' run.log
        local from to; read -r from to <<< "$(sed -n "s/^resize $at writes //p" run.log)"
        local cleanings=$(awk "/^begin $at\$/{on = 1} /^resize $at /{on = 0} on && /^clean:/" run.log | grep -c .)
        rm q; cp base.done done
        for j in $(seq 0 $((jobs - 1))); do (cuts $type $at $j $jobs $to > cuts.$j) & done
        wait
        local tried=$(awk '{n += $1} END {print n + 0}' cuts.[0-9]*)
        local bad=$(cut -s -d' ' -f2- cuts.[0-9]* | tr '\n' ' ' | tr -s ' ')
        check "cut, $type: growth $at, writes 0 to $to ($cleanings cleanings): whole after $tried cuts${bad// /}" \
              test -z "${bad// /}" -a $tried = $((to + 1))
        rm -rf base.img base.done before.bin cuts.[0-9]* j[0-9]*
    done
}

for c in ${@:-f2fs ext4 powercut}; do $c; done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
