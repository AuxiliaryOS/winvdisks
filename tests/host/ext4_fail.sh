#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# ext4_fail.sh WVDTEST FSDIR DIR [STEP]: create, rename and remove with one allocation, write or flush failing, at every
# one of them in turn; then another file is made and the old one removed, see ext4_fail.c. No name may lead to an inode
# that is free or taken by another, and no count may be too low. What is taken and not used, a name too many and a count too
# high are for e2fsck. FSDIR: fs/ after mkv.sh. Needs root.
here=$(dirname "$(realpath "${BASH_SOURCE[0]}")")
test=$(realpath "$1"); fs=$(realpath "$2"); out=$(dirname "$test"); core=${CORE:-$fs/../core}; mkdir -p "$3/mnt"; cd "$3" || exit 1
mnt=$PWD/mnt; step=${4:-1}; passed=0; failed=0
trap 'mountpoint -q "$mnt" && umount "$mnt"' EXIT
gcc -std=gnu2x -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -w -I"$fs/shim" -I"$core" -I"$fs" -I"$fs/e4" -o fail \
    "$here/ext4_fail.c" "$out/wvdcore.a" -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc || exit 1
long() { printf "$1%.0s" $(seq 1 230); }
A=$(long a); A2=$(long b)
head -c 8192 /dev/urandom > old.raw
head -c 8192 /dev/zero | tr '\0' B > B.raw

# What e2fsck says, less what is allowed. An inode that is marked free, or half made, must have no name.
judge() { # [IMAGE]
    local n image=${1:-p.img}
    e2fsck -p -E journal_only $image > /dev/null 2>&1
    e2fsck -fn $image > fsck.log 2>&1 && return
    for n in $({ sed -n 's/^Inode bitmap differences://p' fsck.log | grep -o '+[0-9]*' | tr -d +
                 sed -n 's/^Inode \([0-9]*\) is a zero-length.*/\1/p' fsck.log; }); do
        debugfs -R "ncheck $n" $image 2>/dev/null | grep -q "^$n[[:space:]]" && echo "inode $n has a name"
    done
    # A directory that was being made: no name leads to it, and it holds no block. The call that failed left it, as the
    # volume could not be written any more.
    for n in $(sed -n 's/^Directory inode \([0-9]*\) has an unallocated block #0\..*/\1/p' fsck.log); do
        if ! debugfs -R "ncheck $n" $image 2>/dev/null | grep -q "^$n[[:space:]]" &&
            debugfs -R "stat <$n>" $image 2>/dev/null | grep -q 'Blockcount: 0$'; then
            sed -i "/^Directory inode $n has an unallocated block #0\./d" fsck.log
        fi
    done
    awk '$1 == "Inode" && $3 == "ref" && $4 == "count" { if ($9 + 0 > $6 + 0) print; next }
         /^Inode bitmap differences:/ { next }
         /^Block bitmap differences:/ { if (/\+/) print; next }
         /^$|^e2fsck |^Pass |^Fix\?|^Clear\?|^Connect to|^Unconnected directory|^Unattached|is a zero-length directory/ { next }
         /^.\.\.. in .* should be|count wrong|bitmap does not match checksum|^IGNORED|WARNING: Filesystem still|^[pq].img: [0-9]+\// { next }
         /is a link to directory|Deleted inode [0-9]+ has zero dtime|^Salvage|^Remove\?/ { next }
         { print }' fsck.log
}

zeros() { # IMAGE BLOCK: it holds nothing
    [ "$(dd if=$1 bs=1024 skip=$2 count=1 status=none | tr -d '\0' | wc -c)" = 0 ]
}

