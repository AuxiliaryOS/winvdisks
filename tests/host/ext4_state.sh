#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# ext4_state.sh WVDTEST FSDIR DIR: ext4 volumes that are not as they should be, made so with debugfs. Finding a file in
# place and the writer must judge them alike, and no write may go where the file system keeps its own data. A file that
# Linux was shortening and that still has its name loses what is behind its end. FSDIR: fs/ after mkv.sh. Needs root.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; passed=0; failed=0; out=$(dirname "$test"); jdev=
trap 'mountpoint -q "$mnt" && umount "$mnt"; [ -z "$jdev" ] || losetup -d "$jdev"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -w -I"$fs/shim" -I"$core" -I"$fs" -I"$fs/e4" -o esw \
    "$fs/esw.c" $(ls "$fs"/ov/e4-*.o | grep -v vol_ext4) "$fs/ov/shim-shim.o" || exit 1
head -c 3000000 /dev/urandom > a.raw
run() {
    local what=$1 text; shift
    if text=$("$@" 2>&1); then passed=$((passed + 1)); echo "ok   $what"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -6)"; fi
}
vol() { # MKFS-ARGS...: p.img with a.img
    rm -f p.img; truncate -s 64M p.img; mkfs.ext4 -q -F "$@" p.img || exit 1
    mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
    cp a.raw "$mnt/a.img"; umount "$mnt"
}
dbg() { debugfs -w -R "$1" p.img > dbg.log 2>&1; }
bs() { dumpe2fs -h p.img 2>/dev/null | sed -n 's/^Block size: *//p'; }
block_of() { debugfs -R "blocks /a.img" p.img 2>/dev/null | awk '{print $1}'; }
poke() { # OFFSET: one bit of the byte there
    local b; b=$(od -An -tu1 -j "$1" -N1 p.img); printf "\\$(printf %03o $((b ^ 1)))" | dd of=p.img bs=1 seek="$1" conv=notrunc status=none
}

# Healthy ones are written to as before.
for args in "" "-b 1024" "-I 128" "-I 512 -O project,quota,verity" "-O metadata_csum_seed" \
    "-O ^metadata_csum" "-O ^metadata_csum,^uninit_bg" "-b 1024 -O ^extents,^64bit,^metadata_csum,^has_journal" \
    "-b 1024 -g 1024" "-b 1024 -O ^64bit" "-O ^metadata_csum,uninit_bg" "-b 1024 -g 1024 -O ^metadata_csum,uninit_bg"; do
    vol $args
    cp a.raw new.raw
    run "healthy $args: read" "$test" fs p.img /a.img a.raw
    run "healthy $args: write" "$test" fswrite p.img /a.img new.raw 1
    run "healthy $args: fsck" e2fsck -fn p.img
done

# The writer has no bigalloc: only read.
vol -O bigalloc
run "healthy -O bigalloc: read" "$test" fs p.img /a.img a.raw

vol; dbg "ssv state 3"
run "errors on record: not written" "$test" fsrofail p.img /a.img "not writable"
run "errors on record: still read" "$test" fs p.img /a.img a.raw

vol; dbg "freeb $(block_of) 1"
run "a block of the file is free: still read" "$test" fs p.img /a.img a.raw
run "a block of the file is free: write" "$test" fsrofail p.img /a.img "corrupt image"

vol -O ^metadata_csum
table=$(dumpe2fs p.img 2>/dev/null | sed -n 's/.*Inode table at \([0-9]*\).*/\1/p' | head -1)
dbg "set_inode_field /a.img block[5] $table"
run "an extent in the table of inodes" "$test" fsrofail p.img /a.img "corrupt image"

# The checksums of the descriptor of a group and of its block bitmap, and an extent that reaches into the journal.
for args in "" "-O ^metadata_csum,uninit_bg"; do
    vol $args
    poke $(($(bs) * (1 + ($(bs) == 1024)) + 14))        # free inodes of the first group, which nothing else reads
    run "a descriptor with a wrong checksum $args: still read" "$test" fs p.img /a.img a.raw
