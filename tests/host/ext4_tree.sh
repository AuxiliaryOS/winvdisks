#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# ext4_tree.sh WVDTEST FSDIR DIR [SEEDS]: files and directories in many pieces, on volumes without a journal that are all but
# full. A change of the tree fails at every point, and the power goes at every write: no piece of a file and no name may be
# lost. Deleting and shortening work all the same. FSDIR: fs/ after mkv.sh. Needs root and python3.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; seeds=${4:-3}; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -w -I"$fs/shim" -I"$core" -I"$fs" -I"$fs/e4" -o tree \
    "$here/ext4_tree.c" "$out/wvdcore.a" -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc || exit 1

# make IMAGE KIND: "file": /f in 700 pieces behind 8 that are not written yet. "dir": /d with an index and in many pieces.
# Then /fill takes all but FREE blocks.
make() {
    rm -f $1; truncate -s 32M $1; mkfs.ext4 -q -F -b 1024 -m 0 -O '^has_journal' $1 || exit 1
    mount -o loop $1 "$mnt" || mount -o loop $1 "$mnt" || exit 1
    python3 -I - "$mnt" "$2" <<'P'
import ctypes, os, sys
mnt, kind = sys.argv[1], sys.argv[2]
libc = ctypes.CDLL(None, use_errno=True)
def fallocate(f, at, n):
    if libc.fallocate(f, 0, ctypes.c_long(at), ctypes.c_long(n)):
        raise OSError(ctypes.get_errno(), 'fallocate')
if kind == 'file':
    f = os.open(mnt + '/f', os.O_RDWR | os.O_CREAT)
    fallocate(f, 0, 8192)
    for i in range(700):
        os.pwrite(f, (b'%07d\n' % i) * 128, (10 + 2 * i) * 1024)
        if i % 50 == 49: os.fsync(f)
    os.fsync(f); os.close(f)
else:
    os.mkdir(mnt + '/d')
    g = os.open(mnt + '/gaps', os.O_RDWR | os.O_CREAT)
    size, n, pieces = 1024, 0, 0
    while pieces < 700:
        os.close(os.open('%s/d/%0230d' % (mnt, n), os.O_CREAT, 0o644)); n += 1
        now = os.stat(mnt + '/d').st_size
        if now != size:
            size, pieces = now, pieces + 1
            fallocate(g, pieces * 1024, 1024)
    os.close(g)
P
    sync -f "$mnt"; umount "$mnt"
}
free() { dumpe2fs -h $1 2>/dev/null | sed -n 's/^Free blocks: *//p'; }
fill() { # IMAGE FREE
    mount -o loop $1 "$mnt" || mount -o loop $1 "$mnt" || exit 1
    python3 -I - "$mnt" "$2" <<'P'
import ctypes, os, sys
mnt, want = sys.argv[1], int(sys.argv[2])
libc = ctypes.CDLL(None, use_errno=True)
# What the kernel keeps back for itself is to be filled as well.
for line in open('/proc/mounts'):
    device, at = line.split()[:2]
    if at == mnt:
        with open('/sys/fs/ext4/%s/reserved_clusters' % os.path.basename(device), 'w') as out:
            out.write('0')
f = os.open(mnt + '/fill', os.O_RDWR | os.O_CREAT)
size = 0
while True:
    libc.syncfs(f)      # this volume only: others on the machine are not ours to wait for
    have = os.statvfs(mnt).f_bfree
    if have <= want: break
    step = max(1, (have - want) // 2)
    if libc.fallocate(f, 0, ctypes.c_long(size), ctypes.c_long(step * 1024)): break
    size += step * 1024
while os.statvfs(mnt).f_bfree < want and size:
    size -= 1024
    os.ftruncate(f, size); libc.syncfs(f)
P
    umount "$mnt"
}
judge() { # IMAGE: what e2fsck says, less what a failed call or a power cut may leave
    local n
    e2fsck -fn $1 > fsck.log 2>&1 && return
    # An inode that is marked free and not so, or half made, must have no name.
    for n in $({ sed -n 's/^Inode bitmap differences://p' fsck.log | grep -o '+[0-9]*' | tr -d +
                 sed -n 's/^Inode \([0-9]*\) is a zero-length.*/\1/p' fsck.log; }); do
        debugfs -R "ncheck $n" $1 2>/dev/null | grep -q "^$n[[:space:]]" && echo "inode $n has a name"
    done
    awk '$1 == "Inode" && $3 == "ref" && $4 == "count" { if ($9 + 0 > $6 + 0) print; next }
         /^Block bitmap differences:/ { if (/\+/) print; next }
         /^$|^e2fsck|^Pass |^Fix\?|^Inode bitmap differences:|count wrong|bitmap does not match checksum|^IGNORED/ { next }
         /^Unattached|^Unconnected directory|^Connect to|^Clear\?|is a zero-length|Deleted inode [0-9]+ has zero dtime/ { next }
         /WARNING: Filesystem still|: [0-9]+\/[0-9]+ files|i_blocks is [0-9]+, should be/ { next }
         { print }' fsck.log
}
contents() { # IMAGE: every name, and the sum of every file but /fill and /f; /f without its first 8 blocks
    mount -o loop,ro $1 "$mnt" 2>/dev/null || mount -o loop,ro $1 "$mnt" || { echo "cannot mount"; return; }
    (cd "$mnt" && find . ! -name fill ! -name lost+found | LC_ALL=C sort)
    [ ! -f "$mnt/f" ] || { stat -c %s "$mnt/f"; dd if="$mnt/f" bs=1024 skip=8 status=none 2>/dev/null | sha256sum; }
    # Nothing after this can be judged while the volume is still there.
    umount "$mnt" || { echo "STOPPED: cannot unmount $1" >&2; kill $$; }
}

check() { # NAME OP PATH ARG
    local name=$1 op=$2 path=$3 arg=$4 m n r seed text first cuts=0 bad=0
    contents base.img > before.list
    for m in m w f c; do
        for ((seed = 0; seed < ($([ $m = c ] && echo $seeds || echo 1)); seed++)); do
            for ((n = 0; ; n++)); do
                cp base.img p.img
                SEED=$seed timeout 120 ./tree p.img $op $path $arg $m $n > tree.log 2>&1; r=$?
                [ $r = 9 ] && break
                cuts=$((cuts + 1))
                text=$([ $r = 0 ] || echo "ended with $r: $(grep -m2 -E 'ERROR|runtime error' tree.log)"; judge p.img | head -3
                       diff <(contents p.img) before.list | grep '^>' | head -2)
                if [ -n "$text" ]; then
                    bad=$((bad + 1))
                    [ -n "$first" ] || first="$m=$n seed $seed: $(echo "$text" | head -3 | cut -c1-150)"
                    [ $r = 0 ] || break
                fi
            done
        done
    done
    if [ $bad = 0 ] && [ $cuts != 0 ]; then passed=$((passed + 1)); echo "ok   $name: $cuts faults"
    else failed=$((failed + 1)); echo "FAIL $name: $bad of $cuts. $first"; fi
}
works() { # NAME OP PATH ARG: without a fault, on the full volume
    cp base.img p.img
    ./tree p.img $2 $3 $4 n 0 > tree.log 2>&1
    if grep -q '^op: 0' tree.log && [ -z "$(judge p.img)" ]; then passed=$((passed + 1)); echo "ok   $1"
    else failed=$((failed + 1)); echo "FAIL $1: $(cat tree.log | head -3) $(judge p.img | head -3)"; fi
}

# The first inode and the first blocks taken in a group that had none: its bitmaps are written before its descriptor says
# that it has them.
empty() { # IMAGE FILES MKFS-ARGS...
    local p=$1 n=$2 i; shift 2
    rm -f $p; truncate -s 32M $p; mkfs.ext4 -q -F -b 1024 -O '^has_journal' "$@" $p || exit 1
    mount -o loop $p "$mnt" || mount -o loop $p "$mnt" || exit 1
    : > "$mnt/x"
    for ((i = 1; i < n; i++)); do : > "$mnt/$i"; done
    umount "$mnt"
}
empty base.img 117 -N 512                              # inodes 11 to 128: all that the first group has
check "the first inode of a group" create /new 0
empty base.img 1 -g 1024
check "the first blocks of groups" grow /x 6000000

# ends FILE NAME OP ARG NEW: the file NAME is as it was, byte for byte, or, where the call said it was done, as OP makes it:
# NEW bytes, those of before as they were and the rest zeros. A power cut leaves one of the two.
ends() { # IMAGE NAME NEW
    local size old
    mount -o loop,ro $1 "$mnt" 2>/dev/null || mount -o loop,ro $1 "$mnt" || { echo "cannot mount"; return; }
    size=$(stat -c %s "$mnt/$2"); old=$(stat -c %s old.data)
    if [ $size = $old ]; then
        cmp -s old.data "$mnt/$2" || echo "the old length with other content"
    elif [ $size = $3 ]; then
        cmp -s <(head -c $3 old.data; [ $3 -le $old ] || head -c $(($3 - old)) /dev/zero) "$mnt/$2" || echo "the new length with other content"
    else
        echo "length $size"
    fi
    umount "$mnt"
}
at_length() { # IMAGE NAME NEW: the file NAME has NEW bytes
    local size
    mount -o loop,ro $1 "$mnt" 2>/dev/null || mount -o loop,ro $1 "$mnt" || { echo "cannot mount"; return; }
    size=$(stat -c %s "$mnt/$2")
    [ $size = $3 ] || echo "length $size after a call that was done, not $3"
    umount "$mnt"
}
front() { # IMAGE NAME NEW: the file NAME is a front part of what it was, of NEW bytes or more: no block of it reads as other
    local size old at
    mount -o loop,ro $1 "$mnt" 2>/dev/null || mount -o loop,ro $1 "$mnt" || { echo "cannot mount"; return; }
    size=$(stat -c %s "$mnt/$2"); old=$(stat -c %s old.data)
    if [ $size -lt $3 ] || [ $size -gt $old ]; then
        echo "target $3, length $size: not between the target and the old length $old"
    elif ! cmp -s <(head -c $size old.data) "$mnt/$2"; then
        at=$(($(LC_ALL=C cmp <(head -c $size old.data) "$mnt/$2" | sed -n 's/.*differ: [a-z]* \([0-9]*\).*/\1/p') - 1))
        echo "target $3, length $size after $1, first differing offset $at, $([ $at -lt $3 ] && echo WITHIN || echo behind) the new length"
    fi
    umount "$mnt"
}
atomic() { # NAME OP ARG [BEHIND]: faults at every point of one call on /x, which old.data holds as it is in base.img
    # BEHIND "clean": e2fsck -fn finds nothing at any point, and the file is a front part of the old one.
    # BEHIND "limit": the new length is on the disk first, and what is behind it may still be pointed at: e2fsck reports
    # the length, and no more. What it makes of it is a front part of the old file.
    # With either, a stop behind a call that said it was done ("a") leaves the new length and nothing to report.
    local name=$1 op=$2 arg=$3 m n r seed text first cuts=0 bad=0 known=0 allowed='^$'
    [ "$4" != limit ] || allowed="^Inode [0-9]+, i_size is $arg, should be [0-9]+\\."
    : > known.log; : > bad.log
    # A volume that is only mounted has an orphan to see to, and e2fsck reports that before anything is done: not counted.
    : > base.said
    [ $op != open ] || { judge base.img > base.said; }
    for m in n m w f c $([ -z "$4" ] || echo a); do
        for ((seed = 0; seed < ($([ $m = c ] || [ $m = a ] && echo 8 || echo 1)); seed++)); do
            for ((n = 0; ; n++)); do
                cp base.img p.img
                SEED=$seed timeout 60 ./tree p.img $op /x $arg $m $n > tree.log 2>&1; r=$?
                [ $m = n ] || [ $r != 9 ] || break
                cuts=$((cuts + 1))
                text=$([ $r = 0 ] || [ $r = 9 ] || echo "ended with $r: $(grep -m2 -E 'ERROR|runtime error' tree.log)"
                       : > fsck.log
                       judge p.img > said
                       cp fsck.log first.log
                       grep -v -x -F -f base.said said > new.said; cp new.said said
                       grep -v -E "$allowed" said | head -2
                       case $([ $m = a ] && echo after || echo $4) in
                       after) cat said; front p.img x $arg; at_length p.img x $arg;;
                       clean) front p.img x $arg
                              if [ $op = open ]; then
                                  cp p.img q.img; e2fsck -fy q.img > /dev/null 2>&1; judge q.img | head -2; front q.img x $arg
                              fi;;
                       limit) front p.img x $arg
                              if [ -s said ] || [ $op = open ]; then
                                  cp p.img q.img; e2fsck -fy q.img > /dev/null 2>&1; judge q.img | head -2; front q.img x $arg
                              fi;;
                       *) ends p.img x $arg
                          if grep -q -E "$allowed" said; then
                              cp p.img q.img; e2fsck -fy q.img > /dev/null 2>&1; judge q.img | head -2; ends q.img x $arg
                          fi;;
                       esac)
                if [ "$4" = limit ] && [ -s said ]; then
                    known=$((known + 1))
                    { echo "--- $name, $m=$n seed $seed: e2fsck -fn"; cat first.log; } >> known.log
                fi
                if [ -n "$text" ]; then
                    { echo "--- $name, $m=$n seed $seed: $text"; cat first.log; } >> bad.log
                    bad=$((bad + 1))
                    [ -n "$first" ] || first="$m=$n seed $seed: $(echo "$text" | head -2 | tr '\n' ';') $(tr '\n' ';' < tree.log | cut -c1-80)"
                fi
                [ $m != n ] && [ $m != a ] || break
            done
        done
    done
    if [ $bad != 0 ] || [ $cuts = 0 ]; then
        failed=$((failed + 1)); echo "FAIL $name: $bad of $cuts. $first"
        awk '/^--- / && seen++ { exit } { print }' bad.log
        cat bad.log >> all-bad.log
    fi
    if [ $known != 0 ]; then
        echo "e2fsck reports $known of $cuts states of: $name. The first:"
        awk '/^--- / && seen++ { exit } { print }' known.log
        cat known.log >> all-known.log
    fi
    if [ $bad = 0 ] && [ $cuts != 0 ]; then
        passed=$((passed + 1)); echo "ok   $name: $cuts faults"
    fi
}
refused() { # NAME PATH ARG: there is no block for the change: ENOSPC, and the file is as before, also when an allocation fails
    local n r text before
    before=$(debugfs -R "stat $2" base.img 2>/dev/null)
    contents base.img > before.list
    for ((n = 0; ; n++)); do
        cp base.img p.img
        timeout 120 ./tree p.img shrink $2 $3 $([ $n = 0 ] && echo n 0 || echo m $((n - 1))) > tree.log 2>&1; r=$?
        [ $n = 0 ] || [ $r != 9 ] || break
        text=$([ $n != 0 ] || grep -q '^op: -10$' tree.log || echo "not ENOSPC: $(head -3 tree.log)"
               grep -q '^op: 0$' tree.log && echo "done"
               judge p.img | head -3
               [ "$(debugfs -R "stat $2" p.img 2>/dev/null)" = "$before" ] || echo "the inode or its tree changed"
               [ $2 != /x ] || ends p.img x $(stat -c %s old.data)
               contents p.img > after.list; diff after.list before.list | head -3)
        [ -z "$text" ] || break
    done
    if [ -z "$text" ]; then passed=$((passed + 1)); echo "ok   $1: ENOSPC, untouched, $((n - 1)) failed allocations"
    else failed=$((failed + 1)); echo "FAIL $1: at $n: $(echo "$text" | head -4 | tr '\n' ';')"; fi
}

