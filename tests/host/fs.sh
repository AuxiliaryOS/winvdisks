#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fs.sh WVDTEST DIR [ROUNDS] [SEED]: make file systems with the usual tools, put files on them, and check what our
# file system layer finds. After writing through it, the tools of the file system must find nothing wrong, and Linux
# must read what was written. Needs root for loop mounts; everything stays in DIR.
test=$(realpath "$1"); mkdir -p "$2/mnt"; cd "$2" || exit 1
rounds=${3:-300}; seed=${4:-1}; passed=0; failed=0; mnt=$PWD/mnt
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
run() {
    local what=$1 text; shift
    if text=$("$@" 2>&1); then passed=$((passed + 1)); [ -z "$VERBOSE" ] || echo "ok   $what: $text"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -8)"; fi
}
[ -f small.raw ] || { head -c 5000000 /dev/urandom > small.raw; head -c 40000123 /dev/urandom > big.raw; }

# Files in a deep directory, a directory with many entries, names of several kinds, and a file in many pieces.
fill() {
    local d="$mnt/Virtual Disks/深い/directory.with.a.long.name" i
    mkdir -p "$d" "$mnt/many" || return 1
    cp small.raw "$mnt/SMALL.RAW"
    for i in $(seq 1500); do : > "$mnt/many/file with a long name number $i"; done
    # Two files growing by turns.
    for i in $(seq 0 38); do
        dd if=big.raw of="$d/windows 11.vhdx" bs=1M skip=$i seek=$i count=1 conv=notrunc status=none
        dd if=/dev/urandom of="$mnt/other" bs=64K seek=$i count=1 conv=notrunc status=none
        [ $((i % 6)) = 0 ] && sync -f "$mnt"
    done
    cp small.raw "$mnt/many/Image in a big directory.img"
}
image="/Virtual Disks/深い/directory.with.a.long.name/windows 11.vhdx"
# NAME CHECK-COMMAND MOUNT-TYPE MKFS...
try() {
    local name=$1 fsck=$2 type=$3 p; shift 3; p=$name.part
    rm -f "$p"; truncate -s 300M "$p"
    "$@" "$p" > mkfs.log 2>&1 || { echo "FAIL $name: mkfs: $(tail -2 mkfs.log)"; failed=$((failed + 1)); return; }
    mount -o loop -t $type "$p" "$mnt" && fill || { echo "FAIL $name: preparation"; failed=$((failed + 1)); ! mountpoint -q "$mnt" || umount "$mnt"; return; }
    [ -z "$EXTRA" ] || eval "$EXTRA"
    umount "$mnt"
    run "$name image" "$test" fs "$p" "$image" big.raw
    run "$name small" "$test" fs "$p" /SMALL.RAW small.raw
    run "$name many" "$test" fs "$p" "/many/Image in a big directory.img" small.raw
    run "$name missing" "$test" fsfail "$p" "/many/no such file" "no such file"
    run "$name directory" "$test" fsfail "$p" "/Virtual Disks" "no such file"
    run "$name oom" "$test" fsoom "$p" "$image"
    run "$name fuzz" "$test" fsfuzz "$p" "$image" "$rounds" "$seed"
    run "$name fuzz many" "$test" fsfuzz "$p" "/many/Image in a big directory.img" "$rounds" "$seed"
    cp big.raw new.raw
    run "$name write" "$test" fswrite "$p" "$image" new.raw "$seed"
    run "$name fsck" sh -c "$fsck $p"
    mount -o loop,ro -t $type "$p" "$mnt"
    run "$name compare" cmp "$mnt$image" new.raw
    run "$name others" cmp "$mnt/SMALL.RAW" small.raw
    umount "$mnt"; rm -f "$p" new.raw
}
try fat32 "fsck.vfat -n" vfat mkfs.vfat -F 32
try fat32big "fsck.vfat -n" vfat mkfs.vfat -F 32 -s 8 -S 4096
try fat16 "fsck.vfat -n" vfat mkfs.vfat -F 16
try ext4 "e2fsck -fn" ext4 mkfs.ext4 -q
try ext4small "e2fsck -fn" ext4 mkfs.ext4 -q -b 1024 -O ^64bit
try ext4android "e2fsck -fn" ext4 mkfs.ext4 -q -O project,quota,verity,metadata_csum -I 512
try ext2 "e2fsck -fn" ext4 mkfs.ext4 -q -b 1024 -O ^extents,^has_journal,^64bit,^flex_bg,^metadata_csum
try ext3 "e2fsck -fn" ext4 mkfs.ext4 -q -b 4096 -O ^extents,^64bit,^metadata_csum
try f2fs "fsck.f2fs --dry-run" f2fs mkfs.f2fs -q -f
try f2fsandroid "fsck.f2fs --dry-run" f2fs mkfs.f2fs -q -f -g android
try f2fsextra "fsck.f2fs --dry-run" f2fs mkfs.f2fs -q -f -O extra_attr,inode_checksum,sb_checksum,flexible_inline_xattr,compression,quota
try ntfs "ntfsfix -n" ntfs3 mkfs.ntfs -q -F -f
try ntfssmall "ntfsfix -n" ntfs3 mkfs.ntfs -q -F -f -c 512
try ntfsbig "ntfsfix -n" ntfs3 mkfs.ntfs -q -F -f -c 65536
# A partition as a power cut leaves it: copied while mounted, with files written, synced and removed since the last sync of
# all. Reading either gives the right data or refuses. Writing refuses, or changes that file only: after Linux has mounted
# and recovered the partition, the file has the new data and the files synced last have theirs.
# All of the copy is of one moment where the file system can do that (btrfs, xfs), as after a power cut. Elsewhere Linux goes on
# writing while it is made, and the copy may be of a state that no power cut leaves: a failure says which it was.
umount_after_copy() {
    how="copied at one moment"
    cp --reflink=always "$1" cut.part 2> /dev/null || { how="COPIED WHILE LINUX WROTE"; cp --sparse=always "$1" cut.part; }
    umount "$mnt"
}
# What a failed check looked at is kept, with how it was made.
keep() { # NAME
    mkdir -p ../kept && cp --reflink=auto cut.part "../kept/$1.part" && cp want.raw "../kept/$1.want" && echo "     kept as $(realpath ../kept)/$1.part, $how"
}
dirty() { # NAME TYPE READ-ERROR WRITE-ERROR FSCK MKFS...
    local name=$1 type=$2 rerr=$3 werr=$4 fsck=$5 p=$1.part i; shift 5
    rm -f "$p"; truncate -s 300M "$p"
    "$@" "$p" > mkfs.log 2>&1 && mount -o loop${OPTIONS:+,$OPTIONS} -t $type "$p" "$mnt" || { echo "FAIL dirty $name: preparation: $(tail -2 mkfs.log)"; failed=$((failed + 1)); return; }
    # Directories whose blocks are free again, and taken by the data of the image: the journal must not bring them back.
    if [ $type = ext4 ]; then
        for i in 1 2 3; do
            mkdir -p "$mnt/gone/$i"/{1..40}; (cd "$mnt/gone/$i" && for k in {1..40}; do : > "$k/some file with a name"; done); sync -f "$mnt"
            [ $i = 2 ] || rm -r "$mnt/gone/$i"; sync -f "$mnt"
        done
        rm -r "$mnt/gone"; sync -f "$mnt"
    fi
    cp small.raw "$mnt/a.img" && sync -f "$mnt" || { echo "FAIL dirty $name: preparation"; failed=$((failed + 1)); umount "$mnt"; return; }
    for i in 1 2 3 4 5 6 7 8; do
        cp small.raw "$mnt/tmp$i"; sync "$mnt/tmp$i"; [ $((i % 2)) = 0 ] || rm "$mnt/tmp$i"
    done
    # With data=journal: the newest data of the image is in the journal only.
    [ -z "$OPTIONS" ] || { dd if=big.raw of="$mnt/a.img" bs=64K count=1 conv=notrunc status=none; sync "$mnt/a.img"; }
    echo more > "$mnt/later"; sync "$mnt/later"; umount_after_copy "$p"
    cp small.raw want.raw
    [ -z "$OPTIONS" ] || dd if=big.raw of=want.raw bs=64K count=1 conv=notrunc status=none
    if [ -z "$rerr" ]; then
        run "dirty $name oom" "$test" fsoom cut.part /a.img
        run "dirty $name fuzz" "$test" fsfuzz cut.part /a.img "$rounds" "$seed"
    fi
    if [ -n "$rerr" ]; then
        # One open: it reads the newest data, all of it, or it refuses for just this reason.
        replay=$(dumpe2fs -h cut.part 2> /dev/null | grep -c needs_recovery)
        if text=$("$test" fs cut.part /a.img want.raw 2>&1); then
            passed=$((passed + 1)); echo "ok   dirty $name read: all of the newest data (journal to replay: $replay, $how)"
        elif grep -qF "$rerr" <<< "$text"; then
            passed=$((passed + 1)); [ -z "$VERBOSE" ] || echo "ok   dirty $name read: refused (journal to replay: $replay, $how)"
        else
            failed=$((failed + 1)); echo "FAIL dirty $name read: $(head -3 <<< "$text") (journal to replay: $replay)"; keep "$name"
        fi
    else run "dirty $name read" "$test" fs cut.part /a.img small.raw; fi
    if [ -n "$werr" ]; then
        cp --sparse=always cut.part before.part
        run "dirty $name write" "$test" fsrofail cut.part /a.img "$werr"
        run "dirty $name nothing written" cmp before.part cut.part
        rm -f before.part
    else
        cp want.raw new.raw
        run "dirty $name write" "$test" fswrite cut.part /a.img new.raw "$seed"
        mount -o loop -t $type cut.part "$mnt"
        run "dirty $name compare" cmp "$mnt/a.img" new.raw
        run "dirty $name changed" sh -c "! cmp -s new.raw want.raw"
        for i in 2 4 6 8; do run "dirty $name other $i" cmp "$mnt/tmp$i" small.raw; done
        run "dirty $name later" grep -qx more "$mnt/later"
        umount "$mnt"; run "dirty $name repair" sh -c "$fsck cut.part; [ \$? -le 1 ]"      # 1: the cut left something to repair
        run "dirty $name fsck" sh -c "$fsck cut.part"
    fi
    rm -f "$p" cut.part new.raw want.raw
}
dirty fat32 vfat "" "" "fsck.vfat -a" mkfs.vfat -F 32
dirty ext4 ext4 "" "" "e2fsck -fy" mkfs.ext4 -q
dirty ext4small ext4 "" "" "e2fsck -fy" mkfs.ext4 -q -b 1024 -O ^64bit
dirty ext4android ext4 "" "" "e2fsck -fy" mkfs.ext4 -q -O project,quota,verity,metadata_csum -I 512
dirty ext4nocsum ext4 "" "" "e2fsck -fy" mkfs.ext4 -q -O ^metadata_csum
dirty ext4orphan ext4 "" "" "e2fsck -fy" mkfs.ext4 -q -O orphan_file
dirty ext3 ext4 "" "" "e2fsck -fy" mkfs.ext4 -q -O ^extents,^64bit,^metadata_csum
# Reading refuses what is in the journal only; a writable open has the writer put it where it belongs first.
OPTIONS=data=journal dirty ext4data ext4 "unsupported image feature" "" "e2fsck -fy" mkfs.ext4 -q
# No journal, and not unmounted: there is nothing to recover from, and nothing is changed before e2fsck was there.
dirty ext2 ext4 "" "not writable" "" mkfs.ext4 -q -O ^has_journal
dirty f2fs f2fs "" "" "fsck.f2fs --dry-run" mkfs.f2fs -q -f -g android
# ntfs3 has the volume marked dirty only until the next sync of all of it, so this copy says that it is clean.
dirty ntfs ntfs3 "" "" "ntfsfix -n" mkfs.ntfs -q -F -f
# One that is marked dirty: ntfsfix does that, for chkdsk to look at it.
rm -f flagged.part; truncate -s 300M flagged.part
mkfs.ntfs -q -F -f flagged.part > mkfs.log 2>&1 && mount -o loop -t ntfs3 flagged.part "$mnt" && cp small.raw "$mnt/a.img" && umount "$mnt" &&
    ntfsfix flagged.part > ntfsfix.log 2>&1 || { echo "FAIL dirty ntfs flag: preparation"; failed=$((failed + 1)); }
cp --sparse=always flagged.part before.part
run "dirty ntfs flag read" "$test" fs flagged.part /a.img small.raw
run "dirty ntfs flag write" "$test" fsrofail flagged.part /a.img "not writable"
run "dirty ntfs flag nothing written" cmp before.part flagged.part
rm -f flagged.part before.part
echo "$passed passed, $failed failed"
[ "$failed" = 0 ] && [ "$passed" -gt 0 ]
