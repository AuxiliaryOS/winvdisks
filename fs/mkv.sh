#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mkv.sh: vtest on Linux, with the sanitizers; "fast" as argument: without. CORE: core/
set -e
cd "$(dirname "$0")"; core=${CORE:-../core}
o=ov$1; mkdir -p $o; rm -f $o/*
f="-g -O1 -fsanitize=address,undefined"; [ "$1" = fast ] && f=-O2
for i in f2/*.c e4/*.c shim/shim.c vol*.c vtest.c; do
    d=$(dirname $i); [ $d = . ] && d=f2
    w=-w; case $i in vol*|vtest*|shim/*) w="-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare -Wno-unused-function -Wno-unused-variable";; esac
    [ $i = vol_ext4.c ] && d=e4
    gcc -std=gnu2x -D_GNU_SOURCE -DWVD_SMALL_STEPS $f $w -c -o $o/$d-$(basename $i .c).o -Ishim -I$core -I. -I$d $i
done
gcc -c -o $o/f2-utf8data.S.o f2/utf8data.S
gcc $f -o vtest$1 $o/*.o
