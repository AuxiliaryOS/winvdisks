#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fill.sh WVDTEST FSDIR DIR [SEEDS]: writes into the holes and the reserved space of a file that is in place, on ext4 with and
# without a journal, ext3 and ext2. The free space of the volumes is full of other bytes: whatever fails or stops, each byte of
# the file is what it was or what was written, and e2fsck finds no more than leaks. Needs root and python3.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; seeds=${4:-3}; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -DWVD_TESTING -g -O1 -fsanitize=address,undefined -w -I"$core" -I"$fs" -o fill \
    "$here/fill.c" "$out/wvdcore.a" -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc || exit 1
# What runs, so that a part that was not built or did not begin shows at once. STATUS: a file that gets the line, too.
started="started: fill ${KINDS:-all} $EXTRA, fill $(sha256sum fill | cut -c1-16), wvdcore.a $(sha256sum "$out/wvdcore.a" | cut -c1-16)"
echo "$started"
[ -z "$STATUS" ] || echo "$started" >> "$STATUS"
m() { mount -o loop "$@" || mount -o loop "$@"; }
check() { # NAME COMMAND...
    local what=$1; shift
    if "$@"; then passed=$((passed + 1)); echo "ok   $what"; else failed=$((failed + 1)); echo "FAIL $what"; fi
}
make() { # TYPE-AND-OPTIONS...: base.img with /i of 4 MiB: written, a hole, reserved (with extents), written, a hole; old.data
    rm -f base.img; truncate -s 64M base.img; "$@" base.img > mkfs.log 2>&1 || exit 1
    m base.img "$mnt" || exit 1
    # Every free block gets other bytes than zeros first.
    head -c 80M /dev/zero | tr '\0' G > "$mnt/garbage" 2>/dev/null; sync -f "$mnt"; rm "$mnt/garbage"; sync -f "$mnt"
    python3 -I - "$mnt" <<'P'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
f = os.open(sys.argv[1] + '/i', os.O_RDWR | os.O_CREAT)
os.ftruncate(f, 4 << 20)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
# Old bytes are 0x21 to 0x60 and say where they are; those of /j are 1 to 32: none is like another file's or place's.
def old(at, n): return bytes(0x21 + (((i & ~3) >> (6 * (i & 3))) & 0x3F) for i in range(at, at + n))
os.pwrite(f, old(0, 65536), 0)
if libc.fallocate(f, 0, 1 << 20, 1 << 20):    # not there on ext2 and ext3: a hole then; layout proves which
    print('fallocate:', os.strerror(ctypes.get_errno()))
os.pwrite(f, old(2 << 20, 4096), 2 << 20)
os.fsync(f)
g = os.open(sys.argv[1] + '/j', os.O_RDWR | os.O_CREAT)
os.write(g, bytes(1 + (((i & ~3) >> (5 * (i & 3))) & 0x1F) for i in range(65536)))
os.fsync(g)
P
    layout $label
    cp "$mnt/i" old.data; cp "$mnt/j" beside.data; umount "$mnt"
}
layout() { # KIND: /i as it starts must be written, reserved and holes where the samples expect them
    filefrag -v -b1 "$mnt/i" > layout.raw || exit 1
    python3 -I - "$1" layout.raw <<'P' || exit 1
import re, sys
kind, written, reserved = sys.argv[1], [], []
for line in open(sys.argv[2]):
    m = re.match(r'\s*\d+:\s*(\d+)\.\.\s*(\d+):', line)
    if m:
        a, b = int(m[1]), int(m[2]) + 1
        to = reserved if 'unwritten' in line else written
        if to and to[-1][1] == a:
            to[-1][1] = b
        else:
            to.append([a, b])
holes, at = [], 0
for a, b in sorted(written + reserved) + [[4 << 20, 4 << 20]]:
    if at < a:
        holes.append([at, a])
    at = b
print('layout %s: written %s, reserved (unwritten) %s, holes %s' % (kind, written, reserved, holes))
want = [[1 << 20, 2 << 20]] if kind.startswith('ext4') else []
if written != [[0, 65536], [2 << 20, (2 << 20) + 4096]] or reserved != want:
    sys.exit('FAIL layout %s: not what the samples expect' % kind)
P
}
leaks_only() { # IMAGE: what e2fsck says besides what a stop may leave
    e2fsck -fn $1 > fsck.log 2>&1 && return
    awk '/^Block bitmap differences:/ { if (/\+/) print; next }
         /^$|^e2fsck|^Pass |^Fix\?|count wrong|bitmap does not match checksum|i_blocks is [0-9]+, should be/ { next }
         /WARNING: Filesystem still|: [0-9]+\/[0-9]+ files|^IGNORED/ { next }
         { print }' fsck.log
}
content() { # IMAGE OFFSET LENGTH DONE: /i byte for byte; DONE 1: the range is written, 0: each of its bytes may be either
    m -o ro $1 "$mnt" 2>/dev/null || m -o ro $1 "$mnt" || { echo "not checked: cannot mount"; return; }
    python3 -I - "$mnt/i" old.data $2 $3 $4 > content.log 2>&1 <<'P'
import sys
now, old = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
at, n, done = int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
if len(now) != len(old):
    print('length', len(now))
else:
    for i in range(len(now)):
        inside = at <= i < at + n
        new = 0x80 | (((i & ~3) >> (7 * (i & 3))) & 0x7F)      # as fill.c writes it
        if now[i] != (new if inside and done else old[i]) and not (inside and not done and now[i] == new):
            print('offset %d is %r, was %r, %s the range' % (i, now[i:i+1], old[i:i+1], 'in' if inside else 'outside'))
            break
print('content checked %d blocks of 1 KiB' % ((len(now) + 1023) // 1024))
P
    # Without that line the reader did not come through: nothing was checked, whatever it said.
    if grep -q '^content checked ' content.log; then
        echo >> checked.count
        grep -v '^content checked ' content.log
    else
        echo "not checked: $(head -c 300 content.log)"
    fi
    cmp -s beside.data "$mnt/j" || echo "the file beside it changed"
    umount "$mnt" || echo "cannot unmount"
}
points() { # TOTAL: every place, or the first and the last EDGE and SAMPLE drawn from those between, the same each run
    local edge=${EDGE:-80}
    # ext3 makes a transaction for each 64 KiB, sixteen at least in a fill: a tenth of the places at each end has the first and the last whole.
    [ $label != ext3 ] || [ $(($1 / 10)) -le $edge ] || edge=$(($1 / 10))
    python3 -I - "$1" $edge "${SAMPLE:-40}" <<'P'
import random, sys
total, edge, some = map(int, sys.argv[1:])
if total <= 2 * edge + some:
    print(*range(total))
else:
    between = random.Random(total).sample(range(edge, total - edge), some)
    print(*sorted([*range(edge), *between, *range(total - edge, total)]))
P
}
try() { # NAME OFFSET LENGTH: no fault, then faults at the places points chooses
    local name=$1 at=$2 n=$3 mode i r rr k seed text first cuts=0 bad=0 total chosen tried=
    : > checked.count
    cp base.img p.img
    ./fill p.img /i $at $n n 0 > run.log 2>&1
    text=$(grep -q '^write: ok' run.log && grep -q '^read back: ok' run.log && grep -q '^beside: as it was' run.log || head -3 run.log
           leaks_only p.img | head -3; e2fsck -fn p.img > /dev/null 2>&1 || echo "not clean"; content p.img $at $n 1)
    check "$name: written${text:+ ($(echo "$text" | tr '\n' ';' | cut -c1-200))}" test -z "$text"
    cp run.log first.log
    for mode in m k w f c; do
        total=$(sed -n "s/^points:.* $mode=\([0-9]*\).*/\1/p" first.log)
        [ -n "$total" ] || { bad=$((bad + 1)); first="no count for $mode"; continue; }
        chosen=$(points "$total")
        k=$(echo $chosen | wc -w)
        tried="$tried $mode: $k tried, $((total - k)) skipped, $total all;"
        for ((seed = 0; seed < ($([ $mode = c ] && echo $seeds || echo 1)); seed++)); do
            for i in $chosen; do
                cp base.img p.img
                SEED=$seed timeout 60 ./fill p.img /i $at $n $mode $i > run.log 2>&1; r=$?
                if [ $r = 9 ]; then
                    bad=$((bad + 1))
                    [ -n "$first" ] || first="$mode=$i seed $seed: never reached"
                    continue
                fi
                cuts=$((cuts + 1))
                # A journal is replayed first, on a copy, as the next mount would.
                cp p.img q.img
                e2fsck -E journal_only -y q.img > replay.log 2>&1; rr=$?
                text=$([ $r = 0 ] || echo "ended with $r: $(grep -m2 -E 'ERROR|runtime error' run.log)"
                       [ $rr = 0 ] || echo "journal replay ended with $rr: $(head -c 200 replay.log)"
                       grep -q 'read back: WRONG' run.log && echo "read back wrong"
                       grep -q 'beside: MOVED' run.log && echo "the open file beside it moved"
                       found=$(leaks_only q.img | head -3); echo "$found"
                       # A volume that e2fsck finds more in than leaks is not given to the kernel of this machine.
                       [ -n "$found" ] || [ $rr != 0 ] || content q.img $at $n $(grep -q '^write: ok' run.log && echo 1 || echo 0))
                if [ -n "$text" ]; then
                    bad=$((bad + 1))
                    [ -n "$first" ] || first="$mode=$i seed $seed: $(echo "$text" | head -3 | tr '\n' ';' | cut -c1-200)"
                fi
            done
        done
    done
    check "$name: $cuts faults, $(wc -l < checked.count) contents checked,$tried${first:+ ($bad bad; $first)}" test $bad = 0 -a $cuts != 0
}
for label in ${KINDS:-ext4 ext4-nojournal ext3 ext2}; do
    case $label in
    ext4) make mkfs.ext4 -q -F;;
    ext4-nojournal) make mkfs.ext4 -q -F -O '^has_journal';;
    ext3) make mkfs.ext3 -q -F $EXTRA;;         # EXTRA: a block size, the smallest journal
    ext2) make mkfs.ext2 -q -F $EXTRA;;
    esac
    try "$label: inside a hole" 100000 10000
    try "$label: from written bytes into a hole" 60000 10000
    try "$label: inside the reserved space" $((1048576 + 5000)) 3000
    try "$label: reserved, written, hole" $((2097152 - 2000)) 8000
    try "$label: the last bytes of the file" $((4194304 - 100)) 100
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