# unsized COMPLAINTS: a write failed and left a directory with more blocks than its size says, and e2fsck says nothing
# else. That passes only if those blocks hold nothing, and if the writer, on a copy marked clean, takes the first of them
# for the next name, writes it, and e2fsck, which gives up here, then gets to its end and finds nothing wrong.
unsized() {
    local n is should block b path
    grep -qvE '^Inode [0-9]+, i_size is [0-9]+, should be [0-9]+\.|^Directory inode [0-9]+, block #[0-9]+, offset 0: directory corrupted|^e2fsck: aborted$' <<< "$1" && return 1
    read -r n is should <<< "$(sed -n 's/^Inode \([0-9]*\), i_size is \([0-9]*\), should be \([0-9]*\)\..*/\1 \2 \3/p' <<< "$1")"
    [ -n "$should" ] && [ $should -gt $is ] && [ $((is % 1024 + should % 1024)) = 0 ] || return 1
    for ((b = is / 1024; b < should / 1024; b++)); do
        block=$(debugfs -R "bmap <$n> $b" p.img 2>/dev/null)
        [ "${block:-0}" -gt 0 ] && zeros p.img $block || return 1
    done
    path=$(debugfs -R "ncheck $n" p.img 2>/dev/null | awk -v n="$n" '$1 == n { print $2; exit }')
    [ -n "$path" ] || return 1
    cp p.img q.img
    debugfs -w -R "ssv state 1" q.img > /dev/null 2>&1
    ./fail q.img create "/${path##*/}/$(long c)" - m 999999999 0 > q.log 2>&1
    grep -q '^op: ok' q.log && [ -z "$(judge q.img)" ] || return 1
    block=$(debugfs -R "bmap <$n> $((is / 1024))" q.img 2>/dev/null)
    [ "${block:-0}" -gt 0 ] && ! zeros q.img $block
}

