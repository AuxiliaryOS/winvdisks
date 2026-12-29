#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# f2fs.sh TREE DIR [CASE...]: the writer and the light reader of f2fs where a volume is not as one would think. TREE has
# had its writers built (fs/mkv.sh). Needs root for loop mounts, fsck.f2fs and a kernel with f2fs and
# fscrypt. Cases: checkpoint orphans buckets cleaner recover state synced waiting readonly_feature own project pinned adopt foreign taken replaced seen sum spelled
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")"); tree=$(realpath "$1"); mkdir -p "$2/mnt"; cd "$2" || exit 1; shift 2
help="python3 -I $here/f2fs_help.py"; mnt=$PWD/mnt; loop=; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"; [ -z "$loop" ] || losetup -d "$loop"' EXIT
z=$tree/external/zlib; s=$tree/external/zstd/lib
o="-g -O1 -fsanitize=address,undefined -DWVD_TESTING -DWVD_SMALL_STEPS -DZ_SOLO -DNO_GZIP -DHAVE_MEMCPY -I$tree/core -I$z -I$s"
rm -rf obj; mkdir obj; (
    cd obj || exit 1
    gcc $o -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-missing-field-initializers -c $(ls "$tree"/core/*.c | grep -v plat_km) "$here/f2fs_t.c" &&
    gcc $o -w -include string.h -c "$z"/{adler32,inffast,inflate,inftrees}.c &&
    gcc $o -w -include "$tree/core/zstd_port.h" -DZSTD_LEGACY_SUPPORT=0 -DDEBUGLEVEL=0 -DXXH_NAMESPACE=ZSTD_ -DXXH_NO_STDLIB \
        -DZSTD_DISABLE_ASM -c "$s"/common/{entropy_common,error_private,fse_decompress,xxhash,zstd_common}.c \
        "$s"/decompress/{huf_decompress,zstd_ddict,zstd_decompress,zstd_decompress_block}.c
) || exit 1
gcc -fsanitize=address,undefined obj/*.o $(find "$tree"/fs/ov -name '*.o' ! -name '*vtest*') -o f2fs_t || exit 1

ok() { passed=$((passed + 1)); echo "ok   $1"; }
no() { failed=$((failed + 1)); echo "FAIL $1"; }
check() { local what=$1; shift; if "$@" > check.log 2>&1; then ok "$what"; else no "$what: $(head -3 check.log | cut -c1-160)"; fi; }
fsck() { fsck.f2fs --dry-run "$1" > fsck.log 2>&1; local r=$?; grep -E "\[Fail|ASSERT" fsck.log && return 1; [ $r = 0 ]; }
new() { # FILE SIZE [mkfs.f2fs options]
    local file=$1 size=$2; shift 2; rm -f $file; truncate -s $size $file
    if [ $# = 0 ]; then bash "$here/../../fs/mkfs_android.sh" $file > mkfs.log 2>&1; else mkfs.f2fs -q "$@" $file > mkfs.log 2>&1; fi || { cat mkfs.log; exit 1; }
}
up() { loop=$(losetup -f --show $1) && mount -t f2fs ${2:+-o $2} "$loop" "$mnt" || exit 1; }
down() { umount "$mnt"; losetup -d "$loop"; loop=; }
look() { up $1 ro; }
sys() { echo "$2" > /sys/fs/f2fs/"${loop#/dev/}"/$1; }
run() { local image=$1; shift; ./f2fs_t $image "$@" > run.log 2>&1; local r=$?; grep '^types:' run.log >> types.log; return $r; }
writes() { sed -n 's/^writes //p' run.log; }

# ---- a checkpoint that cannot be read may be the newer one ----
checkpoint() {
    new cp.img 600M; up cp.img
    # as after a power cut, with a file that only the newer checkpoint has
    echo one > $mnt/a; sync; head -c 3000000 /dev/urandom > $mnt/b; sync; cp --sparse=always cp.img cp.cut; down; mv cp.cut cp.img
    local want=$(md5sum < cp.img)
    for where in head tail; do
        cp cp.img q
        printf 'open\ncreate /x\n' | run q -f $($help newer q $where); sed -n 1p run.log
        check "checkpoint $where: nothing is written" test "$(writes)" = 0
        check "checkpoint $where: the image is as it was" test "$(md5sum < q)" = "$want"
        check "checkpoint $where: fsck" fsck q
        look q; check "checkpoint $where: the last file is there" test "$(stat -c %s $mnt/b 2>/dev/null)" = 3000000; down
    done
    cp cp.img q
    check "checkpoint: without a failing read it is written" sh -c "printf 'open\ncreate /x\n' | ./f2fs_t q"
}

# ---- orphan entries that name files that live ----
orphans() {
    new or.img 600M; up or.img
    mkdir $mnt/big $mnt/small
    for i in $(seq 1 300); do echo $i > $mnt/big/file-with-a-rather-long-name-$i; done
    head -c 200000 /dev/urandom > $mnt/big/victim
    head -c 100000 /dev/urandom > $mnt/small/victim
    head -c 100000 /dev/urandom > $mnt/two; ln $mnt/two $mnt/small/again
    python3 -I -c "
import sys; sys.path.insert(0, '$here')
from f2fs_help import encrypt_folder
encrypt_folder('$mnt', '$mnt/enc')" || exit 1
    head -c 100000 /dev/urandom > $mnt/enc/victim
    # files that our writer moves to another folder: the parent that such an inode names does not have it
    head -c 100000 /dev/urandom > $mnt/small/moved; head -c 100000 /dev/urandom > $mnt/small/moved-old
    local moved=$(stat -c %i $mnt/small/moved) old=$(stat -c %i $mnt/small/moved-old) small=$(stat -c %i $mnt/small)
    down
    printf 'open\nmv /small/moved /big/moved\nmv /small/moved-old /big/moved-old\n' | run or.img
    check "orphans: our writer moves files between folders" sh -c "! grep -v -e ': 0$' -e '^writes' run.log"
    check "orphans: a renamed file says that its parent is lost" sh -c "$help inode or.img $moved | grep -q '^1 $small 0x2$'"
    # and one as from a writer that does not say so
    $help unlost or.img $old
    check "orphans: fsck after the moves" fsck or.img
    up or.img; $help key $mnt
    local files="big/victim small/victim two enc/victim big/moved big/moved-old"
    local want="$(cd $mnt && md5sum $files)"
    local inos=$(stat -c %i $mnt/big/victim $mnt/small/victim $mnt/two $mnt/enc/victim $mnt/big/moved $mnt/big/moved-old | tr '\n' ' ')
    # a removed file that is open, and the copy of an atomic write: orphans that are real ones
    rm -f ready; mkfifo ready
    python3 -I - $mnt <<'P' &
import fcntl, os, signal, sys
mnt = sys.argv[1]
a = os.open(mnt + '/gone', os.O_RDWR | os.O_CREAT); os.write(a, os.urandom(4000000)); os.fsync(a); os.unlink(mnt + '/gone')
b = os.open(mnt + '/atomic', os.O_RDWR | os.O_CREAT); os.write(b, os.urandom(400000)); os.fsync(b)
fcntl.ioctl(b, 0xF501); os.pwrite(b, os.urandom(400000), 0)
os.sync()
open(mnt + '/../ready', 'w').close()
signal.pause()
P
    local holder=$!
    timeout 60 cat ready; rm -f ready
    sync; cp --sparse=always or.img or.cut; kill $holder; wait $holder 2>/dev/null; down
    echo "     real orphans: $($help orphans or.cut)"
    cp or.cut q; check "orphans: real ones: open" sh -c "printf 'open\ncreate /x\n' | ./f2fs_t q"; check "orphans: real ones: fsck" fsck q
    cp or.cut q; echo "     with stale entries: $($help orphans q $inos)"
    check "orphans: stale ones: open" sh -c "printf 'open\ncreate /x\n' | ./f2fs_t q"
    check "orphans: stale ones: fsck" fsck q
    up q ro; $help key $mnt
    check "orphans: the files that live are as they were" test "$(cd $mnt && md5sum $files 2>&1)" = "$want"
    check "orphans: the real ones are gone" sh -c "[ ! -e $mnt/gone ] && [ \$(df --output=used -k $mnt | tail -1) -lt 100000 ]"
    down
}

# ---- an inline directory with more than one bucket at level 0 ----
buckets() {
    local level
    for level in 0 2; do
        new dir.img 600M; up dir.img
        sys dir_level $level; mkdir $mnt/d
        for i in $(seq 1 12); do echo $i > $mnt/d/old-$i; done
        down
        cp dir.img q
        { echo open; for i in $(seq 1 600); do echo "create /d/added-$i"; done; } | run q
        check "buckets $level: create" sh -c "! grep -v -e ': 0$' -e '^writes' run.log"
        check "buckets $level: fsck" fsck q
        look q
        check "buckets $level: every name is found" python3 -I -c "
import os
lost = [n for n in ['old-%d' % i for i in range(1, 13)] + ['added-%d' % i for i in range(1, 601)] if not os.path.exists('$mnt/d/' + n)]
assert not lost, '%d lost: %s' % (len(lost), lost[:8])"
        down
    done
}

# Files with a key, and their block numbers
keyed() { # IMAGE OUT FILES...: in the mounted volume
    python3 -I - "$here" "${@}" <<'P'
import sys
sys.path.insert(0, sys.argv[1])
from f2fs_help import blocks
open(sys.argv[2], 'w').write(''.join('%d\n' % b for f in sys.argv[3:] for b in blocks(f)))
P
}

# ---- the cleaner and contents with a key ----
cleaner_of() { # keyed|plain
    new gc.img 300M; up gc.img noinline_data
    python3 -I - "$here" $mnt $1 <<'P' || exit 1
import os, sys
sys.path.insert(0, sys.argv[1])
from f2fs_help import encrypt_folder
mnt = sys.argv[2]
if sys.argv[3] == 'keyed':
    encrypt_folder(mnt, mnt + '/enc')
else:
    os.mkdir(mnt + '/enc')
open(mnt + '/img', 'wb').write(b'x' * 8192)
size = 96 * 1024
count = 0
try:
    while True:
        for i in range(32):
            open('%s/enc/f%d' % (mnt, count), 'wb').write(os.urandom(size))
            count += 1
        os.sync()
        v = os.statvfs(mnt)
        if v.f_bavail * v.f_bsize < 12 << 20:
            break
except OSError:
    pass
# half of every segment is free again, and only that makes room
for i in range(0, count, 2):
    os.unlink('%s/enc/f%d' % (mnt, i))
for i in range(8):
    os.symlink('t' * 200 + str(i), '%s/enc/link%d' % (mnt, i))
P
    sync
    keyed gc.before $mnt/enc/f*
    (cd $mnt && sha256sum enc/f*) > gc.sums
    down
    : > gc.keyed; [ $1 = keyed ] && cp gc.before gc.keyed
    cp gc.img q
    printf 'open\ngrow /img %d\n' $((64 << 20)) | run q -x gc.keyed; sed -n 2p run.log
    # where no room can be made, that is said (-10); what counts is the contents
    if [ $1 = keyed ]; then check "cleaner $1: the file grew, or there is no room" grep -q -e "^grow /img: 0$" -e "^grow /img: -10$" run.log
    else check "cleaner $1: the file grew" grep -q "^grow /img: 0$" run.log; fi
    check "cleaner $1: fsck" fsck q
    up q; [ $1 = keyed ] && $help key $mnt
    check "cleaner $1: contents" sh -c "cd $mnt && sha256sum --quiet -c ../gc.sums"
    keyed gc.after $mnt/enc/f*
    if [ $1 = keyed ]; then check "cleaner $1: they are where they were" cmp gc.before gc.after
    else check "cleaner $1: they were moved" sh -c '! cmp -s gc.before gc.after'; fi
    check "cleaner $1: links" sh -c "for i in 0 1 2 3 4 5 6 7; do readlink $mnt/enc/link\$i | grep -q \"\$i\$\" || exit 1; done"
    down
}

# ---- encrypted symlinks in segments that are cleaned: moved as they are ----
links() {
    new ln.img 300M; up ln.img noinline_data
    python3 -I - "$here" $mnt <<'P' || exit 1
import os, sys
sys.path.insert(0, sys.argv[1])
from f2fs_help import encrypt_folder
mnt = sys.argv[2]
encrypt_folder(mnt, mnt + '/enc')
os.mkdir(mnt + '/plain')
open(mnt + '/img', 'wb').write(b'x' * 8192)
count = 0
try:
    while True:
        for i in range(32):
            open('%s/plain/f%d' % (mnt, count), 'wb').write(os.urandom(96 * 1024))
            count += 1
        os.symlink('t' * 200 + str(count), '%s/enc/link%d' % (mnt, count))
        os.sync()                                   # a link's block lies between those of the files
        v = os.statvfs(mnt)
        if v.f_bavail * v.f_bsize < 12 << 20:
            break
except OSError:
    pass
for i in range(0, count, 2):
    os.unlink('%s/plain/f%d' % (mnt, i))
P
    sync
    local inos=$(cd $mnt/enc && stat -c %i link*)
    (cd $mnt/enc && for i in link*; do echo "$i $(readlink $i)"; done) > ln.targets
    down
    $help addr ln.img $inos > ln.before
    cp ln.img q; printf 'open\ngrow /img %d\n' $((64 << 20)) | run q
    check "links: the file grew" grep -q "^grow /img: 0$" run.log
    check "links: fsck" fsck q
    $help addr q $inos > ln.after
    local moved=$(diff ln.before ln.after | grep -c '^>')
    echo "     $(wc -l < ln.before) links, $moved moved"
    check "links: links were in segments that were cleaned" test $moved -gt 0
    up q; $help key $mnt
    (cd $mnt/enc && for i in link*; do echo "$i $(readlink $i)"; done) > ln.now
    check "links: each names what it named" cmp ln.targets ln.now
    down
}

# A file that is open stays where it is while another one grows and the cleaner makes room for it
held() {
    local round
    new gc.img 300M; up gc.img noinline_data
    python3 -I - $mnt <<'P' || exit 1
import os, sys
mnt = sys.argv[1]
os.mkdir(mnt + '/d')
open(mnt + '/img', 'wb').write(b'x' * 8192)
count = 0
try:
    while True:
        for i in range(32):
            open('%s/d/f%d' % (mnt, count), 'wb').write(os.urandom(96 * 1024))
            count += 1
        os.sync()
        v = os.statvfs(mnt)
        if v.f_bavail * v.f_bsize < 12 << 20:
            break
except OSError:
    pass
for i in range(0, count, 2):
    os.unlink('%s/d/f%d' % (mnt, i))
P
    sync; keyed gc.before $mnt/d/f*; (cd $mnt && sha256sum d/f*) > gc.sums
    local files=$(cd $mnt && ls d/*)
    mkdir -p orig; cp $mnt/d/* orig/
    down
    # which file the cleaner takes is found without a reader: one that moves then has to stay when it is open
    cp gc.img q; printf 'fgrow /img %d\n' $((64 << 20)) | run q
    check "held: the image grows" grep -q "^fgrow /img: 0$" run.log
    up q; local f moved=
    for f in $files; do
        keyed gc.one $mnt/$f
        keyed_old $f > gc.was
        cmp -s gc.was gc.one || { moved=$f; break; }
    done
    down
    check "held: the cleaner moves files that are not open" test -n "$moved"
    [ -n "$moved" ] || return
    cp gc.img q; printf 'ropen /%s\nfgrow /img %d\n' $moved $((64 << 20)) | run q
    check "held: the image grows while the file is open" grep -q "^fgrow /img: 0$" run.log
    up q
    keyed gc.one $mnt/$moved; keyed_old $moved > gc.was
    check "held: the open file is where it was" cmp gc.was gc.one
    check "held: contents" sh -c "cd $mnt && sha256sum --quiet -c ../gc.sums"
    down
    # a change of our own fails half way, and the next one opens the writer again, which recovers
    local n
    for n in 0 100 1500 4000 6500; do
        cp gc.img q
        printf 'ropen /%s\nfail %d\nfgrow /img %d\nheal\nfgrow /img %d\n' $moved $n $((64 << 20)) $((64 << 20)) | run q
        check "held, failed after $n writes: it failed, and then grows" sh -c \
            "[ \"\$(sed -n 's/^fgrow .*: /,/p' run.log | tr -d '\n' | grep -c '^,-[0-9]*,0\$')\" = 1 ]"
        check "held, failed after $n writes: fsck" fsck q
        up q
        keyed gc.one $mnt/$moved; keyed_old $moved > gc.was
        check "held, failed after $n writes: the open file is where it was" cmp gc.was gc.one
        check "held, failed after $n writes: contents" sh -c "cd $mnt && sha256sum --quiet -c ../gc.sums"
        down
    done
    # a remove that fails between taking the name and giving back the space leaves an orphan: here recovery has work to do
    local other found=
    for other in $files; do [ $other = $moved ] || break; done
    for n in $(seq 1 60); do
        cp gc.img q
        printf 'ropen /%s\nfail %d\nfrm /%s\n' $moved $n $other | run q
        $help orphans q > orphans.log 2>&1 && { found=$n; break; }
    done
    check "held: a remove that failed left an orphan" test -n "$found"
    [ -n "$found" ] || return
    # Around a recovery, the file that was open before is read through its old handle, which is also asked where it is.
    # recovered: it did take place, a newer checkpoint and the orphan gone.
    recovered() { awk '/^state cp=/{split($2, v, "="); split($3, o, "="); n++; cp[n] = v[2]; orphan[n] = o[2]}
                       END {exit !(n == 2 && orphan[1] == 1 && orphan[2] == 0 && cp[2] + 0 > cp[1] + 0)}' run.log; }
    same_handle() { # NAME
        check "$1: the old handle reads the file as it was" sh -c "cmp r.0 orig/${moved#d/} && cmp r.1 orig/${moved#d/} && cmp r.2 orig/${moved#d/}"
        check "$1: the old handle says the same places" sh -c "[ -s p.0 ] && cmp p.0 p.1 && cmp p.0 p.2"
    }
    local seen="rplace p.%s\nrdump r.%s\n"
    # a file opened only now, with the reader still there: the writer recovers first
    cp gc.img q; rm -f p.? r.?
    printf "ropen /%s\n$seen""fail %d\nfrm /%s\nheal\nstate\n$seen""fgrow /img %d\nstate\n$seen" \
        $moved 0 0 $found $other 1 1 $((64 << 20)) 2 2 | run q
    check "held, orphan and a reader: a new writer recovers and grows" grep -q "^fgrow /img: 0$" run.log
    check "held, orphan and a reader: recovery took place" recovered
    same_handle "held, orphan and a reader"
    check "held, orphan and a reader: it is reclaimed" sh -c "! $help orphans q"
    up q
    keyed gc.one $mnt/$moved; keyed_old $moved > gc.was
    check "held, orphan and a reader: the open file is where it was" cmp gc.was gc.one
    down
    # an image that was open before: its growing opens the writer, which recovers
    cp gc.img q; rm -f p.? r.?
    printf "ropen /%s\nwopen /img\n$seen""fail %d\nfrm /%s\nheal\nstate\n$seen""wgrow %d\nstate\n$seen" \
        $moved 0 0 $found $other 1 1 $((64 << 20)) 2 2 | run q
    check "held, orphan of our own: the image grows" grep -q "^wgrow [0-9]*: 0$" run.log
    check "held, orphan of our own: recovery took place" recovered
    same_handle "held, orphan of our own"
    check "held, orphan of our own: fsck" fsck q
    check "held, orphan of our own: it is reclaimed" sh -c "! $help orphans q"
    up q
    keyed gc.one $mnt/$moved; keyed_old $moved > gc.was
    check "held, orphan of our own: the open file is where it was" cmp gc.was gc.one
    check "held, orphan of our own: contents" sh -c "cd $mnt && grep -v ' $other\$' ../gc.sums | sha256sum --quiet -c - && [ ! -e $other ]"
    down
}
# The blocks that a file of gc.before had: they are listed in the order of d/f*, 24 to a file
keyed_old() { awk -v n=$(echo "$files" | grep -nx "$1" | cut -d: -f1) 'NR > (n - 1) * 24 && NR <= n * 24' gc.before; }
cleaner() { cleaner_of keyed; cleaner_of plain; held; }

# A removed file that stays open, until the copy of the volume as it is has been made
hold() { # FILE, then what is run while it is open
    local file=$1 holder; shift
    rm -f ready; mkfifo ready
    python3 -I -c "
import os, signal
f = os.open('$file', os.O_RDONLY); os.unlink('$file'); open('$PWD/ready', 'w').close(); signal.pause()" &
    holder=$!
    timeout 60 cat ready; rm -f ready
    "$@"
    kill $holder; wait $holder 2>/dev/null
}

# ---- a synced block in a segment in which the recovery frees all else ----
# The summaries of that segment are what the checkpoint before the recovery needs, and they are written before the new one.
adopt() {
    new ad.img 600M; up ad.img fsync_mode=nobarrier
    sys ipu_policy 32
    sys cp_interval 100000
    python3 -I -c "
import sys; sys.path.insert(0, '$here')
from f2fs_help import encrypt_folder
encrypt_folder('$mnt', '$mnt/enc')" || exit 1
    head -c 8192 /dev/urandom > $mnt/enc/e; sync
    head -c 4194304 /dev/urandom > $mnt/gone; sync
    python3 -I -c "
import ctypes, os
libc = ctypes.CDLL(None)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
f = os.open('$mnt/gone', os.O_RDWR)
for k in range(0, 1024, 2):
    assert not libc.fallocate(f, 3, k * 4096, 4096)"
    sync; head -c 4194304 /dev/urandom > $mnt/filler; sync
    keyed gone.blocks $mnt/gone
    local e=$(stat -c %i $mnt/enc/e)
    after_unlink() {
        sync
        head -c 4096 /dev/urandom >> $mnt/enc/e; sync -d $mnt/enc/e
        (cd $mnt && sha256sum enc/e filler) > ad.sums
        cp --sparse=always ad.img ad.cut
    }
    hold $mnt/gone after_unlink
    down
    local placed=$($help place ad.cut $e 2 gone.blocks)
    check "adopt: the synced block is in a segment of the orphan" test -n "$placed"
    [ -n "$placed" ] || return
    echo "     block ${placed% *} in a segment with ${placed#* } blocks of the orphan"
    cp ad.cut q; echo open | run q; sed -n 1p run.log
    local all=$(writes)
    check "adopt: recovered" grep -q "^open : 0$" run.log
    check "adopt: fsck" fsck q
    up q; $help key $mnt
    check "adopt: contents" sh -c "cd $mnt && sha256sum --quiet -c ../ad.sums && [ ! -e gone ]"
    keyed e.after $mnt/enc/e
    check "adopt: the block was taken where it is" test "$(sed -n 3p e.after)" = ${placed% *}
    down
    # the power goes after each write of the recovery in turn; the next one has to finish it
    local n bad=
    for n in $(seq 0 $((all - 1))); do
        cp ad.cut q
        printf 'fail %d\nopen\n' $n | run q
        echo open | run q
        grep -q "^open : 0$" run.log && fsck q > /dev/null || bad="$bad $n"
    done
    check "adopt: the power cut after any of $all writes leaves a volume that is recovered${bad:+ (not after:$bad)}" test -z "$bad"
}

# ---- a pointer of the checkpoint that names the block of another file ----
# The recovery takes a synced block for a file and gives up the one that the checkpoint has there: that has to be its own.
foreign() {
    new fo.img 600M; up fo.img fsync_mode=nobarrier
    sys ipu_policy 32
    sys cp_interval 100000
    python3 -I -c "
import sys; sys.path.insert(0, '$here')
from f2fs_help import encrypt_folder
encrypt_folder('$mnt', '$mnt/enc')" || exit 1
    head -c 6000000 /dev/urandom > $mnt/enc/e; head -c 100000 /dev/urandom > $mnt/victim; sync
    keyed victim.blocks $mnt/victim
    local e=$(stat -c %i $mnt/enc/e)
    dd if=/dev/urandom of=$mnt/enc/e bs=4096 seek=1000 count=1 conv=notrunc,fsync status=none
    (cd $mnt && sha256sum victim) > fo.sums
    cp --sparse=always fo.img fo.cut; down
    cp fo.cut q; echo open | run q
    check "foreign: sound, it is recovered" grep -q "^open : 0$" run.log
    cp fo.cut q; $help redirect q $e 1000 $(head -1 victim.blocks)
    local want=$(md5sum < q)
    echo open | run q; sed -n 1p run.log
    check "foreign: refused as damaged" grep -q "^open : -4$" run.log
    check "foreign: nothing is written" test "$(md5sum < q)" = "$want"
    up q ro,norecovery       # Linux's own recovery would stumble over the damage, too
    check "foreign: the other file is as it was" sh -c "cd $mnt && sha256sum --quiet -c ../fo.sums"
    down
}

# ---- a damaged pointer that names a block which the recovery itself has just given out ----
# The first file gets a new block for what it synced. The pointer of the second one names that place, which was free in the
# checkpoint: the second file must not give it up or write over it. Its block is copied by the recovery, or, with a key
# of its own, taken where it is.
taken() {
    local kind second
    for kind in copied keyed; do
        new tk.img 600M; up tk.img fsync_mode=nobarrier
        sys ipu_policy 32
        sys cp_interval 100000
        python3 -I -c "
import sys; sys.path.insert(0, '$here')
from f2fs_help import encrypt_folder
encrypt_folder('$mnt', '$mnt/enc')" || exit 1
        second=$mnt/b; [ $kind = keyed ] && second=$mnt/enc/b
        head -c 40000 /dev/urandom > $mnt/a; head -c 6000000 /dev/urandom > $second; sync
        local b=$(stat -c %i $second)
        # recovery handles the file that was synced last first
        dd if=/dev/urandom of=$second bs=4096 seek=1000 count=1 conv=notrunc,fsync status=none
        dd if=/dev/urandom of=$mnt/a bs=4096 seek=3 count=1 conv=notrunc,fsync status=none
        (cd $mnt && sha256sum a) > tk.sums
        cp --sparse=always tk.img tk.cut; down
        # where the recovery puts the block of the first file, the same every time
        cp tk.cut q; echo open | run q
        check "taken, $kind: sound, it is recovered" grep -q "^open : 0$" run.log
        up q ro; keyed a.blocks $mnt/a; down
        local place=$(sed -n 4p a.blocks)
        cp tk.cut q; $help redirect q $b 1000 $place
        local want=$(md5sum < q)
        echo open | run q; sed -n 1p run.log
        check "taken, $kind: refused as damaged" grep -q "^open : -4$" run.log
        check "taken, $kind: nothing is written" test "$(md5sum < q)" = "$want"
        if grep -q "^open : 0$" run.log; then
            up q ro
            check "taken, $kind: the first file has what it synced" sh -c "cd $mnt && sha256sum --quiet -c ../tk.sums"
            down
        fi
    done
}

# ---- a file that grew, was synced, and was then replaced by another of its name ----
# The recovery first makes the file longer, with nodes that are new in its transaction and have no place yet, and then
# frees all of it for the new one.
replaced() {
    local kind dir
    for kind in plain keyed; do
        new rp.img 600M; up rp.img fsync_mode=nobarrier
        sys cp_interval 100000
        dir=d
        if [ $kind = keyed ]; then
            python3 -I -c "
import sys; sys.path.insert(0, '$here')
from f2fs_help import encrypt_folder
encrypt_folder('$mnt', '$mnt/d')" || exit 1
        else mkdir $mnt/d; fi
        head -c 8192 /dev/urandom > $mnt/d/a; sync
        dd if=/dev/urandom of=$mnt/d/a bs=64K seek=1 count=96 conv=notrunc,fsync status=none
        rm $mnt/d/a
        dd if=/dev/urandom of=$mnt/d/a bs=4096 count=3 conv=fsync status=none
        (cd $mnt && sha256sum d/a) > rp.sums
        cp --sparse=always rp.img rp.cut; down
        cp rp.cut q; up q; [ $kind = keyed ] && $help key $mnt
        check "replaced, $kind: Linux recovers the new file" sh -c "cd $mnt && sha256sum --quiet -c ../rp.sums"
        down
        cp rp.cut q; echo open | run q; sed -n 1p run.log
        check "replaced, $kind: recovered" grep -q "^open : 0$" run.log
        check "replaced, $kind: fsck" fsck q
        up q; [ $kind = keyed ] && $help key $mnt
        check "replaced, $kind: the new file is there" sh -c "cd $mnt && sha256sum --quiet -c ../rp.sums && [ \$(ls d | wc -l) = 1 ]"
        check "replaced, $kind: and all of the old one is free" sh -c "[ \$(df --output=used -k $mnt | tail -1) -lt 100000 ]"
        down
    done
}

# ---- names in a folder that folds case, recovered by the writer as Linux does it ----
cased() {
    local kind who
    for kind in renamed replaced; do
        new cs.img 600M; up cs.img fsync_mode=nobarrier
        sys cp_interval 100000
        mkdir $mnt/d; chattr +F $mnt/d
        head -c 8192 /dev/urandom > $mnt/d/Name; sync
        if [ $kind = renamed ]; then
            mv $mnt/d/Name $mnt/d/NAME
            dd if=/dev/urandom of=$mnt/d/NAME bs=4096 count=3 conv=notrunc,fsync status=none
        else
            rm $mnt/d/Name
            dd if=/dev/urandom of=$mnt/d/name bs=4096 count=3 conv=fsync status=none
        fi
        cp --sparse=always cs.img cs.cut; down
        for who in linux writer; do
            cp cs.cut q
            if [ $who = writer ]; then
                echo open | run q; check "cased, $kind: the writer recovers" grep -q "^open : 0$" run.log
            else
                up q; down
            fi
            check "cased, $kind, $who: fsck" fsck q
            up q ro
            (cd $mnt/d && ls -i && sha256sum *) > cs.$who
            down
        done
        check "cased, $kind: the same names, inodes and contents as from Linux" cmp cs.linux cs.writer
        sed 's/^/     /' cs.linux
    done
}

# ---- a folder whose pointer names a block that the recovery has just written ----
# It is read to find a name: what is there is another file's, here one that looks like a block of a folder.
seen() {
    new se.img 600M; up se.img fsync_mode=nobarrier
    sys ipu_policy 32
    sys cp_interval 100000
    mkdir $mnt/d
    python3 -I -c "
for i in range(300): open('$mnt/d/f%d' % i, 'wb').close()"
    head -c 40000 /dev/urandom > $mnt/a; sync
    local d=$(stat -c %i $mnt/d)
    $help fullblock full.block
    dd if=full.block of=$mnt/a bs=4096 seek=3 count=1 conv=notrunc,fsync status=none
    dd if=/dev/urandom of=$mnt/d/new bs=4096 count=1 conv=fsync status=none
    cp --sparse=always se.img se.cut; down
    cp se.cut q; echo open | run q
    check "seen: sound, it is recovered" grep -q "^open : 0$" run.log
    up q ro; keyed a.blocks $mnt/a; down
    cp se.cut q; $help pointer q $d 0 $(sed -n 4p a.blocks)
    local want=$(md5sum < q)
    echo open | run q; sed -n 1p run.log
    check "seen: the block of the other file is not read as a folder" grep -q "^open : -4$" run.log
    check "seen: nothing is written" test "$(md5sum < q)" = "$want"
}

# ---- an inode whose sum does not hold ----
sum() {
    new su.img 600M; up su.img
    head -c 100000 /dev/urandom > $mnt/live; head -c 100000 /dev/urandom > $mnt/gone; sync
    local live=$(stat -c %i $mnt/live) gone=$(stat -c %i $mnt/gone)
    hold $mnt/gone eval 'sync; cp --sparse=always su.img su.cut'
    down
    local what want
    cp su.cut q; echo open | run q
    check "sum: a sound orphan is reclaimed" grep -q "^open : 0$" run.log
    # the root folder: looked at before anything is recovered
    cp su.cut q; $help patch q 3 32 1; want=$(md5sum < q)
    echo open | run q
    check "sum, the root folder: refused as damaged" grep -q "^open : -4$" run.log
    check "sum, the root folder: nothing is written, though there is something to recover" test "$(md5sum < q)" = "$want"
    # without sums, the root folder can be wrong in a way that only reading all of it shows: no blocks at all (24)
    new sr.img 600M -f -O extra_attr; up sr.img
    head -c 100000 /dev/urandom > $mnt/gone; sync
    hold $mnt/gone eval 'sync; cp --sparse=always sr.img sr.cut'
    down
    cp sr.cut q; echo open | run q
    check "sum, no sums: a sound volume is recovered" grep -q "^open : 0$" run.log
    cp sr.cut q; $help patch q 3 24 0; want=$(md5sum < q)
    echo open | run q; sed -n 1p run.log
    check "sum, no sums, the root folder: refused" sh -c "grep -q '^open : -' run.log"
    check "sum, no sums, the root folder: nothing is written, though there is something to recover" test "$(md5sum < q)" = "$want"
    # 12: the links; 32: a time
    for what in "a live file without links, listed:$live 12 0:$live" "an orphan with a link:$gone 12 1:" "a listed file with another time:$live 32 1:$live"; do
        local text=${what%%:*} rest=${what#*:}
        cp su.cut q; [ -z "${rest#*:}" ] || $help orphans q ${rest#*:} > /dev/null
        $help patch q ${rest%:*}
        want=$(md5sum < q)
        echo open | run q
        check "sum, $text: refused as damaged" grep -q "^open : -4$" run.log
        check "sum, $text: nothing is written" test "$(md5sum < q)" = "$want"
    done
}

# ---- synced after the last checkpoint, with a key ----
recover() {
    new re.img 600M; up re.img fsync_mode=nobarrier
    sys ipu_policy 16
    sys cp_interval 100000      # no checkpoint of its own between the sync and the copy
    python3 -I - "$here" $mnt <<'P' || exit 1
import os, sys
sys.path.insert(0, sys.argv[1])
from f2fs_help import encrypt_folder
mnt = sys.argv[2]
encrypt_folder(mnt, mnt + '/enc')
open(mnt + '/enc/a', 'wb').write(os.urandom(6000000))
open(mnt + '/plain', 'wb').write(os.urandom(3000000))
os.sync()
def write(path, at, n):
    f = os.open(path, os.O_RDWR | os.O_CREAT)
    os.pwrite(f, os.urandom(n), at)
    os.fsync(f)
    os.close(f)
write(mnt + '/enc/a', 1000000, 2000000)
write(mnt + '/enc/a', 6000000, 500000)
write(mnt + '/enc/new', 0, 700000)
write(mnt + '/plain', 500000, 1000000)
P
    keyed re.keyed $mnt/enc/a $mnt/enc/new
    (cd $mnt && sha256sum enc/a enc/new plain) > re.sums
    cp --sparse=always re.img q; down
    printf 'open\ncreate /x\n' | run q -x re.keyed; sed -n 1p run.log
    check "recover: the writer takes the volume" grep -q "^open : 0$" run.log
    check "recover: fsck" fsck q
    up q; $help key $mnt
    check "recover: contents" sh -c "cd $mnt && sha256sum -c ../re.sums"
    keyed re.after $mnt/enc/a $mnt/enc/new
    check "recover: the synced blocks were taken where they are" cmp re.keyed re.after
    local names=$(ls -A $mnt/enc | wc -l)
    down
    # without the key, nothing can be made in an encrypted folder
    printf 'open\ncreate /enc/x\nmkdir /enc/y\n' | run q
    check "recover: nothing is made in an encrypted folder" sh -c "! grep -q -e '^create /enc/x: 0$' -e '^mkdir /enc/y: 0$' run.log"
    check "recover: fsck after that" fsck q
    up q ro; $help key $mnt
    check "recover: the folder is as it was" test $(ls -A $mnt/enc | wc -l) = $names
    down
}

# ---- the light reader judges a volume as the writer does ----
# What it says of a volume shows when a file is open to read: a second one is opened to write without the writer only if
# the volume is clean (0), else that is refused (-13) until the reader is gone.
judged() { printf 'ropen /a\nfopen /b\n' | run $1; grep -q "^ropen /a: 0$" run.log && grep -q "^fopen /b: $2$" run.log; }

state() {
    local what
    for what in "plain 0 0" "fsck 0x10 -13" "error 0x8 -13" "resize 0x4000 -13" "disabled 0x1000 -13" "fast-boot 0x20 -13"; do
        set -- $what
        new st.img 600M; up st.img
        head -c 100000 /dev/urandom > $mnt/a; head -c 100000 /dev/urandom > $mnt/b; down
        [ $2 = 0 ] || $help flag st.img $2
        check "state $1: a reader says $3" judged st.img $3
    done
    new st.img 600M; up st.img
    head -c 100000 /dev/urandom > $mnt/a; echo b > $mnt/b
    local a=$(stat -c %i $mnt/a) b=$(stat -c %i $mnt/b); down
    $help point st.img $a $b
    echo "fopen /a" | run st.img
    check "state: a data pointer into a node segment is refused" sh -c "! grep -q 'fopen /a: 0$' run.log"
}

# ---- a volume is writable to the light reader only if the writer takes it and no mount would recover anything ----
synced() {
    local kind options want
    for kind in refused taken; do
        # refused: with compression, which the writer does not take
        options=; [ $kind = refused ] && options="-f -O extra_attr,compression"
        new sy.img 600M $options; up sy.img fsync_mode=nobarrier
        head -c 100000 /dev/urandom > $mnt/a; head -c 100000 /dev/urandom > $mnt/b; down
        cp sy.img q; want=$(md5sum < q); echo "fopen /a" | run q
        if [ $kind = refused ]; then
            check "synced $kind: clean: writable in place, without the writer" grep -q "^fopen /a: 0$" run.log
            check "synced $kind: clean: opening writes nothing" test "$(md5sum < q)" = "$want"
        else check "synced $kind: clean: writable" grep -q "^fopen /a: 0$" run.log; check "synced $kind: clean, a reader says 0" judged q 0; fi
        up sy.img fsync_mode=nobarrier; sys cp_interval 100000
        python3 -I -c "
import os
f = os.open('$mnt/c', os.O_RDWR | os.O_CREAT); os.write(f, os.urandom(300000)); os.fsync(f)"
        cp --sparse=always sy.img sy.cut; down
        cp sy.cut q; want=$(md5sum < q); echo "fopen /a" | run q; sed -n 1p run.log
        if [ $kind = refused ]; then
            check "synced $kind: a synced file waits: read only" grep -q "^fopen /a: -9$" run.log
            check "synced $kind: a synced file waits: nothing is written" test "$(md5sum < q)" = "$want"
        else
            check "synced $kind: a synced file waits: recovered, then writable" grep -q "^fopen /a: 0$" run.log
            cp sy.cut q; want=$(md5sum < q)
            check "synced $kind: with a reader: busy" judged q -13
            check "synced $kind: with a reader: nothing is written" test "$(md5sum < q)" = "$want"
            # as a running Android leaves it: no mark of an unmount, and nodes that were not synced
            check "synced $kind: nodes without the mark of a sync" test $($help unmark q) -gt 0
            want=$(md5sum < q)
            check "synced $kind: nodes without the mark, no unmount: a reader says 0" judged q 0
            check "synced $kind: nodes without the mark: nothing is written" test "$(md5sum < q)" = "$want"
        fi
    done
}

# ---- orphans that wait are something to recover, too ----
waiting() {
    new wa.img 600M; up wa.img
    head -c 100000 /dev/urandom > $mnt/a; head -c 100000 /dev/urandom > $mnt/b
    mkfifo ready
    python3 -I - $mnt <<'P' &
import os, signal, sys
mnt = sys.argv[1]
f = os.open(mnt + '/gone', os.O_RDWR | os.O_CREAT); os.write(f, os.urandom(400000)); os.unlink(mnt + '/gone')
os.sync()
open(mnt + '/../ready', 'w').close()
signal.pause()
P
    local holder=$!
    timeout 60 cat ready; rm -f ready
    cp --sparse=always wa.img wa.cut; kill $holder; wait $holder 2>/dev/null; down
    cp wa.cut q; local want=$(md5sum < q)
    echo "     orphans: $($help orphans q)"
    printf 'ropen /a\nfopen /b\n' | run q
    check "waiting: orphans and a reader: busy" grep -q "^fopen /b: -13$" run.log
    check "waiting: orphans and a reader: nothing is written" test "$(md5sum < q)" = "$want"
    echo "fopen /b" | run q
    check "waiting: orphans alone: recovered, then writable" grep -q "^fopen /b: 0$" run.log
    printf 'ropen /a\nfopen /b\n' | run q
    check "waiting: after the writer, a reader finds it clean" grep -q "^fopen /b: 0$" run.log
    printf 'open\ncreate /c\nrm /b\n' | run q
    printf 'ropen /a\nfopen /c\n' | run q
    check "waiting: after changes of the writer, too" grep -q "^fopen /c: 0$" run.log
}

# ---- a volume that says it is read only ----
readonly_feature() {
    new ro.img 600M; up ro.img fsync_mode=nobarrier; sys cp_interval 100000
    head -c 100000 /dev/urandom > $mnt/a; sync
    python3 -I -c "
import os
f = os.open('$mnt/c', os.O_RDWR | os.O_CREAT); os.write(f, os.urandom(300000)); os.fsync(f)"
    cp --sparse=always ro.img ro.cut; down
    for what in ro.img ro.cut; do
        cp $what q; $help feature q 0x4000; local want=$(md5sum < q)
        echo "fopen /a" | run q
        check "read-only feature ($what): not opened to write" grep -q "^fopen /a: -9$" run.log
        echo "open" | run q
        check "read-only feature ($what): the writer does not take it" grep -q "^open : -9$" run.log
        check "read-only feature ($what): nothing is written" test "$(md5sum < q)" = "$want"
    done
}

# ---- whose the blocks of a file are is proved before it is written ----
# Every file of the image is opened to write. With a reader open first the writer does not run, so that the light reader
# alone judges what Linux left there, and nothing may be written.
all_own() { # WHAT IMAGE
    cp --sparse=always $2 own.list; up own.list ro; $help files $mnt > own.names; down
    local first=$(head -1 own.names) n=$(wc -l < own.names)
    cp --sparse=always $2 q
    # the one that is read is opened to write in a second run, with another one read
    { echo "ropen $first"; sed '1d; s/^/fopen /' own.names; } | run q
    mv run.log own.log
    printf 'ropen %s\nfopen %s\n' $(sed -n 2p own.names) $first | run q; cat own.log >> run.log
    echo "     $1: $n files, checkpoint flags $($help cpflags q)"
    check "own, $1: no file is refused ($n)" sh -c "[ $n -gt 1 ] && [ \$(grep -c '^fopen .*: 0$' run.log) = $n ]"
    check "own, $1: nothing is written" sh -c "[ \$(grep -c '^writes 0$' run.log) = 2 ]"
}

# What Linux does to files, so that blocks and nodes change their places
busy() { # MOUNT
    python3 -I - $1 <<'P'
import ctypes, fcntl, os, random, struct, sys
mnt, r = sys.argv[1], random.Random(1)
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
def path(n): return mnt + '/' + n
def put(n, at, size):
    f = os.open(path(n), os.O_RDWR | os.O_CREAT)
    os.pwrite(f, os.urandom(size), at)
    os.close(f)
# direct, indirect and double indirect nodes: a sparse file with pieces far apart
for at in (0, 3 << 20, 8 << 20, 12 << 20, 100 << 20, 4200 << 20, 8300 << 20, 9000 << 20):
    put('sparse', at, 65536)
put('dense', 0, 24 << 20)
os.mkdir(path('d'))
for i in range(600):
    put('d/s%d' % i, 0, r.randrange(1, 40000))
put('grown', 0, 100)                                    # inline, and then not
os.sync()
put('grown', 100, 200000)
for i in range(0, 600, 3):
    os.unlink(path('d/s%d' % i))
for i in range(1, 600, 3):
    put('d/s%d' % i, r.randrange(0, 20000), 9000)
os.link(path('d/s1'), path('linked'))
os.rename(path('d/s2'), path('renamed'))
os.truncate(path('dense'), 20 << 20)
os.sync()
# ranges that move within a file, holes, and blocks that are only reserved
for mode, at, size in ((0x08, 4 << 20, 1 << 20), (0x20, 2 << 20, 1 << 20), (0x03, 6 << 20, 1 << 20), (0x10, 9 << 20, 1 << 20)):
    f = os.open(path('dense'), os.O_RDWR)
    if libc.fallocate(f, mode, at, size):
        print('     fallocate %#x: %s' % (mode, os.strerror(ctypes.get_errno())))
    os.close(f)
f = os.open(path('reserved'), os.O_RDWR | os.O_CREAT); libc.fallocate(f, 0, 0, 5 << 20); os.pwrite(f, os.urandom(8192), 1 << 20); os.close(f)
# an atomic write
put('atomic', 0, 2 << 20)
os.sync()
f = os.open(path('atomic'), os.O_RDWR)
fcntl.ioctl(f, 0xF501); os.pwrite(f, os.urandom(1 << 20), 4096); fcntl.ioctl(f, 0xF502)
os.close(f)
# a pinned file, in the log of its own
f = os.open(path('pinned'), os.O_RDWR | os.O_CREAT)
try:
    fcntl.ioctl(f, 0x4004F50D, struct.pack('<I', 1))
    libc.fallocate(f, 0, 0, 4 << 20)
    os.pwrite(f, os.urandom(1 << 20), 0)
except OSError as e:
    print('     pinned: %s' % e)
os.close(f)
# synced, and the rest of the volume not
f = os.open(path('synced'), os.O_RDWR | os.O_CREAT); os.write(f, os.urandom(300000)); os.fsync(f); os.close(f)
P
}

# Fill, make holes, write into them, and have Linux clean
churn() { # MOUNT
    python3 -I - $1 <<'P'
import fcntl, os, random, struct, sys
mnt, r = sys.argv[1], random.Random(2)
n = 0
try:
    while True:
        for i in range(64):
            open('%s/c%d' % (mnt, n), 'wb').write(os.urandom(r.randrange(20000, 200000)))
            n += 1
        os.sync()
        v = os.statvfs(mnt)
        if v.f_bavail * v.f_bsize < 20 << 20:
            break
except OSError:
    pass
for turn in range(6):
    for i in r.sample(range(n), n // 6):
        p = '%s/c%d' % (mnt, i)
        try:
            if os.path.exists(p) and i % 2:
                os.unlink(p)
            else:
                f = os.open(p, os.O_RDWR | os.O_CREAT)
                for k in range(4):
                    os.pwrite(f, os.urandom(4096), r.randrange(0, 40) * 4096)
                os.close(f)
        except OSError:
            pass
    os.sync()
    f = os.open(mnt, os.O_RDONLY)
    for k in range(20):
        try:
            fcntl.ioctl(f, 0x4004F506, struct.pack('<I', 1))    # one round of cleaning
        except OSError:
            break
    os.close(f)
    os.sync()
P
}

own() {
    local options what
    for what in android plain nat-bitmap; do
        case $what in
        android) options= ;;
        plain) options="-f" ;;
        nat-bitmap) options="-f -i -O extra_attr,inode_checksum,sb_checksum,flexible_inline_xattr" ;;
        esac
        new ow.img 700M $options; up ow.img; busy $mnt; down
        # mounted anew, as an atomic write leaves its copy an orphan for as long as the file is in memory
        up ow.img; head -c 500000 /dev/urandom > $mnt/again; mkdir $mnt/more; echo x > $mnt/more/y
        head -c 200000 /dev/urandom > $mnt/more/z; sync; cp --sparse=always ow.img ow.cut; down
        all_own "$what, unmounted" ow.img
        all_own "$what, copied while mounted" ow.cut
    done
    new ow.img 400M; up ow.img noinline_data; churn $mnt; sync; cp --sparse=always ow.img ow.cut; down
    all_own "cleaned by Linux, unmounted" ow.img
    all_own "cleaned by Linux, copied while mounted" ow.cut
    new ow.img 400M; up ow.img mode=fragment:block; churn $mnt; down
    all_own "written all over (SSR)" ow.img
    new ow.img 700M; up ow.img atgc; busy $mnt; churn $mnt; down
    all_own "atgc" ow.img
    # what our writer left: grown with cleaning, cut, made and removed
    new ow.img 300M; up ow.img noinline_data
    python3 -I -c "
import os
os.mkdir('$mnt/d')
open('$mnt/img', 'wb').write(b'x' * 8192)
n = 0
while True:
    for i in range(32):
        open('$mnt/d/f%d' % n, 'wb').write(os.urandom(96 * 1024)); n += 1
    os.sync()
    v = os.statvfs('$mnt')
    if v.f_bavail * v.f_bsize < 12 << 20: break
for i in range(0, n, 2): os.unlink('$mnt/d/f%d' % i)"
    down
    printf 'open\ngrow /img %d\ncreate /new\ngrow /new 9000000\nshrink /new 5000000\ncreate /gone\nrm /gone\n' $((48 << 20)) | run ow.img
    check "own: the writer changes the volume" sh -c "! grep -v -e ': 0$' -e '^writes' run.log"
    all_own "after our writer" ow.img

    # one spoiled entry: refused to be written, readable as before, and nothing is written
    new ow.img 600M; up ow.img noinline_data
    head -c 8000000 /dev/urandom > $mnt/t; head -c 100000 /dev/urandom > $mnt/u; sync
    head -c 9000000 /dev/urandom > $mnt/filler; sync; head -c 100000 /dev/urandom > $mnt/late; sync
    # a folder with blocks of its own on the way to a file, and one of Android's size
    mkdir $mnt/dir $mnt/many; head -c 100000 /dev/urandom > $mnt/dir/in; head -c 100000 /dev/urandom > $mnt/many/one
    python3 -I -c "
for i in range(30000): open('$mnt/dir/name-%d' % i if i < 400 else '$mnt/many/a-file-with-a-name-%d.jpg' % i, 'wb').close()"
    sync
    local t=$(stat -c %i $mnt/t) u=$(stat -c %i $mnt/u) late=$(stat -c %i $mnt/late) dir=$(stat -c %i $mnt/dir)
    keyed t.blocks $mnt/t; keyed late.blocks $mnt/late
    down
    printf 'ropen /u\nfopen /dir/in\nfopen /many/one\n' | run ow.img
    check "own: files in folders are opened" test $(grep -c '^fopen .*: 0$' run.log) = 2
    local from=$(date +%s%N)
    printf 'ropen /u\nfopen /many/one\n' | run ow.img
    echo "     a file in a folder of 29600 names is opened to write in $((($(date +%s%N) - from) / 1000000)) ms (the program's start included)"
    local block=$($help first ow.img $dir) what
    for what in nid checksum; do
        cp ow.img q; $help spoil q $what $dir $block $u; local want=$(md5sum < q)
        printf 'ropen /u\nfopen /dir/in\n' | run q
        check "own, spoiled $what of a folder: a file in it is not opened to write" grep -q "^fopen /dir/in: -4$" run.log
        check "own, spoiled $what of a folder: nothing is written" test "$(md5sum < q)" = "$want"
        echo "ropen /dir/in" | run q
        check "own, spoiled $what of a folder: read as before" grep -q "^ropen /dir/in: 0$" run.log
        printf 'ropen /u\nfopen /t\n' | run q
        check "own, spoiled $what of a folder: a file elsewhere is opened" grep -q "^fopen /t: 0$" run.log
    done
    local spoil
    for spoil in "slot t" "nid t" "version t" "checksum t" "offset t" "slot late" "nid late"; do
        set -- $spoil
        local ino=$t; [ $2 = late ] && ino=$late
        cp ow.img q; $help spoil q $1 $ino $(head -1 $2.blocks) $u; local want=$(md5sum < q)
        printf 'ropen /u\nfopen /%s\n' $2 | run q
        check "own, spoiled $1 ($2): not opened to write" grep -q "^fopen /$2: -4$" run.log
        echo "fopen /$2" | run q
        check "own, spoiled $1 ($2): nor as the first" grep -q "^fopen /$2: -\(4\|9\)$" run.log
        check "own, spoiled $1 ($2): nothing is written" test "$(md5sum < q)" = "$want"
        echo "ropen /$2" | run q
        check "own, spoiled $1 ($2): read as before" grep -q "^ropen /$2: 0$" run.log
    done
    # the current segments again, their summaries now one block each, as our writer leaves them (the others were packed)
    cp ow.img normal.img; printf 'open\ncreate /x\n' | run normal.img
    check "own: the two forms of summaries" sh -c "[ \$((\$($help cpflags ow.img) & 4)) = 4 ] && [ \$((\$($help cpflags normal.img) & 4)) = 0 ]"
    for spoil in slot nid version; do
        cp normal.img q; $help spoil q $spoil $late $(head -1 late.blocks) $u; local want=$(md5sum < q)
        printf 'ropen /u\nfopen /late\n' | run q
        check "own, spoiled $spoil (late, unpacked): not opened to write" grep -q "^fopen /late: -4$" run.log
        check "own, spoiled $spoil (late, unpacked): nothing is written" test "$(md5sum < q)" = "$want"
    done
    cp ow.img q; printf 'ropen /u\nfopen /t\nfopen /late\n' | run q -r $($help ssa q)
    check "own: sound, both are opened" test $(grep -c '^fopen .*: 0$' run.log) = 2
    # the file of 8 MB is in 4 or 5 segments: each summary is read once
    printf 'ropen /u\nfopen /t\n' | run q -r $($help ssa q)
    echo "     summary blocks read for $(wc -l < t.blocks) blocks: $(grep counted run.log)"
    check "own: a summary block is read once" test $(sed -n 's/^counted //p' run.log) -le 8
}

# ---- names in a folder that ignores case, spelled another way ----
# The same name for the writer and for the light reader: an image made in such a folder is found again under it.
spelled() {
    local many
    for many in 0 300; do
        # many: the folder has its names in its inode, or in blocks of its own
        new cf.img 600M; up cf.img
        mkdir $mnt/d; chattr +F $mnt/d; mkdir "$mnt/d/Été"
        python3 -I -c "
for i in range($many): open('$mnt/d/name-%d' % i, 'wb').close()"
        down
        python3 -I - > commands <<'P'
composed, apart = '\u00e9t\u00e9', 'E\u0301TE\u0301'    # été as one letter each, and as letters with their accents
print('fcreate /d/%s/a.raw 4194304' % composed)
print('fopen /d/%s/A.RAW' % composed.upper())
print('fopen /d/%s/a.raw' % apart)
print('fgrow /d/%s/a.Raw 8388608' % apart)
print('fcreate /d/%s/b.raw 1048576' % apart)
print('frm /d/%s/B.raw' % composed)
P
        run cf.img < commands
        check "spelled $many: made, opened, grown and removed" sh -c "! grep -v -e ': 0$' -e '^writes' run.log"
        check "spelled $many: fsck" fsck cf.img
        look cf.img
        check "spelled $many: what stays is the one image" test "$(ls -A "$mnt/d/Été")" = a.raw
        check "spelled $many: as long as it grew" test "$(stat -c %s "$mnt/d/Été/a.raw")" = 8388608
        down
    done
}

# ---- room in segments that are partly used ----
# Android's userdata after some use: every segment has blocks of files that cannot be moved, as their contents have a key.
# There are free blocks, and no free segments to speak of.
fragmented() { # IMAGE: fills it, then removes one file in three
    up $1 noinline_data,background_gc=off
    python3 -I - "$here" $mnt <<'P' || exit 1
import errno, os, sys
sys.path.insert(0, sys.argv[1])
from f2fs_help import encrypt_folder
mnt = sys.argv[2]
open(mnt + '/img', 'wb').write(b'x' * 8192)
open(mnt + '/plain', 'wb').write(os.urandom(100000))
encrypt_folder(mnt, mnt + '/enc')
n = 0
try:
    while True:
        with open('%s/enc/f%d' % (mnt, n), 'wb') as f:
            f.write(os.urandom(64 * 1024))
        n += 1
        if n % 64 == 0:
            os.sync()
except OSError as e:
    assert e.errno == errno.ENOSPC, e
os.sync()
for i in range(0, n, 3):
    os.unlink('%s/enc/f%d' % (mnt, i))
os.sync()
P
    (cd $mnt && sha256sum plain enc/*) > fr.sums
    df -k --output=size,used,avail $mnt | sed 's/^/     /'
    down
}

full() {
    new fl.img 300M; fragmented fl.img
    echo "     $($help counts fl.img)"
    cp fl.img q; printf 'open\ngrow /img %d\n' $((64 << 20)) | run q; sed -n 2p run.log
    echo "     after: $($help counts q), $(writes) writes"
    check "full: the image grows into partly used segments" grep -q "^grow /img: 0$" run.log
    check "full: fsck" fsck q
    up q; $help key $mnt
    check "full: it has its length" test "$(stat -c %s $mnt/img)" = $((64 << 20))
    check "full: the other files are as they were" sh -c "cd $mnt && sha256sum --quiet -c ../fr.sums"
    check "full: Linux goes on using the volume" sh -c "head -c 3000000 /dev/urandom > $mnt/more && sync && rm $mnt/enc/f1 && sync && [ \$(stat -c %s $mnt/more) = 3000000 ]"
    down
    check "full: fsck after Linux" fsck q

    # until the blocks are used up
    cp fl.img q; printf 'open\ngrow /img %d\n' $((64 << 20)) | run q; cp q grown
    local size=$((64 << 20)) used=
    while true; do
        cp q before
        printf 'open\ngrow /img %d\n' $((size + (1 << 20))) | run q
        grep -q "^grow /img: 0$" run.log || break
        size=$((size + (1 << 20)))
    done
    echo "     grown to $((size >> 20)) MiB, then: $(sed -n 2p run.log); $($help counts before)"
    check "full: it stops with no room" grep -q "^grow /img: -10$" run.log
    check "full: and only when there is next to none" sh -c "$help counts before | awk '{exit !(\$6 - \$4 < 2048)}'"
    check "full: fsck when full" fsck q
    printf 'ropen /plain\nfopen /img\n' | run q
    check "full: the light reader proves the blocks of the image and opens it to write" grep -q "^fopen /img: 0$" run.log

    # the power goes after each write of a growth into the gaps
    cp grown q; printf 'open\ngrow /img %d\n' $((68 << 20)) | run q
    local all=$(writes) n bad=
    echo "     $((64 >> 0)) to 68 MiB: $all writes, $($help counts q)"
    for n in $(seq 0 $((all - 1))); do
        cp grown q
        printf 'open\nfail %d\ngrow /img %d\n' $n $((68 << 20)) | run q
        if ! fsck q > /dev/null; then bad="$bad $n:fsck"; continue; fi
        $help keeps q grown || bad="$bad $n:reserve"
        up q; $help key $mnt
        (cd $mnt && sha256sum --quiet -c ../fr.sums > /dev/null 2>&1) || bad="$bad $n:files"
        [ "$(stat -c %s $mnt/img)" -ge $((64 << 20)) ] || bad="$bad $n:length"
        down
    done
    check "full: the power cut after any of $all writes leaves all files, and the image at least as it was${bad:+ (not after:$bad)}" test -z "$bad"

    # the nodes, too: with the free segments kept for them used up, they go on in the gaps of node segments
    cp grown q
    { echo open; for n in $(seq 1 2500); do echo "create /new-$n"; done; } | run q
    echo "     2500 files: $(grep -c '^create .*: 0$' run.log) made; $($help counts q)"
    # new nodes go into gaps of node segments, and when there is none left, there is no space: cleanly
    check "full: files are made until there is no space" sh -c "grep -q '^create .*: 0$' run.log && ! grep '^create ' run.log | grep -v -e ': 0$' -e ': -10$'"
    check "full: the free segments of Linux are left" $help keeps q grown
    check "full: the node log fills gaps" sh -c "$help counts q | awk '{print \$NF}' | grep -q '^...1'"
    check "full: fsck after that" fsck q
    up q; $help key $mnt
    check "full: the new files are there" test $(ls $mnt | grep -c '^new-') = $(grep -c '^create .*: 0$' run.log)
    check "full: the old ones too, as they were" sh -c "cd $mnt && sha256sum --quiet -c ../fr.sums"
    down

    # Linux on the volume with logs in gaps: what it syncs is recovered after a power cut, by it and by the writer
    cp grown q; up q fsync_mode=nobarrier; $help key $mnt
    sys cp_interval 100000
    head -c 200000 /dev/urandom > $mnt/synced; python3 -I -c "
import os
f = os.open('$mnt/synced', os.O_RDONLY); os.fsync(f)"
    (cd $mnt && sha256sum synced) > synced.sum
    cp --sparse=always q cut; down
    cp cut q; up q; check "full: Linux recovers a synced file there" sh -c "cd $mnt && sha256sum --quiet -c ../synced.sum"; down
    check "full: fsck after that recovery" fsck q
    cp cut q; printf 'open\n' | run q
    check "full: the writer recovers it" grep -q "^open : 0$" run.log
    check "full: fsck after the writer" fsck q
    up q ro; $help key $mnt
    check "full: with its contents" sh -c "cd $mnt && sha256sum --quiet -c ../synced.sum && sha256sum --quiet -c ../fr.sums"
    down
}

# ---- what is left of a full and fragmented volume after the writer: Linux mounts, writes, checkpoints, cleans, unmounts ----
# Run it in f2fs_guest.sh: a volume that Linux cannot go on with stops the kernel.
worn() {
    # SECS: sections of that many segments
    if [ ${SECS:-1} = 1 ]; then new wo.img 300M; else new wo.img ${BYTES:-600M} -s $SECS -O extra_attr,encrypt; fi
    fragmented wo.img
    cp wo.img q; printf 'open\ngrow /img %d\n' $((64 << 20)) | run q; sed -n 2p run.log
    local size=$((64 << 20))
    [ ${GROW:-1} = 1 ] || cp wo.img q      # GROW=0: no growth, so that files are made while there are many free blocks
    while [ ${GROW:-1} = 1 ] && grep -q "^grow /img: 0$" run.log; do
        size=$((size + (1 << 20)))
        printf 'open\ngrow /img %d\n' $size | run q
    done
    { echo open; for n in $(seq 1 ${WORN:-3000}); do echo "create /new-$n"; done; } | run q
    echo "     after the writer: $($help counts q); $(grep -c '^create .*: 0$' run.log) files made"
    check "worn: fsck after the writer" fsck q
    echo "     summaries of another type before the writer: $($help types wo.img); after it: $($help types q)"
    check "worn: every summary is of the type of its segment" sh -c "$help types q | grep -q '^0 wrong'"
    check "worn: the free segments of Linux are left" $help keeps q wo.img
    # and what is removed can still be removed
    local made=$(grep -c '^create .*: 0$' run.log)
    cp q left; { echo open; for n in $(seq 1 $((made < 50 ? made : 50))); do echo "rm /new-$n"; done; } | run q
    echo "     removals: $(grep '^rm ' run.log | awk '{print $NF}' | sort | uniq -c | tr '\n' ' ')"
    check "worn: the writer can remove files there" test $(grep -c '^rm .*: 0$' run.log) = $(grep -c '^rm ' run.log)
    check "worn: fsck after the removals" fsck q
    check "worn: the removals leave them, too" $help keeps q left
    cp left q; cp q worn
    [ ${NOWRITER:-0} = 0 ] || cp wo.img worn       # the control: what Linux does with the volume as it left it
    cp worn q
    # first of all, before Linux has cleaned anything: the power goes after an fsync, and the next mount recovers it
    up q fsync_mode=strict,background_gc=off; $help key $mnt
    python3 -I - $mnt <<'P'
import errno, os, sys
mnt = sys.argv[1]
names = sorted(os.listdir(mnt + '/enc'))
for n in names[:8]:
    os.unlink(mnt + '/enc/' + n)
os.sync()
f = os.open(mnt + '/synced', os.O_WRONLY | os.O_CREAT)
os.write(f, b's' * (256 << 10))
os.fsync(f)
P
    check "worn: Linux writes and syncs a file" test $? = 0
    cp --sparse=always q cut; down
    cp cut q; echo "     recovery mount; before it: $($help counts q)"; up q; $help key $mnt
    check "worn: Linux recovers it" test "$(stat -c %s $mnt/synced 2>/dev/null)" = $((256 << 10))
    down
    check "worn: fsck after the recovery" fsck q
    # and with nothing done before the fsync that would make Linux clean: one block of a file that is there
    cp worn q; up q fsync_mode=strict,background_gc=off; $help key $mnt
    python3 -I - $mnt <<'P'
import os, sys
f = os.open(sys.argv[1] + '/plain', os.O_WRONLY)
os.pwrite(f, b't' * 4096, 0)
os.fsync(f)
P
    check "worn: Linux syncs one block" test $? = 0
    cp --sparse=always q cut; down
    cp cut q; echo "     recovery mount; before it: $($help counts q)"; up q; $help key $mnt
    check "worn: Linux recovers that block" test "$(head -c 4 $mnt/plain)" = tttt
    down
    check "worn: fsck after that recovery" fsck q
    cp worn q
    local turn
    for turn in 1 2 3; do
        echo "     Linux, turn $turn: mount"; up q; $help key $mnt
        echo "     Linux, turn $turn: read, remove, write, sync, clean"
        python3 -I - $mnt $turn <<'P'
import errno, fcntl, os, struct, sys
mnt, turn = sys.argv[1], int(sys.argv[2])
def attempt(what, f):
    done = 0
    try:
        while done < 20000:
            f(done)
            done += 1
    except OSError as e:
        if e.errno not in (errno.ENOSPC, errno.EDQUOT):
            raise
    print('     %s: %d, then full' % (what, done), flush=True)
def small(i):
    with open('%s/s%d-%d' % (mnt, turn, i), 'wb') as f:
        f.write(os.urandom(4096))
        if i % 50 == 0:
            os.fsync(f.fileno())
attempt('small files', small)
os.sync()
names = sorted(n for n in os.listdir(mnt + '/enc'))
for n in names[::4]:
    os.unlink(mnt + '/enc/' + n)
for n in sorted(os.listdir(mnt))[::3]:
    if n.startswith(('new-', 's')):
        os.unlink(mnt + '/' + n)
os.sync()
for i in range(50):
    attempt('overwrites', lambda k, f=os.open(mnt + '/plain', os.O_RDWR | os.O_CREAT): os.pwrite(f, os.urandom(4096), (k % 64) * 4096) if k < 64 else (_ for _ in ()).throw(OSError(errno.ENOSPC, '')))
    os.sync()
    if i == 0:
        break
fd = os.open(mnt, os.O_RDONLY)
cleaned = 0
for i in range(64):
    try:
        fcntl.ioctl(fd, 0x4004f506, struct.pack('I', 1))        # F2FS_IOC_GARBAGE_COLLECT, and wait
        cleaned += 1
    except OSError as e:
        print('     garbage collection: %s after %d' % (os.strerror(e.errno), cleaned), flush=True)
        break
os.sync()
big = os.open('%s/big%d' % (mnt, turn), os.O_WRONLY | os.O_CREAT)
attempt('a large file, 1 MiB steps', lambda k: os.write(big, os.urandom(1 << 20)))
os.fsync(big)
os.sync()
P
        check "worn, turn $turn: Linux does all that" test $? = 0
        echo "     Linux, turn $turn: unmount"; down
        check "worn, turn $turn: fsck" fsck q
        echo "     summaries of another type after turn $turn: $($help types q)"
    done
    echo "     in the end: $($help counts q)"
    check "worn: the kernel had nothing to say" sh -c "! dmesg | grep -i -e 'f2fs.*stopped' -e 'f2fs.*inconsistent' -e 'need fsck' -e 'WARNING:' -e 'cp_error'"
}

# The same with many files and no growth: nodes can fill gaps of node segments only, and take free ones when there is none.
nodes() { GROW=0 WORN=20000 worn; }
# And with large sections, where only a section that is free as a whole is of use to Linux.
sections() { SECS=4 GROW=0 WORN=20000 worn; SECS=4 worn; }

# ---- what the cleaner costs on a full and fragmented volume: a figure, not a check ----
cost() {
    new co.img 300M; fragmented co.img
    cp co.img q
    local what from
    for what in "grow /img $((64 << 20))" creates removals; do
        { echo open
          case $what in
          creates) for n in $(seq 1 ${COST:-600}); do echo "create /new-$n"; done;;
          removals) for n in $(seq 1 ${COST:-600}); do echo "rm /new-$n"; done;;
          *) echo "$what";;
          esac; } > cost.cmd
        from=$(date +%s%N)
        WVD_TEST_TRACE=1 ./f2fs_t q < cost.cmd > run.log 2>&1
        echo "     ${what%% *}: $(grep -c ': 0$' run.log) done, $(grep -c ': -10$' run.log) no space, $((($(date +%s%N) - from) / 1000000)) ms in all"
        grep '^clean:' run.log | awk '{n++; split($0, f, ", "); us = f[3] + 0; sum += us; if (us > max) max = us}
            END {printf "     cleaner: %d calls, %d ms, longest %d ms\n", n, sum / 1000, max / 1000}'
        grep '^clean:' run.log | sed 's/.*ended: //' | sort | uniq -c | sed 's/^/     ended:/'
    done
    check "cost: fsck" fsck q
}

# ---- a volume that is handed over with fewer free segments than Linux's: what is made there can be removed ----
below() {
    new be.img 300M; fragmented be.img
    cp be.img q; { echo open; for n in $(seq 1 3000); do echo "create /old-$n"; done; } | WVD_TEST_RESERVE=5 ./f2fs_t q > run.log 2>&1
    cp q low
    echo "     handed over: $($help counts low)"
    { echo open; for n in $(seq 1 3000); do echo "create /new-$n"; done; } | run q
    local made=$(grep -c '^create .*: 0$' run.log)
    cp q full
    { echo open; for n in $(seq 1 $made); do echo "rm /new-$n"; done; } | run q
    echo "     made $made; removals: $(grep '^rm ' run.log | awk '{print $NF}' | sort | uniq -c | tr '\n' ' ')"
    check "below: what was made can all be removed" test $(grep -c '^rm .*: 0$' run.log) = $made
    check "below: fsck" fsck q
    check "below: no worse than before" $help keeps q low
}

# ---- a volume without a free segment, as older versions of the writer could leave it ----
# The writer brings it back: it writes into gaps only, and the cleaner frees segments. Run it in f2fs_guest.sh.
zero() {
    new ze.img 300M; fragmented ze.img
    cp ze.img q
    { echo open; for n in $(seq 1 20000); do echo "create /new-$n"; done; } | WVD_TEST_RESERVE=0 ./f2fs_t q > run.log 2>&1
    local made=$(grep -c '^create .*: 0$' run.log)
    echo "     left by the older writer: $($help counts q); $made files"
    check "zero: no free segment is left" sh -c "$help counts q | awk '{exit !(\$1 == 0)}'"
    cp q zero.img
    { echo open; for n in $(seq 1 $((made / 2))); do echo "rm /new-$((2 * n))"; done; echo "grow /img $((12 << 20))"
      for n in $(seq 1 200); do echo "create /again-$n"; done; } | run q
    echo "     after the writer: $($help counts q); removed $(grep -c '^rm .*: 0$' run.log), $(sed -n '/^grow/p' run.log), made $(grep -c '^create .*: 0$' run.log)"
    # without a gap for its nodes the writer can do nothing that writes one; what it does not do, it has to leave whole
    check "zero: each request is done, or there is no space" sh -c "! grep -E '^(rm|create|grow) ' run.log | grep -v -e ': 0$' -e ': -10$' | grep -q ."
    check "zero: fsck" fsck q
    check "zero: no worse than before" $help keeps q zero.img
    # ZERO_LINUX=1: Linux on it. This has stopped in get_new_segment() (BUG) and nothing that the writer does can prevent it,
    # so it is not part of the usual run.
    if [ ${ZERO_LINUX:-0} = 1 ]; then
        up q; $help key $mnt
        check "zero: Linux writes there" sh -c "head -c 3000000 /dev/urandom > $mnt/more && sync && cd $mnt && sha256sum --quiet -c ../fr.sums"
        down
        check "zero: fsck after Linux" fsck q
    fi
    # the power goes after each write of what can be done there
    local n bad= all=0
    cp zero.img q; printf 'open\ngrow /img %d\n' $((12 << 20)) | run q; all=$(writes)
    check "zero: there is a growth to cut" test ${all:-0} -gt 0
    for n in $(seq 0 $((all - 1))); do
        cp zero.img q
        printf 'open\nfail %d\ngrow /img %d\n' $n $((12 << 20)) | run q
        fsck q > /dev/null || bad="$bad $n:fsck"
        $help keeps q zero.img || bad="$bad $n:reserve"
    done
    check "zero: the power cut on the way, $all writes${bad:+ (not after:$bad)}" test -z "$bad"
}

# ---- a nid or a segment twice in a journal ----
journals() {
    new jo.img 600M; up jo.img
    head -c 100000 /dev/urandom > $mnt/plain; head -c 100000 /dev/urandom > $mnt/img
    down
    printf 'ropen /plain\nfopen /img\n' | run jo.img
    check "journals: a sound volume is opened to write" grep -q "^fopen /img: 0$" run.log
    local what want
    for what in nat sit; do
        cp jo.img q; $help twice q $what; want=$(md5sum < q)
        echo open | run q
        check "journals, $what twice: the writer refuses it as damaged" grep -q "^open : -4$" run.log
        printf 'ropen /plain\nfopen /img\n' | run q
        check "journals, $what twice: the light reader does not open it to write" sh -c "grep -q '^fopen /img: -' run.log"
        check "journals, $what twice: nothing is written" test "$(md5sum < q)" = "$want"
    done
}

# ---- a large file is freed in steps, and it is an orphan until the last one ----
steps() {
    new st.img 600M
    printf 'open\ncreate /big\ngrow /big %d\n' $((40 << 20)) | run st.img
    used() { $help counts "$1" | awk '{print $4}'; }
    cp st.img q; printf 'open\nrm /big\n' | run q
    local all=$(writes) empty=$(used q) whole=$(used st.img) n now between=0 bad=
    check "steps: the file is removed" grep -q "^rm /big: 0$" run.log
    check "steps: fsck after it" fsck q
    for n in $(seq 0 $((all - 1))); do
        cp st.img q
        printf 'open\nfail %d\nrm /big\n' $n | run q
        if ! fsck q > /dev/null; then bad="$bad $n:fsck"; continue; fi
        $help keeps q st.img || bad="$bad $n:reserve"
        now=$(used q); [ $now -lt $((whole - 2048)) ] && [ $now -gt $((empty + 2048)) ] && between=$((between + 1))
        printf 'open\n' | run q
        fsck q > /dev/null || bad="$bad $n:fsck-after-open"
        now=$(used q); [ $now = $empty ] || [ $now = $whole ] || bad="$bad $n:left-$now"
    done
    echo "     $all writes, blocks $whole whole and $empty empty, $between cuts in between"
    check "steps: a cut in the middle leaves a part freed" test $between -gt 0
    check "steps: the next open goes on, after any of $all writes${bad:+ (not after:$bad)}" test -z "$bad"

    # the power goes right after the name is gone: the opening that goes on with it is cut in steps, too
    for n in $(seq 1 $((all - 1))); do
        cp st.img q; printf 'open\nfail %d\nrm /big\n' $n | run q
        cp q r; up r; local there=0; [ -e $mnt/big ] && there=1; down
        [ $there = 0 ] && break
    done
    cp q gone; printf 'open\n' | run q; all=$(writes); between=0; bad=
    check "steps: the name is gone and the blocks are not: the next open frees them" test $(used gone) -gt $((empty + 2048)) -a $(used q) = $empty
    for n in $(seq 0 $((all - 1))); do
        cp gone q; printf 'fail %d\nopen\n' $n | run q
        if ! fsck q > /dev/null; then bad="$bad $n:fsck"; continue; fi
        $help keeps q gone || bad="$bad $n:reserve"
        now=$(used q); [ $now -lt $(($(used gone) - 2048)) ] && [ $now -gt $((empty + 2048)) ] && between=$((between + 1))
        printf 'open\n' | run q
        fsck q > /dev/null && [ $(used q) = $empty ] || bad="$bad $n:second-open"
    done
    echo "     the opening: $all writes, $between cuts in between"
    check "steps: the opening frees it in steps" test $between -gt 0
    check "steps: and goes on after a cut in itself, after any of $all writes${bad:+ (not after:$bad)}" test -z "$bad"
}

# ---- an opening does only some steps of a large orphan, and nothing waits for the rest ----
limit() {
    new li.img 1G
    printf 'open\ncreate /big\ngrow /big %d\ncreate /img\ngrow /img %d\ncreate /other\n' $((200 << 20)) $((8 << 20)) | run li.img
    used() { $help counts "$1" | awk '{print $4}'; }
    cp li.img q; printf 'open\nrm /big\n' | run q
    check "limit: a removal that is asked for goes to its end" test $(used q) -lt 4096
    local all=$(writes) n
    for n in $(seq 1 $((all - 1))); do
        cp li.img q; printf 'open\nfail %d\nrm /big\n' $n | run q
        cp q r; up r; local there=0; [ -e $mnt/big ] && there=1; down
        [ $there = 0 ] && break
    done
    cp q gone
    printf 'open\n' | run q; check "limit: one opening" grep -q "^open : 0$" run.log
    echo "     $(used gone) blocks with the orphan, $(used q) after one opening"
    check "limit: it frees a part, not all" test $(used q) -lt $(($(used gone) - 2048)) -a $(used q) -gt 20000
    check "limit: fsck with the orphan" fsck q
    cp q half
    printf 'ropen /other\nfopen /img\n' | run q
    check "limit: an image is opened to write, the orphan there" grep -q "^fopen /img: 0$" run.log
    cp half q; printf 'open\ncreate /new\ngrow /new %d\nrm /other\n' $((8 << 20)) | run q
    check "limit: files are made, grown and removed with it" sh -c "! grep -v -e ': 0$' -e '^writes' run.log"
    check "limit: fsck after that" fsck q
    cp half q; local opens=1
    while [ $(used q) -gt 8192 ] && [ $opens -lt 20 ]; do printf 'open\n' | run q; opens=$((opens + 1)); done
    echo "     gone after $opens openings"
    check "limit: after enough openings the orphan is gone" test $(used q) -le 8192 -a $opens -gt 1
    check "limit: fsck when it is gone" fsck q
    # one that cannot go (a node of it cannot be read) stands in nobody's way, and goes when it can
    cp li.img q; up q; local big=$(stat -c %i $mnt/big); down
    local at=$($help nid half $big 2)
    cp half q; printf 'open\nrm /other\n' | run q -f $((at * 4096)):4096
    check "limit: with an orphan that cannot go, the volume is opened and another file removed" sh -c "grep -q '^open : 0$' run.log && grep -q '^rm /other: 0$' run.log"
    check "limit: and the log says why it stays" grep -q "cannot free unlinked inode" run.log
    check "limit: it is still there" test $(used q) -gt 20000
    check "limit: fsck with it" fsck q
    cp q stuck; for n in 1 2 3 4 5; do printf 'open\n' | run q; done
    check "limit: and it goes when it can be read" test $(used q) -le 8192
    cp half q; up q; down
    check "limit: Linux takes what is left at its mount" test $(used q) -le 8192
    check "limit: fsck after Linux" fsck q
    cp half q; printf 'open\ncreate /new\ngrow /new %d\n' $((820 << 20)) | run q; sed -n 3p run.log
    check "limit: a growth that lacks the room of the orphan goes on with it" grep -q "^grow /new: 0$" run.log
    check "limit: fsck after it" fsck q
}

# ---- orphans of Linux whose trees are not full ones, freed by nodes ----
trim() {
    new tr.img 900M; up tr.img noinline_data
    rm -f ready; mkfifo ready
    python3 -I - "$here" $mnt <<'P' &
import ctypes, os, signal, sys
sys.path.insert(0, sys.argv[1])
from f2fs_help import encrypt_folder
mnt = sys.argv[2]
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
encrypt_folder(mnt, mnt + '/enc')
def file(name):
    return os.open(mnt + '/' + name, os.O_RDWR | os.O_CREAT)
far = file('far')                                   # pieces in the inode, a direct, an indirect and the double indirect part
for at in (0, 5 << 20, 1 << 30, 3 << 30, 9 << 30, 9 << 30 | 64 << 20):
    os.pwrite(far, os.urandom(1 << 20), at)
holes = file('holes')                               # nodes that only name holes
for i in range(40):
    os.pwrite(holes, os.urandom(4096), i * (4 << 20) + (8 << 20))
assert not libc.fallocate(holes, 3, 4 << 20, 200 << 20)    # punch, the size stays
os.pwrite(holes, b'x', 300 << 20)
full = file('enc/full')
for i in range(48):
    os.write(full, os.urandom(1 << 20))
for fd in (far, holes, full):
    os.fsync(fd)
for name in ('far', 'holes', 'enc/full'):
    os.unlink(mnt + '/' + name)
os.sync()
open(mnt + '/../ready', 'w').close()
signal.pause()
P
    local holder=$!
    timeout 120 cat ready; rm -f ready
    sync; cp --sparse=always tr.img gone; kill $holder; wait $holder 2>/dev/null; down
    used() { $help counts "$1" | awk '{print $4}'; }
    local empty opens=0 all n bad= between=0 now
    cp gone r; up r; down; empty=$(used r)
    check "trim: fsck after Linux took them" fsck r
    cp gone q; printf 'open\n' | run q; all=$(writes)
    check "trim: the writer opens it" grep -q "^open : 0$" run.log
    cp q half
    while [ $(used q) -gt $empty ] && [ $opens -lt 40 ]; do printf 'open\n' | run q; opens=$((opens + 1)); done
    echo "     $(used gone) blocks with three orphans, $(used half) after one opening of $all writes, $empty without; $opens more openings"
    check "trim: it frees all of them, as many blocks as Linux" test $(used q) = $empty
    check "trim: fsck when they are gone" fsck q
    for n in $(seq 0 $((all - 1))); do
        cp gone q; printf 'fail %d\nopen\n' $n | run q
        if ! fsck q > /dev/null; then bad="$bad $n:fsck"; continue; fi
        now=$(used q); [ $now -lt $(($(used gone) - 512)) ] && [ $now -gt $((empty + 512)) ] && between=$((between + 1))
        $help keeps q gone || bad="$bad $n:reserve"
        cp q r; up r; down
        fsck r > /dev/null && [ $(used r) = $empty ] || bad="$bad $n:linux($(used r))"
        for now in 1 2 3 4 5 6 7 8 9 10 11 12; do [ $(used q) = $empty ] && break; printf 'open\n' | run q; done
        fsck q > /dev/null && [ $(used q) = $empty ] || bad="$bad $n:writer($(used q))"
    done
    echo "     $between of the $all cuts left a part"
    check "trim: a cut leaves a part, sometimes" test $between -gt 0
    check "trim: after any of $all writes Linux takes the rest, and so does the writer${bad:+ (not after:$bad)}" test -z "$bad"
}

# ---- orphans with so many direct nodes, around the step; below the reserve; with a flush that fails ----
edge_orphan() { # dense|sparse N: the image "gone" with one orphan of N direct nodes
    new ed.img $((${2} * 4 + 900))M; up ed.img
    rm -f ready; mkfifo ready
    python3 -I - $mnt $1 $2 <<'P' &
import ctypes, fcntl, os, signal, struct, sys
mnt, kind, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
f = os.open(mnt + '/big', os.O_RDWR | os.O_CREAT)
last = lambda k: 923 + 100 + k * 1018      # a block of the (k+1)th direct node, whatever the inode holds itself
if kind == 'dense':                 # written blocks that end in the middle of the Nth direct node
    left = (last(n - 1) + 1) * 4096
    while left:
        left -= os.write(f, b'x' * min(left, 1 << 22))
else:                               # one block in each node
    for k in range(n):
        os.pwrite(f, b'x' * 4096, last(k) * 4096)
open(mnt + '/../ino', 'w').write(str(os.fstat(f).st_ino))
if os.fstat(f).st_size < 300 << 20:
    os.ftruncate(f, 300 << 20)
os.fsync(f)
os.unlink(mnt + '/big')
os.sync()
open(mnt + '/../ready', 'w').close()
signal.pause()
P
    local holder=$!
    timeout 200 cat ready; rm -f ready
    sync; cp --sparse=always ed.img gone; kill $holder; wait $holder 2>/dev/null; down; rm ed.img
}
edges() {
    used() { $help counts "$1" | awk '{print $4}'; }
    room() { $help counts "$1" | awk '{print $1}'; }
    local kind n empty all m bad opens last now
    for kind in dense sparse; do
        for n in ${NODES:-1 2 3 4 5}; do
            edge_orphan $kind $n
            # first: the state that is to be tested is there
            local ino=$(cat ino); rm ino
            check "edges, $kind, $n nodes: an orphan with that many direct nodes" \
                test "$($help listed gone)" = $ino -a "$($help nodes gone $ino)" = $n
            cp gone r; up r; down; empty=$(used r)
            cp gone q; printf 'open\n' | run q; all=$(writes); bad=
            for m in 2 3 4 5 6 7 8 9; do [ $(used q) = $empty ] && break; printf 'open\n' | run q; done
            check "edges, $kind, $n nodes: freed as far as Linux frees it" test $(used q) = $empty
            check "edges, $kind, $n nodes: fsck" fsck q
            for m in $(seq 0 $((all / ${EVERY:-1})))  ; do
                m=$((m * ${EVERY:-1})); [ $m -lt $all ] || break
                cp gone q; printf 'fail %d\nopen\n' $m | run q
                if ! fsck q > /dev/null; then bad="$bad $m:fsck"; continue; fi
                cp q r; up r; down
                fsck r > /dev/null && [ $(used r) = $empty ] || bad="$bad $m:linux($(used r))"
                for now in 1 2 3 4 5 6 7 8 9; do [ $(used q) = $empty ] && break; printf 'open\n' | run q; done
                fsck q > /dev/null && [ $(used q) = $empty ] || bad="$bad $m:writer($(used q))"
            done
            check "edges, $kind, $n nodes: cut in its $all writes, Linux and the writer go on${bad:+ (not after:$bad)}" test -z "$bad"
        done
    done
    # below the reserve: every step leaves no fewer free segments than there were
    edge_orphan dense ${BELOW:-9}
    rm ino
    # what Linux makes of the same image is what "removed" means
    cp gone r; up r; down
    local base=$(used r) left
    gone_as_linux() { left=$($help listed $1) && [ -z "$left" ] && [ $(used $1) = $base ]; } # IMAGE
    check "edges: there is an orphan to free" test -n "$($help listed gone)" -a $(used gone) -gt $base
    check "edges: Linux frees it" gone_as_linux r
    cp gone q; last=$(room q); bad=
    for opens in $(seq 1 20); do
        printf 'open\n' | WVD_TEST_RESERVE=1000000 ./f2fs_t q > run.log 2>&1
        now=$(room q); [ $now -ge $last ] || bad="$bad $opens:$last->$now"; last=$now
        gone_as_linux q && break
    done
    echo "     below the reserve: $(room gone) free segments before, $(room q) after, $opens openings, $(used q) blocks left, Linux $base"
    check "edges: below the reserve the steps go on to the end" gone_as_linux q
    check "edges: and never leave fewer free segments${bad:+ (not: $bad)}" test -z "$bad"
    check "edges: fsck there" fsck q
    # the last flush of an opening fails: nothing more is written, and the opening says so
    cp gone q; printf 'open\nflushes\n' | run q; all=$(sed -n 's/^flushes \([0-9][0-9]*\)$/\1/p' run.log)
    check "edges: the flushes of an opening are counted" test "$(echo $all | wc -w)" = 1 -a "${all:-0}" -gt 0
    local whole=$(writes)
    cp gone q; printf 'flushfail %d\nopen\n' $((all - 1)) | run q
    local at=$(sed -n 's/^flush failed after \([0-9]*\) writes$/\1/p' run.log | head -1)
    echo "     with the last of $all flushes failing: $(grep '^open' run.log), after ${at:-no} of $whole writes, $(writes) in all"
    check "edges: it is the last flush that fails, after all the writes" test "${at:-x}" = $whole
    check "edges: nothing is written after it" test "$(writes)" = "${at:-x}"
    check "edges: the opening with the failing flush is refused as not to be written" grep -q "^open : -4$" run.log
    check "edges: fsck after it" fsck q
    cp q r; up r; down
    check "edges: Linux takes it from there" sh -c "fsck.f2fs --dry-run r > fsck.log 2>&1 && ! grep -q '\[Fail' fsck.log"
    check "edges: all of it, as much as of the one that nothing had touched" gone_as_linux r
    for n in 1 2 3 4 5 6 7 8 9; do printf 'open\n' | run q; done
    check "edges: and so does the writer" gone_as_linux q
    check "edges: the kernel had nothing to say" sh -c "! dmesg | grep -i -e 'f2fs.*inconsistent' -e 'need fsck' -e 'f2fs.*stopped' -e 'WARNING:' -e 'i_blocks'"
}

# ---- the smallest volumes, as plain mkfs.f2fs makes them ----
SIZES=${SIZES:-46 48 50 52 56 64}
# A size in MiB, or the path of an image that another mkfs.f2fs made: 1.16 lays small volumes out differently.
small_volume() {
    rm -f sm.img
    if [ -f $1 ]; then cp $1 sm.img; return; fi
    truncate -s ${1}M sm.img && mkfs.f2fs -q sm.img > mkfs.log 2>&1
}
linux_rounds() { # IMAGE ROUNDS: Linux mounts, writes and reads that back, removes, has its cleaner run, unmounts; fsck
    local turn
    for turn in $(seq 1 $2); do
        up $1
        python3 -I - $mnt <<'P' || { down; return 1; }
import errno, fcntl, os, struct, sys
mnt = sys.argv[1]
wrote = {}                          # what has been written as a whole, and synced
def fill():
    for i in range(64):
        path, data = '%s/lx%d' % (mnt, i), os.urandom(4096 * (1 + i % 4))
        try:
            with open(path, 'wb') as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            if os.path.exists(path):
                os.unlink(path)
            return
        wrote[path] = data
fill()
if not wrote:                       # full: something has to go first
    names = [n for n in os.listdir(mnt) if os.path.isfile(mnt + '/' + n)]
    for n in names[:max(8, len(names) // 2)]:
        os.unlink(mnt + '/' + n)
    os.sync()
    fill()
if not wrote:
    sys.exit('nothing could be written')
os.sync()
with open('/proc/sys/vm/drop_caches', 'w') as f:
    f.write('3')
for path, data in wrote.items():
    with open(path, 'rb') as f:
        assert f.read() == data, path + ' reads back as something else'
    os.unlink(path)
os.sync()
fd = os.open(mnt, os.O_RDONLY)
for i in range(8):
    try:
        fcntl.ioctl(fd, 0x4004f506, struct.pack('I', 1))        # the cleaner, and wait for it
    except OSError as e:
        if e.errno not in (errno.ENODATA, errno.EAGAIN):       # nothing that it could take
            raise
        break
os.sync()
P
        down
        fsck $1 || return 1
    done
}
quiet() { ! dmesg | grep -i -e 'f2fs.*stopped' -e 'f2fs.*inconsistent' -e 'need fsck' -e 'WARNING:' -e 'kernel BUG'; }

# What Linux alone does there: how much fits, and whether it survives that.
small_linux() {
    local mib
    for mib in $SIZES; do
        if ! small_volume $mib; then echo "     $mib MiB: mkfs.f2fs refuses"; continue; fi
        echo "     $mib MiB: $($help counts sm.img)"
        up sm.img
        python3 -I - $mnt <<'P'
import errno, os, sys
mnt = sys.argv[1]
def fill(blocks, turn):
    n = 0
    try:
        while n < 20000:
            with open('%s/f%d-%d' % (mnt, turn, n), 'wb') as f:
                f.write(os.urandom(4096 * blocks))
            n += 1
            if n % 64 == 0:
                os.sync()
    except OSError as e:
        if e.errno != errno.ENOSPC:
            print('     Linux: %s' % e)
    try:
        os.sync()
    except OSError as e:
        print('     Linux, sync: %s' % e)
    return n
for blocks in (1, 16):
    for turn in range(3):
        n = fill(blocks, turn)
        if not n:
            sys.exit('     Linux could write nothing')
        left = 0
        for name in os.listdir(mnt):
            try:
                os.unlink(mnt + '/' + name)
            except OSError as e:
                left += 1
        os.sync()
        print('     Linux, files of %d blocks, round %d: %d made, %d could not be removed' % (blocks, turn + 1, n, left))
try:
    with open(mnt + '/over', 'wb') as f:
        for i in range(5000):
            f.seek(0)
            f.write(os.urandom(4096))
            f.flush()
            os.fsync(f.fileno())
    print('     Linux: 5000 writes over one file done')
except OSError as e:
    print('     Linux, writing over one file: %s after %d' % (e, i))
P
        check "small, Linux alone, $mib MiB: every round wrote" test $? = 0
        down
        check "small, Linux alone, $mib MiB: it wrote, and fsck" fsck sm.img
    done
    check "small, Linux alone: the kernel had nothing to say" quiet
}

# The same with the writer, and Linux on what it leaves, also after a power cut.
small() {
    local mib blocks round made gone bad covered=0
    for mib in $SIZES; do
        small_volume $mib || continue
        cp sm.img q
        for blocks in 1 16; do
            for round in 1 2 3; do
                { echo open; for n in $(seq 1 ${FILES:-3000}); do echo "create /f$n"; echo "grow /f$n $((blocks * 4096))"; done; } | run q
                made=$(grep -c '^create .*: 0$' run.log)
                local full=$(grep -c '^grow .*: 0$' run.log)
                local odd=$(grep -E '^(create|grow) ' run.log | grep -v -e ': 0$' -e ': -10$' -e ': -11$' | head -1)
                { echo open; for n in $(seq 1 $made); do echo "rm /f$n"; done; } | run q
                gone=$(grep -c '^rm .*: 0$' run.log)
                echo "     $mib MiB, $blocks blocks, round $round: $made made, $full grown, $gone removed; $($help counts q)${odd:+; $odd}"
                check "small, $mib MiB, $blocks blocks, round $round: a file is made and grown" test $made -gt 0 -a $full -gt 0
                check "small, $mib MiB, $blocks blocks, round $round: nothing fails but for lack of room" test -z "$odd"
                check "small, $mib MiB, $blocks blocks, round $round: all of it can be removed" test $gone = $made
                check "small, $mib MiB, $blocks blocks, round $round: fsck" fsck q
                cp q lin
                check "small, $mib MiB, $blocks blocks, round $round: Linux goes on" linux_rounds lin 1
            done
        done
        # one file written anew again and again
        cp sm.img q
        { echo open; echo "create /over"; for n in $(seq 1 ${OVER:-2500}); do echo "grow /over 65536"; echo "shrink /over 0"; done; } | run q
        echo "     $mib MiB, written anew: $(grep -c '^grow .*: 0$' run.log) grown, $(grep -c '^shrink .*: 0$' run.log) cut; $($help counts q)"
        check "small, $mib MiB: one file is written anew ${OVER:-2500} times" test $(grep -c -E '^(grow|shrink) .*: 0$' run.log) = $((2 * ${OVER:-2500}))
        check "small, $mib MiB: fsck after that" fsck q
        check "small, $mib MiB: Linux goes on after that" linux_rounds q 2
        # full, and the power cut while it is filled and emptied
        { echo open; for n in $(seq 1 ${FILES:-3000}); do echo "create /f$n"; echo "grow /f$n 4096"; done; } > fill.cmd
        cp sm.img q; run q < fill.cmd; made=$(grep -c '^create .*: 0$' run.log); local writes_fill=$(writes)
        cp q full
        { echo open; for n in $(seq 1 $made); do echo "rm /f$n"; done; } > empty.cmd
        run q < empty.cmd; local writes_empty=$(writes)
        bad=
        for part in fill:sm.img:$writes_fill empty:full:$writes_empty; do
            local what=${part%%:*} from=${part#*:} total=${part##*:}
            from=${from%:*}
            [ ${total:-0} -gt 0 ] || { bad="$bad $what:none"; continue; }
            for k in $(seq 1 ${CUTS:-12}); do
                local at=$((total * k / (${CUTS:-12} + 1)))
                cp $from q; { echo open; echo "fail $at"; sed 1d $what.cmd; } | run q
                fsck q > /dev/null || { bad="$bad $what@$at:fsck"; continue; }
                linux_rounds q 1 > /dev/null 2>&1 || bad="$bad $what@$at:linux"
            done
        done
        check "small, $mib MiB: Linux goes on after a power cut${bad:+ (not after:$bad)}" test -z "$bad"
        covered=$((covered + 1))
    done
    echo "     $covered of the sizes $SIZES covered"
    check "small: every size was covered" test $covered = $(echo $SIZES | wc -w)
    check "small: the kernel had nothing to say" quiet
}

# ---- a file that was cut short has nodes without blocks: recovery frees it at once ----
emptied() {
    new em.img 5G
    printf 'open\ncreate /big\ngrow /big %d\nshrink /big %d\n' $((${EMPTY_MIB:-200} << 20)) $((1 << 20)) | run em.img
    check "emptied: the file is made, grown and cut" test $(grep -c -e '^create /big: 0$' -e '^grow /big: 0$' -e '^shrink /big: 0$' run.log) = 3
    used() { $help counts "$1" | awk '{print $4}'; }
    cp --sparse=always em.img q; up q; local ino=$(stat -c %i $mnt/big) size=$(stat -c %s $mnt/big); down
    local nodes=$($help nodes em.img $ino) n there=1
    # the baseline: what is used when the removal is done
    cp --sparse=always em.img q; printf 'open\nrm /big\n' | run q; local empty=$(used q)
    echo "     cut from ${EMPTY_MIB:-200} MiB to $((size >> 20)) MiB: $(used em.img) blocks, $nodes direct nodes left; $empty blocks without the file"
    check "emptied: the cut left nodes without blocks" test $size = $((1 << 20)) -a $nodes -gt 1
    for n in $(seq 1 60); do
        cp --sparse=always em.img q; printf 'open\nfail %d\nrm /big\n' $n | run q
        cp --sparse=always q r; up r; there=0; [ -e $mnt/big ] && there=1; down
        [ $there = 0 ] && break
    done
    check "emptied: before the next open the name is gone and the inode is an orphan with its nodes" \
        test $there = 0 -a "$($help listed q)" = $ino -a "$($help nodes q $ino)" = $nodes -a $(used q) -ge $((empty + nodes))
    printf 'open\n' | run q
    local left; left=$($help listed q) || left=failed
    check "emptied: the next open frees it" test $(used q) = $empty -a -z "$left"
    grep -o 'pages [0-9]*' run.log | awk '{if ($2 > m) m = $2} END {if (m) print "     most page objects in a transaction " m}'
    check "emptied: fsck" fsck q
}

# ---- holes and reserved places of a file get blocks of zeros ----
holes() {
    new ho.img 600M; up ho.img
    python3 -I - $mnt <<'P'
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
f = os.open(sys.argv[1] + '/i', os.O_RDWR | os.O_CREAT)
os.ftruncate(f, 16 << 20)                               # holes, also where the inode's pointers end
os.pwrite(f, os.urandom(65536), 0)
assert not libc.fallocate(f, 0, 1 << 20, 1 << 20)       # reserved
os.pwrite(f, os.urandom(4096), 5 << 20)
os.pwrite(f, os.urandom(100), (12 << 20) + 500)
P
    sync; (cd $mnt && sha256sum i) > ho.sum
    keyed ho.before $mnt/i
    down
    printf 'open\nfill /i 0 %d\n' $((16 << 20)) | run ho.img
    check "holes: filled" grep -q "^fill /i: 0$" run.log
    check "holes: fsck" fsck ho.img
    look ho.img
    check "holes: the contents are the same" sh -c "cd $mnt && sha256sum --quiet -c ../ho.sum"
    keyed ho.after $mnt/i
    check "holes: every block has its place" test $(wc -l < ho.after) = 4096
    check "holes: what was written is where it was" sh -c "for b in \$(head -16 ho.before); do grep -qx \$b ho.after || exit 1; done"
    down
    local want=$(md5sum < ho.img)
    printf 'open\nfill /i 0 %d\n' $((16 << 20)) | run ho.img
    check "holes: nothing to fill, nothing written" sh -c "[ \"$(md5sum < ho.img)\" = \"$want\" ]"
}

# ---- a directory that hands its project on ----
project() {
    new pr.img 600M; up pr.img prjquota
    mkdir $mnt/p $mnt/q; chattr +P -p 42 $mnt/p; down
    printf 'open\ncreate /p/file\nmkdir /p/folder\ncreate /q/file\n' | run pr.img
    check "project: fsck" fsck pr.img
    look pr.img
    check "project: inherited" sh -c "[ \"\$(lsattr -dp $mnt/p/file $mnt/p/folder $mnt/q/file | awk '{print \$1}' | tr '\n' ' ')\" = '42 42 0 ' ]"
    check "project: folders hand it on" sh -c "lsattr -dp $mnt/p/folder | awk '{print \$2}' | grep -q P"
    check "project: files do not have the flag" sh -c "lsattr -dp $mnt/p/file | awk '{print \$2}' | grep -vq P"
    down
}

# ---- a file that has to stay is that file alone ----
pinned() {
    new pn.img 600M; up pn.img
    head -c 3000000 /dev/urandom > $mnt/a; head -c 3000000 /dev/urandom > $mnt/b; head -c 3000000 /dev/urandom > $mnt/c
    local a=$(stat -c %i $mnt/a) b=$(stat -c %i $mnt/b) c=$(stat -c %i $mnt/c); down
    local low=/a other=$c
    [ $b = $((a + 2)) ] && other=$b
    check "pinned: the inodes are two apart" test $other = $((a + 2))
    printf 'open\nshrink %s 100000\n' $low | run pn.img -p $other
    check "pinned: the file two numbers below it can be cut" grep -q "shrink /a: 0$" run.log
}

for c in ${@:-checkpoint orphans buckets cleaner recover state synced waiting readonly_feature own project pinned adopt foreign taken replaced seen sum spelled cased full holes steps journals links worn nodes sections below zero cost limit trim edges emptied}; do
    : > types.log
    $c
    check "$c: no commit left a segment whose summary is of another type" sh -c '! grep -m3 . types.log'
    rm -f *.img *.cut q
done
echo "$passed passed, $failed failed"; [ $failed = 0 ]