# A file grows within its last block, and bytes of before are behind its end: they are not seen.
rm -f base.img; truncate -s 32M base.img; mkfs.ext4 -q -F -b 4096 -O '^has_journal' base.img || exit 1
mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
head -c 4096 /dev/zero | tr '\0' S > "$mnt/x"; umount "$mnt"
debugfs -w -R 'set_inode_field /x size 1024' base.img > dbg.log 2>&1
head -c 1024 /dev/zero | tr '\0' S > old.data
atomic "a file grows within its last block" grow 2048

# A file of 100 pieces in a tree that only a new one can replace, on a volume with no block left, is made shorter within a
# block: refused, and as it was.
rm -f base.img; truncate -s 32M base.img; mkfs.ext4 -q -F -b 1024 -m 0 -O '^has_journal' base.img || exit 1
mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
python3 -I - "$mnt" <<'P'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
def fallocate(f, at):
    if libc.fallocate(f, 0, ctypes.c_long(at), ctypes.c_long(1024)):
        raise OSError(ctypes.get_errno(), 'fallocate')
mnt = sys.argv[1]
f = os.open(mnt + '/x', os.O_RDWR | os.O_CREAT)
g = os.open(mnt + '/between', os.O_RDWR | os.O_CREAT)
# The second half first: the leaf that fills up is split, and two leaves of 50 are left.
for k, i in enumerate(list(range(50, 100)) + list(range(50))):
    fallocate(f, i * 1024)
    os.pwrite(f, (b'%07d\n' % i) * 128, i * 1024)
    os.fsync(f)
    fallocate(g, k * 2048)
    os.fsync(g)