done
vol
group=$((($(block_of) - 1) / (8 * $(bs))))              # the one that has the file
bitmap=$(dumpe2fs p.img 2>/dev/null | sed -n 's/.*Block bitmap at \([0-9]*\).*/\1/p' | sed -n $((group + 1))p)
poke $((bitmap * $(bs) + $(bs) - 24))                   # a block far behind what is in use
run "a block bitmap with a wrong checksum: not written" "$test" fsrofail p.img /a.img "corrupt image"
run "a block bitmap with a wrong checksum: still read" "$test" fs p.img /a.img a.raw
vol -O ^metadata_csum
journal=$(debugfs -R "blocks <8>" p.img 2>/dev/null | awk '{print $2}')
dbg "set_inode_field /a.img block[5] $journal"
run "an extent in the journal" "$test" fsrofail p.img /a.img "corrupt image"

# A file that reaches into a copy of the superblock or of the descriptors, or into the blocks kept for more of them. They
# are taken in the bitmaps, so those alone do not tell.
head -c 1024 /dev/urandom > s.raw
layout() { # MKFS-ARGS...: p.img with s.img, a file of one block
    rm -f p.img; truncate -s 64M p.img; mkfs.ext4 -q -F "$@" p.img > mkfs.log 2>&1 || exit 1
    mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
    head -c $(bs) /dev/urandom > s.raw
    cp s.raw "$mnt/s.img"; cp a.raw "$mnt/a.img"; umount "$mnt"
}
for args in "-b 1024 -g 1024" "-b 1024 -g 1024 -O ^sparse_super,^resize_inode" "-b 1024 -g 1024 -O sparse_super2" \
    "-b 1024 -g 1024 -O ^resize_inode" "-b 4096 -g 1024"; do
    layout $args
    cp a.raw new.raw
    run "healthy $args: written" "$test" fswrite p.img /a.img new.raw 5
    run "healthy $args: fsck" e2fsck -fn p.img
    start=$((1024 + ($(bs) == 1024)))                  # of group 1, which has a copy in all of these
    gdt=$((start + 1))
    targets="$start $gdt"
    reserved=$(dumpe2fs -h p.img 2>/dev/null | sed -n 's/^Reserved GDT blocks: *//p')
    if [ "${reserved:-0}" -gt 0 ]; then
        groups=$(((16384 * (4096 / $(bs)) - ($(bs) == 1024) + 1023) / 1024))
        targets="$targets $((start + 1 + (groups * 64 + $(bs) - 1) / $(bs)))"
    fi
    cp p.img healthy.img
    for target in $targets; do
        cp healthy.img p.img
        dbg "set_inode_field /s.img block[5] $target"
        dd if=p.img of=there.raw bs=$(bs) skip=$target count=1 status=none
        cp p.img before.img
        run "$args: block $target is not written" "$test" fsrofail p.img /s.img "corrupt image"
        run "$args: block $target: nothing written" cmp before.img p.img
        run "$args: block $target is still read" "$test" fs p.img /s.img there.raw
    done
done

# A journal that cannot be found out about: not written. What is read is as before.
for damage in "block[0] 0" "size 0"; do
    vol
    dbg "set_inode_field <8> $damage"
    cp p.img before.img
    run "a journal inode with $damage: not written" "$test" fsrofail p.img /a.img "not writable"
    run "a journal inode with $damage: nothing written" cmp before.img p.img
    run "a journal inode with $damage: still read" "$test" fs p.img /a.img a.raw
done

