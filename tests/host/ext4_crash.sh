#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# ext4_crash.sh FSDIR DIR [SEEDS] [STEP]: ext2 and ext4 without a journal, and the power goes at every write of an
# operation (every STEPth). Afterwards no block or inode that something points at may be free, every other name must still
# open with its content, and a file that only got longer or shorter must have what it had. FSDIR: fs/ after mkv.sh.
# Needs root for loop mounts.
fs=$(realpath "$1"); core=${CORE:-$fs/../core}; mkdir -p "$2/mnt"; cd "$2" || exit 1
seeds=${3:-2}; step=${4:-1}; mnt=$PWD/mnt; passed=0; failed=0
shopt -s lastpipe            # try runs at the end of a pipe, and counts
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -w -I"$fs/shim" -I"$core" -I"$fs" -I"$fs/e4" -o esw \
    "$fs/esw.c" $(ls "$fs"/ov/e4-*.o | grep -v vol_ext4) "$fs/ov/shim-shim.o" || exit 1
head -c 1500000 /dev/urandom > more.bin

# A directory with an index, a file in many pieces whose tree has leaves that are not full, and files that stay as they are.
make() { # IMAGE MKFS-ARGS...
    local p=$1; shift
    rm -f "$p"; truncate -s 48M "$p"; mkfs.ext4 -q -F "$@" "$p" || exit 1
    mount -o loop "$p" "$mnt" || mount -o loop "$p" "$mnt" || exit 1
    python3 - "$mnt" <<'P'
import ctypes, os, random, sys
mnt, r = sys.argv[1], random.Random(7)
libc = ctypes.CDLL(None, use_errno=True)
def fallocate(f, mode, at, n): assert not libc.fallocate(f, mode, ctypes.c_long(at), ctypes.c_long(n)), os.strerror(ctypes.get_errno())
bs = os.statvfs(mnt).f_bsize
os.mkdir(mnt + '/d')
for i in range(400):
    open(mnt + '/d/a file with a rather long name, number %d' % i, 'wb').write(b'file %d\n' % i * 9)
os.mkdir(mnt + '/d/sub')
open(mnt + '/d/sub/inside', 'wb').write(b'inside\n')
open(mnt + '/big', 'wb').write(r.randbytes(5000000))
libc.syncfs(os.open(mnt, os.O_RDONLY))   # this volume only: others on the machine are not ours to wait for
# free space in single blocks for the fragmented file
ext = True
n = 2400
f = os.open(mnt + '/fill', os.O_RDWR | os.O_CREAT)
try:
    fallocate(f, 0, 0, 2 * n * bs)
    for i in range(0, 2 * n, 2): fallocate(f, 3, i * bs, bs)
except AssertionError:
    ext = False                 # no fallocate on a file without extents
os.fsync(f); os.close(f)
if not ext: os.unlink(mnt + '/fill')
order = list(range(900)); r.shuffle(order)
want = r.randbytes(900 * bs)
f = os.open(mnt + '/frag', os.O_RDWR | os.O_CREAT)
for k, i in enumerate(order):
    os.pwrite(f, want[i * bs:(i + 1) * bs], i * bs)
    if k % 6 == 0: os.fsync(f)
os.fsync(f); os.close(f)
P
    umount "$mnt"
    mount -o loop,ro "$p" "$mnt" || mount -o loop,ro "$p" "$mnt" || exit 1
    (cd "$mnt" && find . -type f ! -name fill -print0 | sort -z | xargs -0 sha256sum) > "$p.sums"
    cp "$mnt/frag" "$p.frag"
    umount "$mnt"
}

# What e2fsck says about things pointed at that are not taken, or names that lead nowhere.
references() {
    local n
    e2fsck -fn "$1" > fsck.log 2>&1
    # An inode that was written and that no name has yet is referenced by nothing, taken or not.
    for n in $(sed -n 's/^Unattached .*inode \([0-9]*\).*/\1/p' fsck.log); do
        sed -i "/^Inode bitmap differences:/s/ +$n\\b//" fsck.log
    done
    # So is a new directory that has no block yet. One with a block and no size stops e2fsck, and counts.
    for n in $(sed -n 's/^Inode \([0-9]*\) is a zero-length directory.*/\1/p' fsck.log); do
        debugfs -R "ncheck $n" "$1" 2>/dev/null | grep -q "^$n[[:space:]]" ||
            sed -i "/^Inode $n is a zero-length/d; /^Inode bitmap differences:/s/ +$n\\b//" fsck.log
    done
    # A count below the number of names: with one of them deleted, what the others still name is free.
    awk '$1 == "Inode" && $3 == "ref" && $4 == "count" && $9 + 0 > $6 + 0' fsck.log | head -4
    grep -E "bitmap differences:.* \+|multiply-claimed|deleted/unused inode|[Cc]orrupt|fails checksum|invalid|illegal|Illegal|unused inodes area|HTREE|is a zero-length|'\.\.' " fsck.log |
        grep -v -E "i_blocks|Free blocks count|Free inodes count|bitmap does not match checksum|descriptor.*checksum|should be <The NULL inode>" | head -4
}