P
cp "$mnt/x" old.data; umount "$mnt"
fill base.img 0
echo "shorter: $(($(debugfs -R 'ex x' base.img 2>/dev/null | wc -l) - 3)) pieces, $(free base.img) blocks free"
atomic "a file is made shorter within a block on a full volume" shrink 100864

# Six pieces of one block, in one leaf that can only be written where it is: the last one goes. The length has to be on the
# disk before the leaf no longer leads to what was behind it.
rm -f base.img; truncate -s 32M base.img; mkfs.ext4 -q -F -b 1024 -m 0 -O '^has_journal' base.img || exit 1
mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
python3 -I - "$mnt" <<'P'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
def fallocate(f, at):
    if libc.fallocate(f, 0, ctypes.c_long(at), ctypes.c_long(1024)):
        raise OSError(ctypes.get_errno(), 'fallocate')
mnt = sys.argv[1]
f = os.open(mnt + '/x', os.O_RDWR | os.O_CREAT)
g = os.open(mnt + '/between', os.O_RDWR | os.O_CREAT)
for i in reversed(range(6)):    # backwards: no piece lies behind the one in front of it
    fallocate(f, i * 1024)
    os.pwrite(f, (b'%07d\n' % (i + 1)) * 128, i * 1024)
    os.fsync(f)
    fallocate(g, i * 2048)
    os.fsync(g)