# A journal that the writer would not write with: not written past it either. What is read is as before.
be32() { # OFFSET-IN-THE-JOURNAL VALUE
    printf "$(printf '\\%03o' $(($2 >> 24 & 255)) $(($2 >> 16 & 255)) $(($2 >> 8 & 255)) $(($2 & 255)))" |
        dd of=p.img bs=1 seek=$((journal * $(bs) + $1)) conv=notrunc status=none
}
refused() { # WHAT
    cp p.img before.img
    run "a journal $1: not written" "$test" fsrofail p.img /a.img "not writable"
    run "a journal $1: nothing written" cmp before.img p.img
    run "a journal $1: still read" "$test" fs p.img /a.img a.raw
}
start() { # MKFS-ARGS...: a volume, and where its journal begins
    vol "$@"
    journal=$(debugfs -R "blocks <8>" p.img 2>/dev/null | awk '{print $1}')
}
start -O '^metadata_csum'; dbg "punch <8> 100 200"; e2fsck -fn p.img > /dev/null 2>&1; refused "with a hole in the log"
start -O '^metadata_csum'
dbg "set_inode_field <8> block[4] $(($(debugfs -R 'ex <8>' p.img 2>/dev/null | awk 'NR == 2 { print $NF }') + 32768))"    # its length
refused "with a part that is not written"
start -O '^metadata_csum'; be32 16 1000000; refused "longer than its file"
start -O '^metadata_csum'; be32 20 0; refused "whose log begins at its superblock"
start -O '^metadata_csum'; be32 40 4; refused "with a feature the writer does not know"
start -O '^metadata_csum'; be32 36 1; refused "with old style checksums"
start; be32 100 1                       # behind the fields, in what the checksum covers
if debugfs -R 'logdump -S' p.img 2>/dev/null | grep -q 'journal_checksum_v3'; then
    refused "whose superblock has a wrong checksum"
else
    echo "FAIL the journal has no checksums"; failed=$((failed + 1))
fi

# The writer writes only with a journal inside the volume, and judges that one wherever the superblock says it is.
dirty() { # the partition as a power cut leaves it
    mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
    cp a.raw "$mnt/later"; sync -f "$mnt"; cp p.img cut.img; umount "$mnt"; mv cut.img p.img
}
kept() { # NAME COMMAND...
    local what=$1; shift
    cp p.img before.img
    run "$what" "$@"
    run "$what: nothing written" cmp before.img p.img
}
outside() { # p.img with a.img, its journal on a device of its own
    rm -f p.img j.img; truncate -s 64M p.img; truncate -s 16M j.img
    jdev=$(losetup -f --show j.img) || exit 1
    mke2fs -q -F -b 4096 -O journal_dev "$jdev" > mkfs.log 2>&1 || exit 1
    mkfs.ext4 -q -F -b 4096 -J device="$jdev" p.img > mkfs.log 2>&1 || exit 1
    mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
    cp a.raw "$mnt/a.img"; umount "$mnt"
}
gone() { losetup -d "$jdev"; jdev=; }
writer() { # what the writer does with a command that would write
    echo "create /x" | ASAN_OPTIONS=detect_leaks=0 timeout 60 ./esw p.img > esw.log 2>&1; true
}
outside
kept "an external journal: not written" "$test" fsrofail p.img /a.img "not writable"
kept "an external journal: still read" "$test" fs p.img /a.img a.raw
kept "an external journal: the writer" writer
dirty
kept "an external journal to replay" "$test" fsrofail p.img /a.img "unsupported image feature"
kept "an external journal to replay: the writer" writer
gone
vol; dbg "ssv journal_inum 0"
kept "no journal inode: not written" "$test" fsrofail p.img /a.img "not writable"
kept "no journal inode: still read" "$test" fs p.img /a.img a.raw
kept "no journal inode: the writer" writer
vol; dirty; dbg "ssv journal_inum 0"
kept "no journal inode, a journal to replay" "$test" fsrofail p.img /a.img "unsupported image feature"
kept "no journal inode, a journal to replay: the writer" writer
vol; dbg "set_inode_field <8> block[0] 0"; dbg "ssv journal_dev 0x700"
kept "a device number and a damaged journal inode: not written" "$test" fsrofail p.img /a.img "not writable"
kept "a device number and a damaged journal inode: still read" "$test" fs p.img /a.img a.raw
kept "a device number and a damaged journal inode: the writer" writer

