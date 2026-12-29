#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# formats.sh WVDTEST DIR [SEEDS [ROUNDS]]: images after an access to the disk that failed, and cases that chance does not find.
# In each round one read, write or flush fails, the image is used on, and then the power goes. Whatever was flushed with success
# has to be there. qemu-img, if there is one, judges the qcow2 images that are left. JOBS: so many at once, each of up to 2 GiB.
t=$(realpath "$1") || exit 2
mkdir -p "$2" && cd "$2" || exit 2
seeds=${3:-4} rounds=${4:-60}
work=$(mktemp -d ./formats.XXXXXX) || exit 2
trap 'rm -rf "$work"' EXIT

one() {
    local n=$work/$1.$2.$3.$4.$5 o bad

    "$t" -f "$1" create "$n" "$2" 512 >/dev/null 2>&1 || { echo "FAIL $*: create"; return; }
    if ! o=$(FAIL=${5:-} SPARE=$4 "$t" -f "$1" crash "$n" "$n.out" "$rounds" "$3" 2>&1); then
        echo "FAIL $*: $(grep -v '^$' <<<"$o" | tail -n 2 | tr '\n' ' ')"
    elif [ -n "$5" ] && ! grep -q ' [1-9][0-9]* accesses failed' <<<"$o"; then
        echo "FAIL $*: nothing failed"
    elif [ -z "$5" ] && ! grep -q ' 0 failures, 0 accesses failed' <<<"$o"; then
        echo "FAIL $*: something failed"
    elif [ "$1" = qcow2 ] && type qemu-img >/dev/null 2>&1; then
        qemu-img check "$n.out" >"$n.log" 2>&1
        bad=$?                          # 3: clusters are lost, which a power cut may do
        [ $bad = 0 ] || [ $bad = 3 ] && echo "ok $*" || echo "FAIL $*: qemu-img: $(head -n 2 "$n.log" | tr '\n' ' ')"
    else
        echo "ok $*"
    fi
    rm -f "$n" "$n.out" "$n.log"
}
export -f one
export t work rounds

planned=0
{
    for case in empty tail room parent; do
        "$t" edge $case "$work/edge.img" 2>&1 | grep "^ok" || echo "FAIL edge $case"
        rm -f "$work"/edge.img*
    done
    for seed in $(seq "$seeds"); do for f in vhdx vhd qcow2; do for size in 100663296 268435456; do for spare in "" 1; do
        [ $f$spare = vhd1 ] && continue         # it never knows what is unused
        for fail in "" 1; do echo "$f $size $seed '$spare' '$fail'"; done
    done; done; done; done | xargs -P "${JOBS:-$(nproc)}" -L 1 bash -c 'one "$@"' _
} >"$work/log"
planned=$((4 + seeds * 20))
grep "^FAIL" "$work/log"
passed=$(grep -c "^ok" "$work/log")
echo "$passed of $planned passed"
[ "$passed" = "$planned" ]