P
cp "$mnt/x" old.data; umount "$mnt"
fill base.img 1
echo "last: $(debugfs -R 'ex x' base.img 2>/dev/null | grep -c '^ *1/ *1 ') pieces in a leaf, $(free base.img) blocks free"
atomic "the last piece of a leaf goes, one block free" shrink 5120 clean
fill base.img 0
refused "the last piece of a leaf, no block free ($(free base.img))" /x 5120

# More pieces than one leaf takes, on a volume without room for a second tree. With a free block for each level of the tree
# the path to the new end is written anew, and every state in between is sound. With fewer, nothing is changed.
pieces() { # COUNT FREE: base.img with /x of COUNT pieces of one block, a hole behind each, written from the front, so that
    # the leaves are full; FREE blocks are left free.
    rm -f base.img; truncate -s 32M base.img; mkfs.ext4 -q -F -b 1024 -m 0 -O '^has_journal' base.img || exit 1
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    python3 -I - "$mnt" "$1" <<'P'
import os, sys
f = os.open(sys.argv[1] + '/x', os.O_RDWR | os.O_CREAT)
for i in range(int(sys.argv[2])):
    os.pwrite(f, (b'%07d\n' % (i + 1)) * 128, 2 * i * 1024)
os.fsync(f)
P
    cp "$mnt/x" old.data; umount "$mnt"
    fill base.img $2
    debugfs -R 'ex x' base.img > ex.log 2>/dev/null
    echo "$1 pieces, depth and leaves: $(awk -F/ 'NR == 2 { print $2 + 0 }' ex.log), $(grep -c '^ *[0-9]*/ *[0-9]* *1/ *[0-9]* ' ex.log) entries from the first of a node, $(free base.img) blocks free"
}
last() { echo $(((2 * $1 - 1) * 1024)); }               # COUNT: the length with that many pieces
two() { # PIECES FREE KEPT MODE NAME: PIECES pieces made shorter to KEPT, with FREE blocks free
    pieces $1 $2
    works "$5: done" shrink /x $(last $3)
    atomic "$5" shrink $(last $3) $4
}
two 100 1 80 clean "a second leaf goes, a block free for the one level"
pieces 100 0
refused "a second leaf, no block free" /x $(last 80)
two 600 2 500 clean "leaves under an index block go, a block free for each of two levels"
pieces 600 1
refused "leaves under an index block, one block free for two levels" /x $(last 500)
pieces 600 0
refused "leaves under an index block, no block free" /x $(last 500)