# The files that the operation does not name, and what must still be in the one that changes its length.
others() { # IMAGE SKIP-REGEX FRAG-BYTES
    # Twice more: others on the machine take loop devices at the same moment.
    mount -o loop,ro "$1" "$mnt" 2> mount.log || mount -o loop,ro "$1" "$mnt" 2> mount.log ||
        mount -o loop,ro "$1" "$mnt" 2> mount.log || { echo "does not mount: $(cat mount.log)"; return; }
    if [ -n "$2" ]; then grep -v -E "$2" "$p.sums" > want.sums; else cp "$p.sums" want.sums; fi
    (cd "$mnt" && sha256sum -c --quiet "$OLDPWD/want.sums" 2>&1 | head -3)
    if [ -n "$3" ] && [ "$3" != 0 ]; then
        [ -f "$mnt/frag" ] && cmp -n "$3" "$mnt/frag" "$p.frag" 2>&1 | head -2
    fi
    umount "$mnt"
}

try() { # NAME SKIP-REGEX FRAG-BYTES: commands for esw on standard input
    local name=$1 skip=$2 keep=$3 cuts=0 bad=0 first= n seed text
    cat > ops
    cp "$p" q
    if ! ./esw q < ops > esw.log 2>&1; then
        failed=$((failed + 1)); echo "FAIL $name: $(grep -v done esw.log | head -5)"; return
    fi
    text="$(e2fsck -fn q 2>&1)" || { failed=$((failed + 1)); echo "FAIL $name, no cut: $(echo "$text" | head -6)"; return; }
    text=$(others q "$skip" "$keep")
    [ -z "$text" ] || { failed=$((failed + 1)); echo "FAIL $name, no cut: $text"; return; }
    for ((seed = ${FIRST:-0}; seed < seeds; seed++)); do                      # FIRST: to run the seeds side by side
        for ((n = 1; ; n += step)); do
            cp "$p" q
            SEED=$seed CUT=$n ./esw q < ops > esw.log 2>&1
            [ $? = 9 ] || { grep -q "^reads" esw.log || { echo "esw died at $n: $(tail -5 esw.log)"; bad=$((bad + 1)); }; break; }
            cuts=$((cuts + 1))
            text=$(references q; others q "$skip" "$keep")
            if [ -n "$text" ]; then
                bad=$((bad + 1))
                [ -n "$first" ] || first="CUT=$n SEED=$seed: $(echo "$text" | head -4)"
            fi
        done
    done
    if [ $bad = 0 ]; then passed=$((passed + 1)); echo "ok   $name: $cuts cuts"
    else failed=$((failed + 1)); echo "FAIL $name: $bad of $cuts cuts. $first"; fi
}

run() { # KIND BLOCK MKFS-ARGS...
    local kind=$1 block=$2 full; shift 2
    p=vol.$kind
    make "$p" -b $block "$@"
    full=$((900 * block))
    printf 'rm /big\n' | try "$kind remove a file" ' \./big$' $full
    printf 'truncate /frag %d\n' $((500 * block)) | try "$kind shorten" ' \./frag$' $((500 * block))
    printf 'rm /frag\n' | try "$kind remove the fragmented file" ' \./frag$' 0
    printf 'put /frag more.bin %d\n' $full | try "$kind lengthen" ' \./frag$' $full
    # Names without spaces, as esw takes them
    printf 'rm /d/sub/inside\nrmdir /d/sub\n' | try "$kind remove a directory" ' \./d/sub/' $full
    printf 'mv /big /d/moved\n' | try "$kind move into the indexed directory" ' \./big$' $full
    for i in $(seq 1 12); do echo "create /d/new-file-with-a-name-that-takes-a-lot-of-room-in-its-block-so-that-leaves-fill-up-$i-abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789"; done |
        try "$kind create in the indexed directory" '' $full
    printf 'mkdir /d/new-directory\n' | try "$kind make a directory" '' $full
    printf 'mv /d/sub /moved-directory\n' | try "$kind move a directory out" ' \./d/sub/' $full
}

run ext4 4096 -O ^has_journal
run ext4small 1024 -O ^has_journal
run ext2 1024 -O ^has_journal,^extents,^64bit,^flex_bg,^metadata_csum
echo "$passed passed, $failed failed"; [ $failed = 0 ]
