#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# live.sh VTEST: go on writing on a volume that Linux had mounted when the power went, as after a kexec out of Android
t=$(realpath "$1"); here=$(realpath "$(dirname "$0")"); d=$(mktemp -d "${TMPDIR:-/tmp}/wvd-live.XXXX"); cd "$d" || exit 1; mkdir m; trap 'umount m 2>/dev/null; cd /; rm -rf "$d"' EXIT
one() { # NAME TYPE MKFS...
    local n=$1 fs=$2 i; shift 2; rm -f p q; truncate -s 600M p; "$@" p >/dev/null 2>&1 || { echo "$n: mkfs"; return; }
    mount -o loop -t $fs p m; mkdir m/dir
    for i in $(seq 300); do head -c $((i * 977)) /dev/urandom > m/dir/f$i; [ $((i % 7)) = 0 ] && python3 -c 'import os,sys; f=os.open(sys.argv[1],os.O_RDWR); os.fsync(f)' m/dir/f$i; [ $((i % 5)) = 0 ] && rm m/dir/f$((i / 2)); done
    sync -f m; for i in 1 2 3 4 5 6 7 8; do head -c 50000 /dev/urandom > m/dir/late$i; python3 -c 'import os,sys; f=os.open(sys.argv[1],os.O_RDWR); os.fsync(f)' m/dir/late$i; done
    # Deleted, but still open: an orphan
    head -c 3000000 /dev/urandom > m/dir/gone; exec 7< m/dir/gone; rm m/dir/gone; python3 -c 'import os,sys; f=os.open(sys.argv[1],os.O_RDONLY); os.fsync(f)' m/dir; sync -f m
    cp --sparse=always p q; exec 7<&-; (cd m/dir && find . -type f | sort | xargs sha256sum) > sums; umount m
    printf 'mkdir w\ncreate w/a.vhdx\ngrow w/a.vhdx 70000000\ncreate dir/b\ngrow dir/b 5000\nmv dir/b w/c\n' | "$t" q $fs > out 2>&1 || { echo "FAIL $n: $(head -c 300 out)"; return; }
    if [ $fs = ext4 ]; then e2fsck -fn q > ck 2>&1 || { echo "FAIL $n fsck: $(head -c 500 ck)"; return; }
    else fsck.f2fs --dry-run q > ck 2>&1; ! grep -E '\[Fail|ASSERT' ck || return; fi
    mount -o loop -t $fs q m && (cd m/dir && sha256sum -c --quiet ../../sums) && [ "$(stat -c %s m/w/a.vhdx m/w/c | tr '\n' ' ')" = "70000000 5000 " ] && cmp -n 70000000 m/w/a.vhdx /dev/zero && echo "ok   $n: $(tail -1 out)" || echo "FAIL $n: content"
    umount m
}
one ext4 ext4 mkfs.ext4 -q
one ext4android ext4 mkfs.ext4 -q -O project,quota,verity,metadata_csum -I 512
one ext4old ext4 mkfs.ext4 -q -O ^metadata_csum,^64bit
one ext4csum32 ext4 mkfs.ext4 -q -O metadata_csum,^64bit
one ext4list ext4 mkfs.ext4 -q -O ^orphan_file
one ext3 ext4 mkfs.ext4 -q -b 1024 -O ^orphan_file,^metadata_csum,^64bit,^flex_bg
one f2fs f2fs mkfs.f2fs -q
one f2fsandroid f2fs bash "$here/mkfs_android.sh"