# Without a journal nothing puts an inode on the orphan list: a volume that has one, or a file of orphans with entries, is
# not opened for writing, and not a byte of it changes. It is still read.
needs_check() { # NAME: base.img, with /x to be read as head.raw
    local text
    cp base.img p.img
    ./tree p.img open /x 0 n 0 > tree.log 2>&1
    text=$(grep -q '^op: -9$' tree.log || echo "not refused as not writable: $(head -3 tree.log)"
           cmp base.img p.img
           "$test" fsrofail p.img /x "not writable" > ro.log 2>&1 || head -3 ro.log     # it says why also when all is well
           "$test" fs p.img /x head.raw > read.log 2>&1 || head -3 read.log
           cmp base.img p.img)
    if [ -z "$text" ]; then passed=$((passed + 1)); echo "ok   $1: read only, unchanged, still read"
    else failed=$((failed + 1)); echo "FAIL $1: $(echo "$text" | tr '\n' ';' | cut -c1-300)"; fi
}
for n in "100 1 80" "100 0 80" "600 2 500" "600 1 500"; do
    set -- $n
    pieces $1 $2
    ino=$(debugfs -R 'stat x' base.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
    debugfs -w -R "set_inode_field <$ino> size $(last $3)" base.img > dbg.log 2>&1
    debugfs -w -R "ssv last_orphan $ino" base.img > dbg.log 2>&1
    head -c $(last $3) old.data > head.raw
    needs_check "an orphan of $1 pieces to keep $3, $2 blocks free"
done
pieces 100 1
cp old.data head.raw
gone=$(debugfs -R 'stat fill' base.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
for command in "unlink fill" "set_inode_field <$gone> links_count 0" "ssv last_orphan $gone"; do
    debugfs -w -R "$command" base.img > dbg.log 2>&1
done
needs_check "an orphan without a name"
pieces 100 1
cp old.data head.raw
debugfs -w -R 'feature FEATURE_R16' base.img > dbg.log 2>&1         # orphan_present: the file of orphans has entries
needs_check "a file of orphans with entries"

# Without a journal a removal, a rename over a file and a shortening to nothing may stop anywhere. What is left then is a
# leak: e2fsck -fn finds no more than that, e2fsck -fy collects it without touching another file, and nothing is put on the
# orphan list. A call that said it was done has left nothing at all.
left_over() { # IMAGE OP: the files, after e2fsck has been over the volume
    local x y
    mount -o loop,ro $1 "$mnt" 2>/dev/null || mount -o loop,ro $1 "$mnt" || { echo "cannot mount"; return; }
    cmp -s keep.was "$mnt/keep" || echo "another file changed"
    x=gone; y=gone
    [ ! -e "$mnt/x" ] || { x=other; cmp -s x.was "$mnt/x" && x=x; cmp -s y.was "$mnt/x" && x=y; [ -s "$mnt/x" ] || x=empty; }
    [ ! -e "$mnt/y" ] || { y=other; cmp -s y.was "$mnt/y" && y=y; }
    case $2:$x:$y in
    rm:x:y|rm:gone:y) ;;
    replace:x:y|replace:y:y|replace:y:gone) ;;
    shrink:x:y|shrink:empty:y) ;;
    *) echo "x is $x, y is $y";;
    esac
    umount "$mnt"
}
leak() { # TYPE OP NAME: OP on /x, or of /y over /x
    local type=$1 op=$2 name=$3 m n r seed text first cuts=0 bad=0
    rm -f base.img; truncate -s 32M base.img; mkfs -t $type -q -F -b 1024 -O '^has_journal' base.img || exit 1
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    python3 -I - "$mnt" <<'P'
import os, sys
mnt = sys.argv[1]
x = os.open(mnt + '/x', os.O_RDWR | os.O_CREAT)
for i in range(150):                    # a hole behind each piece: a tree, or pointers under two levels
    os.pwrite(x, (b'%07d\n' % i) * 128, 2 * i * 1024)
for name, size in (('y', 40), ('keep', 100)):
    f = os.open(mnt + '/' + name, os.O_RDWR | os.O_CREAT)
    os.write(f, (name.encode() + b'\n') * (size * 512))
    os.fsync(f)
os.fsync(x)
P
    cp "$mnt/x" x.was; cp "$mnt/y" y.was; cp "$mnt/keep" keep.was; umount "$mnt"
    # ext2 writes the length 0 before it takes the pointers out of the inode, as a write of its own: between the two e2fsck
    # gives the length back, and the file is all there again. That line about /x is all that is let through.
    local halfway='^$'
    [ $op != shrink ] ||
        halfway="^Inode $(debugfs -R 'stat x' base.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p'), i_size is 0, should be $(stat -c %s x.was)\\.  Fix\\? no\$"
    : > bad.log
    for m in n m w f c; do
        for ((seed = 0; seed < ($([ $m = c ] && echo 8 || echo 1)); seed++)); do
            for ((n = 0; ; n++)); do
                cp base.img p.img
                SEED=$seed timeout 60 ./tree p.img $op /x 0 $m $n > tree.log 2>&1; r=$?
                [ $m = n ] || [ $r != 9 ] || break
                cuts=$((cuts + 1))
                text=$([ $r = 0 ] || [ $r = 9 ] || echo "ended with $r: $(grep -m2 -E 'ERROR|runtime error' tree.log)"
                       : > fsck.log
                       judge p.img | grep -v -E "$halfway" | head -2
                       cp fsck.log first.log
                       [ -z "$(dumpe2fs -h p.img 2>/dev/null | sed -n 's/^First orphan inode: *//p')" ] || echo "an orphan list"
                       ! grep -q '^op: 0$' tree.log || e2fsck -fn p.img > /dev/null 2>&1 || echo "said to be done, with something left"
                       cp p.img q.img; e2fsck -fy q.img > /dev/null 2>&1; judge q.img | head -2; left_over q.img $op)
                if [ -n "$text" ]; then
                    { echo "--- $name, $m=$n seed $seed: $text"; cat first.log; } >> bad.log
                    bad=$((bad + 1))
                    [ -n "$first" ] || first="$m=$n seed $seed: $(echo "$text" | head -3 | tr '\n' ';') $(head -1 tree.log | cut -c1-80)"
                fi
                [ $m != n ] || break
            done
        done
    done
    if [ $bad = 0 ] && [ $cuts != 0 ]; then passed=$((passed + 1)); echo "ok   $name: $cuts faults, nothing but leaks"
    else failed=$((failed + 1)); echo "FAIL $name: $bad of $cuts. $first"; cat bad.log >> all-bad.log; fi
}
for type in ext4 ext2; do
    leak $type rm "$type, a file is removed"
    leak $type replace "$type, a file is renamed over another"
    leak $type shrink "$type, a file is shortened to nothing"
