#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# grow.sh WVDTEST DIR [ROUNDS] [SEED] [PART]: new images, checked by QEMU, and new images on ext4 and f2fs that grow while they are written, with
# power cuts. fsck looks at the partition again and again, and Linux and QEMU at what is there in the end. Needs root for loop mounts.
# PART: images, ext4, ext4android, ext3, f2fs or f2fsandroid; else all of them. Works in a folder of this run in DIR.
here=$(realpath "$(dirname "$0")"); test=$(realpath "$1"); mkdir -p "$2"; cd "$2" || exit 1
case $5 in ''|images|ext4|ext4android|ext3|f2fs|f2fsandroid) ;; *) echo "FAIL: no such part: $5"; exit 1;; esac
[ -z "$DIFF" ] || DIFF=$(realpath -e "$DIFF") || exit 1
work=$(mktemp -d "$PWD/grow.XXXXXX") && cd "$work" && mkdir mnt || exit 1
rounds=${3:-40}; seed=${4:-1}; part=$5; passed=0; failed=0; skipped=0; mnt=$PWD/mnt
want() { [ -z "$part" ] || [ "$part" = "$1" ]; }
trap 'mountpoint -q "$mnt" && umount "$mnt"; mountpoint -q "$mnt" || rm -rf "$work"' EXIT
bad() { failed=$((failed + 1)); echo "FAIL $*"; }
run() { local what=$1 text; shift
    text=$("$@" 2>&1); local r=$?
    if [ $r = 77 ]; then skipped=$((skipped + 1))
    elif [ $r = 0 ]; then passed=$((passed + 1)); [ -z "$VERBOSE" ] || echo "ok   $what: $text"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -8)"; fi; }
qemu() { case $1 in vhd) echo vpc;; *) echo $1;; esac; }
# FORMAT FILE SIZE. QEMU does not know VHDX with sectors of 4 KiB.
size_is() { local n; case $1 in *4k) "$test" info "$2" | grep -E "size=$3 sector=4096/4096"; return;; esac
    n=$(qemu-img info -f $(qemu $1) --output=json "$2" | python3 -c 'import json,sys; print(json.load(sys.stdin)["virtual-size"])'); [ "$n" = "$3" ] || { echo "$n, not $3"; return 1; }; }
# Clusters that nobody uses (3) are allowed after a power cut: CUT=1. 77: QEMU cannot check this format, which counts as skipped.
check() { case $1 in vhd|raw|*4k) return 77;; esac; qemu-img check -f $1 "$2"; case $? in 0) return 0;; 3) [ "$CUT" = 1 ]; return;; esac; return 1; }
want images && for s in 1048576 67108864 100663296 137438953472 2190433320960; do for f in raw vhd vhdx vhdx4k qcow2; do
    [ $f = raw ] && [ $s -gt 99999999 ] && continue
    b=512; k=${f%4k}; [ $f = vhdx4k ] && b=4096
    run "create $f $s" "$test" -f $k create new.$k $s $b
    run "size $f $s" size_is $f new.$k $s
    run "check $f $s" check $f new.$k
    [ $s -lt 200000000 ] || continue
    [ $k = raw ] || run "crash $f $s" "$test" crash new.$k tmp.$k $((rounds * 2)) $seed
    CUT=1 run "check crash $f $s" check $f tmp.$k
    case $k in raw|vhd) continue;; esac         # these have no use for spare room
    run "spare $f $s" env SPARE=1 "$test" crash new.$k tmp.$k $((rounds * 2)) $seed
    CUT=1 run "check spare $f $s" check $f tmp.$k