# A directory whose count is 1 does not say how many names it has: without a journal it keeps the one it is known by.
calls() { # COMMANDS: what the writer returns for them, and how much it wrote
    printf "$1" | ASAN_OPTIONS=detect_leaks=0 "$fs/vtest" p.img ext4 > calls.log 2>&1
    echo "$(grep -c '^done [1-9-]' calls.log) refused, $(sed -n 's/.*\(writes [0-9]*\).*/\1/p' calls.log)"
}
names() { debugfs -R 'ls -l /' p.img 2>/dev/null | awk '{print $1, $NF}'; debugfs -R 'stat d' p.img 2>/dev/null | grep -E 'Links:|Inode:'; }
rm -f p.img; truncate -s 64M p.img; mkfs.ext4 -q -F -O '^has_journal' p.img
mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
mkdir "$mnt/d" "$mnt/other"; umount "$mnt"
cp p.img healthy.img
idle=$(calls '')
for command in 'mv d x' 'rm d'; do
    cp healthy.img p.img
    dbg "set_inode_field d links_count 1"
    before=$(names)
    got=$(calls "$command\n")
    run "a directory with a count of 1, $command: refused, nothing written" test "$got" = "1 refused, ${idle#* refused, }"
    run "a directory with a count of 1, $command: as before" test "$(names)" = "$before"
    cp healthy.img p.img
    run "a directory with a count of 2, $command: done" test "$(calls "$command\n" | cut -d' ' -f1)" = 0
done

# The writer: the bitmap of another group lies in free space that a file grows into, and is marked free. It stays.
vol -O ^metadata_csum
size=$(bs)
old=$(dumpe2fs p.img 2>/dev/null | sed -n 's/.*Block bitmap at \([0-9]*\).*/\1/p' | sed -n 2p)
inside=$(($(debugfs -R "ffb 1 2000" p.img 2>/dev/null | awk '{print $NF}') + 40))
dd if=p.img of=p.img bs=$size skip=$old seek=$inside count=1 conv=notrunc status=none
dbg "set_bg 1 block_bitmap $inside"
dd if=p.img of=bitmap.before bs=$size skip=$inside count=1 status=none
head -c 4000000 /dev/urandom > grown.raw
printf 'create /x\nput /x grown.raw\n' | timeout 60 ./esw p.img > esw.log 2>&1
run "a bitmap in the middle of free space: kept" cmp bitmap.before <(dd if=p.img bs=$size skip=$inside count=1 status=none)

# The last block number there is belongs to no file.
gcc -std=gnu2x -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -w -I"$fs/shim" -I"$core" -I"$fs" -I"$fs/e4" -o l05 \
    "$here/ext4_l05.c" $(ls "$fs"/ov/e4-*.o | grep -v vol_ext4) "$fs/ov/shim-shim.o" "$out/wvdcore.a" || exit 1
vol -b 1024
run "the last block number is refused" timeout 60 ./l05 p.img
run "the last block number: fsck" e2fsck -fn p.img