done

# ext2, and ext3 without its journal: the block pointers are cleared where they are, from the old end to the new one. The new
# length is on the disk before the first of them. What is still pointed at behind the end is what e2fsck reports, and it
# reports no more than the length.
classic() { # TYPE FROM PIECES KEPT WHERE: /x has PIECES blocks of 1 KiB from block FROM on, and keeps KEPT of them
    rm -f base.img; truncate -s 32M base.img
    mkfs -t $1 -q -F -b 1024 base.img || exit 1
    [ $1 = ext2 ] || tune2fs -f -O '^has_journal' base.img > mkfs.log 2>&1 || exit 1
    ! dumpe2fs -h base.img 2>/dev/null | grep -q '^Filesystem features:.*has_journal' || { echo "FAIL $1 has a journal"; exit 1; }
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    python3 -I - "$mnt" "$2" "$3" <<'P'
import os, sys
f = os.open(sys.argv[1] + '/x', os.O_RDWR | os.O_CREAT)
for i in range(int(sys.argv[2]), int(sys.argv[2]) + int(sys.argv[3])):
    os.pwrite(f, (b'%07d\n' % (i + 1)) * 128, i * 1024)
os.fsync(f)
P
    cp "$mnt/x" old.data; umount "$mnt"
    works "$1, $5: done" shrink /x $((($2 + $4) * 1024))
    atomic "$1, $5" shrink $((($2 + $4) * 1024)) limit
}
for type in ext2 ext3; do
    classic $type 0 40 20 "pointers in an indirect block are cleared"
    classic $type 0 300 290 "pointers under a double indirect block are cleared"
    classic $type 0 40 5 "direct pointers and an indirect block are cleared"
    classic $type 65804 40 20 "pointers under a triple indirect block are cleared"
    classic $type 65790 40 5 "pointers under a double and a triple indirect block are cleared"