run() { # KIND LAYOUT OP WHAT-A-IS FROM TO
    local kind=$1 layout=$2 op=$3 a=$4 from=$5 to=$6 i m n r why text cuts bad
    rm -f base.img; truncate -s 16M base.img
    case $kind in
    ext4) mkfs.ext4 -q -F -b 1024 -O '^has_journal' base.img ;;
    ext2) mkfs.ext2 -q -F -b 1024 -O '^dir_index' base.img ;;
    journal) mkfs.ext4 -q -F -b 1024 base.img ;;
    esac || exit 1
    mount -o loop base.img "$mnt" || mount -o loop base.img "$mnt" || exit 1
    mkdir "$mnt/d" "$mnt/e"
    if [ $layout = full ]; then     # the next name of this length needs another block
        for i in 1 2 3; do : > "$mnt/d/$(long $i)"; : > "$mnt/e/$(long $i)"; done
        : > "$mnt/e/$(long 4)"
        [ $a != none ] || : > "$mnt/d/$(long 4)"
    fi
    case $a in
    file) cp old.raw "$mnt$from" ;;
    dir) mkdir "$mnt$from" ;;
    esac
    umount "$mnt"
    cuts=0; bad=0; text=; behind=0; refused=0; written=0; removed=0; idle=0; points=; limit=0
    # With a journal: a new inode whose bit is staged (create, mkdir), and the commit (the rest).
    if [ $kind = journal ]; then
        case $op in create) limit=14 ;; mkdir) limit=11 ;; *) limit=3 ;; esac
    fi
    for m in m w f; do
        for i in 0 1; do
            for ((n = 0; ; n += step)); do
                cp base.img p.img
                timeout 60 ./fail p.img $op "$from" "$to" $m $n $i > fail.log 2>&1; r=$?
                [ $r = 9 ] && break
                cuts=$((cuts + 1))
                why=
                [ $r = 0 ] || why="ended with $r: $(grep -m3 -E 'ERROR|runtime error' fail.log)"
                said=$(judge)
                if [ -n "$said" ] && unsized "$said"; then
                    behind=$((behind + 1))
                    said=
                fi
                why="$why$(head -3 <<< "$said")"
                # After the one failure, all works, or the volume is not written any more. Nothing else is expected.
                grep -qE '^(not opened again|B|B written|after B, not opened again|more in .): not writable$' fail.log &&
                    refused=$((refused + 1))
                said=$(grep -E '^(not opened again|B|B written|after B, not opened again|more in .): ' fail.log |
                       grep -vE ': (ok|not writable)$'
                       grep '^remove: ' fail.log | grep -vE '^remove: (ok|no such file)(, (ok|no such file))?$')
                why="$why$(head -2 <<< "$said")"
                # Memory that could not be had before anything was written leaves the volume as usable as it was. With a
                # journal the writer as it was refuses at some points; those are counted, and opened again must write.
                if [ $m = m ] && [ $i = 0 ] && grep -q '^written before: 0$' fail.log && grep -q ': not writable$' fail.log; then
                    idle=$((idle + 1))
                    points="$points $n "
                fi
                if [ $m = m ] && [ $i = 1 ] && [[ $points == *" $n "* ]] && ! grep -q '^B written: ok' fail.log; then
                    why="$why refused with nothing written, and not writable when opened again"
                fi
                if grep -q '^B written: ok' fail.log; then
                    if mount -o loop,ro p.img "$mnt" 2>/dev/null || mount -o loop,ro p.img "$mnt"; then
                        if cmp -s B.raw "$mnt/B"; then
                            written=$((written + 1))
                        else
                            why="$why B is not what was written"
                        fi
                        if grep -qE '^remove: (ok|no such file)(, (ok|no such file))?$' fail.log; then
                            if [ -e "$mnt$from" ] || { [ "$to" != - ] && [ -e "$mnt$to" ]; }; then
                                why="$why a name is still there after it was removed"
                            else
                                removed=$((removed + 1))
                            fi
                        fi
                        umount "$mnt"
                    else
                        why="$why cannot mount"
                    fi
                fi
                if [ -n "$why" ]; then
                    bad=$((bad + 1))
                    [ -n "$text" ] || text="$m=$n reopen=$i: $(echo "$why" | head -3 | cut -c1-120) [$(tr '\n' ';' < fail.log | cut -c1-200)]"
                    [ $r = 0 ] || break
                fi
            done
        done
    done
    echo "     $kind $layout $op $a: refused afterwards $refused, B written and compared $written, names removed $removed"
    echo "     $kind $layout $op $a: refused with nothing written $idle (allowed $limit)"
    if [ $idle -gt $limit ]; then
        bad=$((bad + 1))
        [ -n "$text" ] || text="refused with nothing written at$points"
    fi
    if [ $kind = journal ]; then
        journal_written=$((journal_written + written)); journal_removed=$((journal_removed + removed))
    else
        plain_written=$((plain_written + written)); plain_removed=$((plain_removed + removed))
    fi
    if [ $bad = 0 ] && [ $cuts != 0 ]; then
        passed=$((passed + 1))
        echo "ok   $kind $layout $op $a: $cuts failures$([ $behind = 0 ] || echo ", $behind left an empty block behind a directory's size")"
    else failed=$((failed + 1)); echo "FAIL $kind $layout $op $a: $bad of $cuts. $text"; fi
}

journal_written=0; journal_removed=0; plain_written=0; plain_removed=0
kinds=${KINDS:-ext4 ext2 journal}
for kind in $kinds; do
    for layout in roomy full; do
        run $kind $layout create none "/d/$A" -
        run $kind $layout mkdir none "/d/$A" -
        run $kind $layout mv file "/d/$A" "/e/$A2"
        run $kind $layout mv dir "/d/$A" "/e/$A2"
        run $kind $layout rm file "/d/$A" -
        run $kind $layout rm dir "/d/$A" -
    done
done
echo "with a journal: B written $journal_written, names removed $journal_removed; without: $plain_written, $plain_removed"
# Cases that only ever end in a refusal would check nothing.
[[ $kinds != *journal* ]] || { [ $journal_written != 0 ] && [ $journal_removed != 0 ]; } || failed=$((failed + 1))
[[ $kinds != *ext* ]] || { [ $plain_written != 0 ] && [ $plain_removed != 0 ]; } || failed=$((failed + 1))
echo "$passed passed, $failed failed"; [ $failed = 0 ]