vol
ino=$(debugfs -R "stat /a.img" p.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
read -r block at <<< "$(debugfs -R "imap <$ino>" p.img 2>/dev/null | sed -n 's/.*block \([0-9]*\), offset \(0x[0-9A-Fa-f]*\).*/\1 \2/p')"
poke $((block * $(bs) + at + 16))        # the time of the last change of the data
run "an inode with a wrong checksum" "$test" fsrofail p.img /a.img "corrupt image"

# A file in many pieces has a block of extents.
rm -f p.img; truncate -s 64M p.img; mkfs.ext4 -q -F p.img; mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
for i in $(seq 0 39); do
    dd if=a.raw of="$mnt/a.img" bs=4096 seek=$((2 * i)) skip=$i count=1 conv=notrunc status=none   # with a hole behind each
done
umount "$mnt"
leaf=$(debugfs -R "stat /a.img" p.img 2>/dev/null | grep -o '(ETB0):[0-9]*' | cut -d: -f2)
if [ -n "$leaf" ]; then
    poke $((leaf * $(bs) + 8))           # the generation of the node, which nothing else reads
    run "an extent block with a wrong checksum" "$test" fsrofail p.img /a.img "corrupt image"
else
    echo "FAIL no extent block to damage"; failed=$((failed + 1))
fi


# Linux had cut a file that keeps its name, and stopped before it gave back the blocks.
for args in "" "-b 1024"; do
    vol $args
    ino=$(debugfs -R "stat /a.img" p.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
    dbg "set_inode_field <$ino> size 5000"
    dbg "ssv last_orphan $ino"
    echo "create /x" | ./esw p.img > esw.log 2>&1
    run "orphan with a name $args: fsck" e2fsck -fn p.img
    head -c 5000 a.raw > head.raw
    run "orphan with a name $args: content" "$test" fs p.img /a.img head.raw
done

# A file open to be read, and then another one to be written: that must not go through where the writer would not take the
# volume, or would recover it first. No byte may change then.
gcc -O1 -g -fsanitize=address,undefined -DWVD_TESTING -std=c11 -D_GNU_SOURCE -w -o two "$here/ext4_two.c" \
    "$out/wvdcore.a" || exit 1
second() { cp a.raw "$mnt/b.img"; }
pair() { # MKFS-ARGS...: p.img with a.img and b.img
    vol "$@"; mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1; second; umount "$mnt"
}

# With a file open to be read, the writer is not asked about a volume that has nothing to recover.
for args in "" "-O ^metadata_csum,uninit_bg"; do
    pair $args
    poke $(($(bs) * (1 + ($(bs) == 1024)) + 14))
    kept "a descriptor with a wrong checksum $args, a file open" ./two p.img /a.img /b.img "corrupt image"
done

pair; dbg "ssv state 0"
kept "not marked clean, a file open" ./two p.img /a.img /b.img "in use"
pair -O ^has_journal; dbg "ssv state 0"
kept "not marked clean without a journal" "$test" fsrofail p.img /b.img "not writable"
pair; dirty
kept "a journal to replay, a file open" ./two p.img /a.img /b.img "in use"
pair; ino=$(debugfs -R "stat /a.img" p.img 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p'); dbg "ssv last_orphan $ino"
kept "an orphan in the list, a file open" ./two p.img /a.img /b.img "in use"
pair -O ^metadata_csum; dirty; e2fsck -fy p.img > fsck.log 2>&1
journal=$(debugfs -R "blocks <8>" p.img 2>/dev/null | awk '{print $1}')
printf '\0\0\0\5' | dd of=p.img bs=1 seek=$((journal * $(bs) + 32)) conv=notrunc status=none
kept "an error in the journal, a file open" ./two p.img /a.img /b.img "in use"
pair -b 4096 -O bigalloc
kept "bigalloc, a file open" ./two p.img /a.img /b.img "in use"
kept "bigalloc alone" "$test" fsrofail p.img /b.img "invalid argument"        # its groups are too long for the writer
pair -O ea_inode
kept "ea_inode, a file open" ./two p.img /a.img /b.img "in use"

# What the writer only does not write to: in place once it is clean, not before.
pair -O casefold -E encoding=utf8
cp a.raw new.raw
run "casefold, clean: written in place" "$test" fswrite p.img /a.img new.raw 2
dirty
kept "casefold, a journal to replay" "$test" fsrofail p.img /b.img "not writable"
for feature in read-only FEATURE_R30; do
    pair; dbg "feature $feature"
    kept "$feature: not written" "$test" fsrofail p.img /a.img "not writable"
    kept "$feature, a file open" ./two p.img /a.img /b.img "in use"
    pair; dirty; dbg "feature $feature"         # Linux does not mount it to be written once it has the feature
    kept "$feature, a journal to replay" "$test" fsrofail p.img /a.img "not writable"
done

# What our writer has closed is clean, and so is what Linux has unmounted.
for args in "" "-b 1024" "-O ^has_journal" "-O ^metadata_csum" "-O ^orphan_file"; do
    pair $args
    run "after Linux $args: a second file" ./two p.img /a.img /b.img "ok"
    echo "create /x" | ./esw p.img > esw.log 2>&1
    run "after our writer $args: a second file" ./two p.img /a.img /b.img "ok"
    pair $args; dirty
    cp a.raw new.raw
    case $args in *has_journal*)        # nothing to recover from: that is for e2fsck
        kept "dirty $args: not written" "$test" fsrofail p.img /a.img "not writable"
        continue;;
    esac
    run "dirty $args: the writer recovers" "$test" fswrite p.img /a.img new.raw 3
    run "dirty $args, recovered: a second file" ./two p.img /a.img /b.img "ok"
done
# A control block of the journal with a wrong checksum. With a committed transaction behind it nothing is applied, the
# journal stays and the volume is not opened for writing. A last transaction that was not finished is left out as before.
several() { # p.img as a power cut leaves it, with several transactions in its journal
    vol
    mount -o loop p.img "$mnt" || mount -o loop p.img "$mnt" || exit 1
    for i in 1 2 3 4; do mkdir "$mnt/d$i"; head -c 8192 a.raw > "$mnt/d$i/f"; sync -f "$mnt"; done
    cp p.img cut.img; umount "$mnt"; mv cut.img p.img
    debugfs -R logdump p.img 2>/dev/null > log.txt
}
blocks_of_type() { # TYPE: the blocks of the journal that are of it, in the order of the log
    sed -n "s/^Found expected sequence [0-9]*, type $1 (.*) at block \([0-9]*\).*/\1/p" log.txt
}
damage() { # BLOCK-OF-THE-JOURNAL
    poke $(($(debugfs -R "bmap <8> $1" p.img 2>/dev/null) * $(bs) + 100))
}
held() { # WHAT: not written, the journal untouched, the file still read
    cp p.img before.img
    run "a journal with $1: not opened for writing" "$test" fsrofail p.img /a.img "not writable"
    run "a journal with $1: nothing written" cmp before.img p.img
    run "a journal with $1: still read" "$test" fs p.img /a.img a.raw
}
taken() { # WHAT: replayed up to where it ends, and written to
    cp a.raw new.raw
    run "a journal with $1: replayed and written" "$test" fswrite p.img /a.img new.raw 7
    run "a journal with $1: fsck" e2fsck -fn p.img
}
several
echo "journal: $(blocks_of_type 1 | wc -l) descriptors, $(blocks_of_type 2 | wc -l) commits"
[ "$(blocks_of_type 2 | wc -l)" -ge 3 ] || { echo "FAIL the journal does not hold several transactions"; failed=$((failed + 1)); }
damage $(blocks_of_type 1 | sed -n 1p); held "a bad first descriptor"
several; damage $(blocks_of_type 2 | sed -n 1p); held "a bad first commit block"
several; damage $(blocks_of_type 1 | sed -n '$p'); held "a bad descriptor of the last transaction, which is committed"
several; damage $(blocks_of_type 2 | sed -n '$p'); taken "a bad last commit block"
several; last=$(blocks_of_type 2 | sed -n '$p'); damage $(blocks_of_type 1 | sed -n '$p')
dd if=/dev/zero of=p.img bs=$(bs) seek=$(debugfs -R "bmap <8> $last" p.img 2>/dev/null) count=1 conv=notrunc status=none
taken "a last transaction that was not finished"
echo "$passed passed, $failed failed"; [ $failed = 0 ]