done

# Pointers behind the length, under a single and a double indirect block: what a shortening that stopped leaves. A
# shortening of the file gives them back, and on a volume with a journal so does the mounting for an orphan. e2fsck counts the
# blocks of the inode then. Without a journal the orphan is left as it is, and the volume is not opened for writing.
behind() { # TYPE HOW LENGTH: /x of 300 blocks, its length put back to LENGTH of them; TYPE ext3j: with its journal
    local ino text
    rm -f base.img; truncate -s 32M base.img
    mkfs -t ${1%j} -q -F -b 1024 base.img || exit 1
    [ $1 != ext3 ] || tune2fs -f -O '^has_journal' base.img > mkfs.log 2>&1 || exit 1
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    python3 -I - "$mnt" <<'P'
import os, sys
f = os.open(sys.argv[1] + '/x', os.O_RDWR | os.O_CREAT)
for i in range(300):
    os.pwrite(f, (b'%07d\n' % (i + 1)) * 128, i * 1024)
os.fsync(f)
P
    cp "$mnt/x" old.data; umount "$mnt"
    ino=$(debugfs -R 'stat x' base.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
    debugfs -w -R "set_inode_field <$ino> size $(($3 * 1024))" base.img > dbg.log 2>&1
    if [ $2 = orphan ] && [ $1 != ext3j ]; then
        debugfs -w -R "ssv last_orphan $ino" base.img > dbg.log 2>&1
        head -c $(($3 * 1024)) old.data > head.raw
        needs_check "$1, pointers behind $3 blocks of an orphan"
        return
    fi
    cp base.img p.img
    if [ $2 = orphan ]; then
        debugfs -w -R "ssv last_orphan $ino" p.img > dbg.log 2>&1
        ./tree p.img open /x 0 n 0 > tree.log 2>&1
    else
        ./tree p.img shrink /x 20480 n 0 > tree.log 2>&1
    fi
    text=$(grep -q '^op: 0$' tree.log || echo "$(head -3 tree.log)"
           e2fsck -fn p.img > fsck.log 2>&1 || grep -E -v '^$|^Pass|^e2fsck' fsck.log | head -4
           at_length p.img x 20480
           front p.img x 20480)
    if [ -z "$text" ]; then passed=$((passed + 1)); echo "ok   $1, pointers behind $3 blocks, $2"
    else failed=$((failed + 1)); echo "FAIL $1, pointers behind $3 blocks, $2: $(echo "$text" | tr '\n' ';' | cut -c1-200)"; fi
}
for type in ext2 ext3; do
    behind $type orphan 20
    behind $type shrink 100
    behind $type shrink 21
done
behind ext3j orphan 20

# 100 full leaves under two index blocks, of 84 and 16 as the writer fills them, and shared out 50 and 50 as Linux may
# leave them. On a volume with no block left, the last piece goes: with the first, the tree is written where it is; with the
# second, the index blocks would be filled anew, and the call is refused.
rm -f base.img; truncate -s 64M base.img; mkfs.ext4 -q -F -b 1024 -m 0 -O '^has_journal,^metadata_csum' base.img || exit 1
mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
python3 -I - "$mnt" <<'P'
import os, sys
f = os.open(sys.argv[1] + '/x', os.O_RDWR | os.O_CREAT)
for i in range(8400):
    os.pwrite(f, (b'%07d\n' % i) * 128, 2 * i * 1024)
os.fsync(f)
P
cp "$mnt/x" old.data; umount "$mnt"
fill base.img 0
short=$(((8399 * 2 - 1) * 1024))
cp base.img dense.img
python3 -I - base.img "$(debugfs -R 'stat x' base.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')" <<'P' || { echo "FAIL the index is not as expected"; exit 1; }
import struct, subprocess, sys, re
image, ino = sys.argv[1], sys.argv[2]
out = subprocess.run(['debugfs', '-R', 'imap <%s>' % ino, image], capture_output=True, text=True).stdout
block, offset = re.search(r'block (\d+), offset (0x[0-9A-Fa-f]+)', out).groups()
with open(image, 'r+b') as f:
    at = int(block) * 1024 + int(offset, 16) + 40
    f.seek(at)
    root = bytearray(f.read(60))
    assert struct.unpack_from('<HHHH', root) == (0xf30a, 2, 4, 2), root[:8]
    nodes = [struct.unpack_from('<I', root, 12 + 12 * i + 4)[0] for i in range(2)]
    pages, entries = [], []
    for n in nodes:
        f.seek(n * 1024)
        page = bytearray(f.read(1024))
        count = struct.unpack_from('<H', page, 2)[0]
        entries += [bytes(page[12 + 12 * k:24 + 12 * k]) for k in range(count)]
        pages.append(page)
    assert len(entries) == 100 and struct.unpack_from('<H', pages[0], 2)[0] == 84, len(entries)
    for i, (n, page) in enumerate(zip(nodes, pages)):
        half = entries[50 * i:50 * i + 50]
        struct.pack_into('<H', page, 2, 50)
        page[12:12 + 12 * 84] = b''.join(half) + bytes(12 * 34)
        f.seek(n * 1024)
        f.write(page)
    root[24:28] = entries[50][:4]
    f.seek(at)
    f.write(root)
P
e2fsck -fn base.img > fsck.log 2>&1 || { echo "FAIL the patched index: $(head -5 fsck.log)"; failed=$((failed + 1)); }
atomic "an index shared out in halves, the last piece goes on a full volume" shrink $short
cp dense.img base.img
refused "an index filled up, the last piece on a full volume" /x $short
works "an index filled up, no block free: delete" rm /x 0

make base.img file
fill base.img 8
echo "file: $(debugfs -R 'ex f' base.img 2>/dev/null | grep -c ' 1/ *1 \| 2/ *2 ') pieces, $(free base.img) blocks free"
check "a piece splits in the middle of a file in 700" write /f 2048
works "full volume: shorten the file at its end" shrink /f 700000
works "full volume: shorten it to a few pieces" shrink /f 9000
works "full volume: delete it" rm /f 0
# A refused change and another one after it, in one session: the second goes by what is on the disk.
fill base.img 0
cp base.img p.img
./tree p.img twice /f 2048 n 0 > tree.log 2>&1
{ head -c 2048 /dev/zero; head -c 1024 /dev/zero | tr '\0' W; head -c 5120 /dev/zero; } > front.raw
mount -o loop,ro p.img "$mnt" || mount -o loop,ro p.img "$mnt" || exit 1
head -c 8192 "$mnt/f" > front.got
umount "$mnt"
# One after the other: both are mounted at the same place.
contents p.img > after.list
contents base.img > before.list
text=$(judge p.img | head -3; diff after.list before.list | head -3; cmp front.raw front.got)
if grep -q '^first: 28' tree.log && grep -q '^op: 0' tree.log && [ -z "$text" ]; then
    passed=$((passed + 1)); echo "ok   written again after a refusal"
else
    failed=$((failed + 1)); echo "FAIL written again after a refusal: $({ head -3 tree.log; echo "$text"; } | tr '\n' ';')"
fi
refused "no block free: shorten" /f 700000
works "no block free: delete" rm /f 0

make base.img dir
count=$((1 + $(debugfs -R 'htree d' base.img 2>/dev/null | awk '/Indirect levels/ {levels = $3} /Number of entries \(count\)/ && !n {n = $5} END {print levels ? n : 0}')))
fill base.img $((count + 8))
echo "directory: $(debugfs -R 'ex d' base.img 2>/dev/null | wc -l) lines of extents, $count index blocks, $(free base.img) blocks free"
# Names until one finds its block full, and the directory gives up its index.
trigger=
for i in $(seq 1 60); do
    name=/d/$(printf %0230d $((900000 + i)))
    cp base.img p.img
    ./tree p.img create $name 0 n 0 > tree.log 2>&1
    flags=$(debugfs -R 'stat d' p.img 2>/dev/null | sed -n 's/.*Flags: \(0x[0-9a-f]*\).*/\1/p')
    if ! grep -q '^op: 0' tree.log || ((!(flags & 0x1000))); then trigger=$name; break; fi
    cp p.img base.img
done
if [ -z "$trigger" ]; then
    echo "FAIL no name made the directory give up its index"; failed=$((failed + 1))
else
    echo "the index goes with: $(cat tree.log)"
    check "a directory in many pieces gives up its index" create $trigger 0
fi
echo "$passed passed, $failed failed"; [ $failed = 0 ]