done; done
try() { # NAME JUDGE MOUNT-TYPE MKFS...
    local name=$1 judge=$2 type=$3 f k b; shift 3; want $name || return
    for f in vhd vhdx vhdx4k qcow2 raw; do
        b=512; k=${f%4k}; [ $f = vhdx4k ] && b=4096
        rm -f p q; truncate -s 500M p; "$@" p > mkfs.log 2>&1 || { bad "$name mkfs"; return; }
        # The free space has something in it.
        mount -o loop -t $type p "$mnt" || { bad "$name $f mount"; continue; }
        head -c 430M /dev/urandom > "$mnt/fill" 2>/dev/null; sync -f "$mnt"; rm "$mnt/fill"; mkdir "$mnt/old" && cp /etc/services "$mnt/old/" || bad "$name $f preparation"; umount "$mnt"
        run "$name $f create" "$test" -f $k fscreate p "/disks/深い/new.$k" 100663296 $b
        run "$name $f fsck" sh -c "$judge p"
        ! "$test" -f $k fscreate p "/disks/深い/new.$k" 100663296 $b 2> err && grep -q "the file exists" err || { failed=$((failed + 1)); echo "FAIL $name $f: made twice"; }
        run "$name $f crash" "$test" -f $k fscrash p "/disks/深い/new.$k" q $rounds $seed "$judge"
        run "$name $f fsck crash" sh -c "$judge q"
        mount -o loop -t $type q "$mnt" || { bad "$name $f mount after the power cuts"; continue; }
        CUT=1 run "$name $f check" check $f "$mnt/disks/深い/new.$k"
        run "$name $f size" size_is $f "$mnt/disks/深い/new.$k" 100663296
        run "$name $f others" cmp "$mnt/old/services" /etc/services
        umount "$mnt"
        run "$name $f remove" "$test" fsremove q "/disks/深い/new.$k"
        run "$name $f fsck remove" sh -c "$judge q"
        rm -f p q
    done
    for f in vhd vhdx qcow2; do
        rm -f p; truncate -s 500M p; "$@" p > mkfs.log 2>&1 || { bad "$name $f full mkfs"; continue; }
        run "$name $f full create" "$test" -f $f fscreate p /big.$f 2147483648 512
        run "$name $f full" "$test" -f $f fsfull p /big.$f
        run "$name $f full fsck" sh -c "$judge p"
        mount -o loop -t $type p "$mnt" || { bad "$name $f full mount"; continue; }
        run "$name $f full check" check $f "$mnt/big.$f"; umount "$mnt"
    done
    # Our own: a child of the 4 KiB disk that is made first, and one of that child
    rm -f p q; truncate -s 500M p; "$@" p > mkfs.log 2>&1 || { bad "$name own mkfs"; return; }
    run "$name own base" "$test" -f vhdx fscreate p /d/base.vhdx 100663296 4096
    run "$name own base content" "$test" -f vhdx fscrash p /d/base.vhdx p2 4 $seed "$judge"
    run "$name own child" "$test" fschild p2 /d/sub/child.vhdx ../base.vhdx
    run "$name own child crash" "$test" -f vhdx fscrash p2 /d/sub/child.vhdx p3 $rounds $seed "$judge"
    run "$name own grandchild" "$test" fschild p3 /d/top.vhdx sub/child.vhdx
    run "$name own grandchild crash" "$test" -f vhdx fscrash p3 /d/top.vhdx q $rounds $seed "$judge"
    rm -f p p2 p3 q
    # A differencing image and its parent, made by Windows: DIFF is the folder of diff.sh.
    [ -n "$DIFF" ] || { skipped=$((skipped + 1)); return; }
    rm -f p q; truncate -s 500M p; "$@" p > mkfs.log 2>&1 || { bad "$name child mkfs"; return; }
    mount -o loop -t $type p "$mnt" || { bad "$name child mount"; return; }
    head -c 430M /dev/urandom > "$mnt/fill" 2>/dev/null; sync -f "$mnt"; rm "$mnt/fill"
    mkdir "$mnt/sub" && cp "$DIFF/base.vhdx" "$mnt/" && cp "$DIFF/sub/child.vhdx" "$mnt/sub/" || { bad "$name child preparation"; umount "$mnt"; return; }
    umount "$mnt"
    run "$name child crash" "$test" -f vhdx fscrash p /sub/child.vhdx q $rounds $seed "$judge"
    mount -o loop -t $type q "$mnt" || { bad "$name child mount after the power cuts"; return; }
    run "$name child's parent" cmp "$mnt/base.vhdx" "$DIFF/base.vhdx"
    umount "$mnt"
}
e='sh -c "e2fsck -p -E journal_only \$0 >/dev/null 2>&1; e2fsck -fn \$0"'
f='sh -c "o=\$(fsck.f2fs --dry-run \$0 2>&1) && ! echo \"\$o\" | grep -E \"\\[Fail|ASSERT\""'
try ext4 "$e" ext4 mkfs.ext4 -q
try ext4android "$e" ext4 mkfs.ext4 -q -O project,quota,verity,metadata_csum -I 512
try ext3 "$e" ext4 mkfs.ext4 -q -b 1024 -O ^metadata_csum,^64bit
try f2fs "$f" f2fs mkfs.f2fs -q
try f2fsandroid "$f" f2fs bash "$here/../../fs/mkfs_android.sh"
rm -f new.* tmp.* mkfs.log err
echo "$passed passed, $failed failed, $skipped skipped"
[ "$failed" = 0 ] && [ "$passed" -gt 0 ]
