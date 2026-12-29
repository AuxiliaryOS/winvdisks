#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# shrink.sh WVDTEST DIR ROUNDS FORMAT SIZE SEED: an image that is written and discarded, and gets smaller in between; QEMU looks at it. Then
# the same with power cuts, also in the middle of getting smaller, on a file that grows as it is asked to and on one that is longer.
test=$(realpath "$1"); mkdir -p "$2"; cd "$2" || exit 1
rounds=$3 f=$4 size=$5 seed=$6; n=$f-$size-$seed; q=$f; [ $f = vhd ] && q=vpc; bad=0
trap 'rm -f $n $n.*' EXIT
fail() { echo "FAIL $1 $n: $(head -${2:-8} $n.log)"; bad=1; }
"$test" -f $f create $n $size 512
if COUNT=1 "$test" -f $f write $n $n.raw $rounds $seed > $n.log 2>&1; then
    info="$(grep compactions $n.log), $(stat -c %s $n) bytes"
    if [ $f != vhd ]; then qemu-img check -f $q $n > $n.log 2>&1; case $? in 0|3) ;; *) fail check;; esac; fi
    qemu-img compare -f $q -F raw $n $n.raw > $n.log 2>&1 || fail compare
else fail write; fi
for spare in "" 1; do
    "$test" -f $f create $n.c $size 512
    if COUNT=1 SPARE=$spare "$test" -f $f crash $n.c $n.out $rounds $seed > $n.log 2>&1; then info="$info; $(tr '\n' ' ' < $n.log)"; else fail "crash (spare=$spare)"; fi
done
[ $bad = 0 ] && echo "ok $n: $info"
exit $bad
