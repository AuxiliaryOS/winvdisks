#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mkkm.sh OUT: the writers for winvdisks.sys, as ARM64 objects for the linker of Visual Studio, whose compiler does not know the C they
# are written in. Needs clang; see mkv.sh for where to run it. OUT is a new folder. build.ps1 takes the objects from fs/arm64.
# OUT/manifest.txt has the sums of what the objects were made from, and of the objects: build.ps1 links only what matches it.
# mkkm.sh -c [DIR]: check DIR (fs/arm64) against the sources, as build.ps1 does.
set -e
usage() { echo "usage: mkkm.sh NEW-FOLDER | mkkm.sh -c [FOLDER]"; exit 2; }
# Sums of text are taken without CR: the sources get to the Windows host by copy.
sum() { case $1 in *.bin|*.obj) sha256sum < "$1";; *) tr -d '\r' < "$1" | sha256sum;; esac | cut -c1-64; }
# Which files count: build.ps1 has the same list. Names are from the root of the project.
inputs() {
    local f
    find f2 e4 shim km -type f | while read -r f; do echo "in $(sum "$f") fs/$f"; done
    for f in mkkm.sh vol*.c vol*.h; do echo "in $(sum "$f") fs/$f"; done
    for f in "$core"/*.h; do echo "in $(sum "$f") core/${f##*/}"; done
}
outputs() { local f; for f in "$1"/*.obj; do [ ! -f "$f" ] || echo "out $(sum "$f") ${f##*/}"; done; }
here=$(dirname "$0"); check=
if [ "$1" = -c ]; then
    [ $# -le 2 ] || usage
    check=$(realpath -m "${2:-$here/arm64}")
else
    [ $# = 1 ] && [ ! -e "$1" ] || usage
    mkdir -p "$1"; out=$(realpath "$1")
fi
cd "$here"; core=${CORE:-../core}
if [ -n "$check" ]; then
    [ -f "$check/manifest.txt" ] || { echo "no $check/manifest.txt"; exit 1; }
    differ=$(LC_ALL=C comm -3 <(tr -d '\r' < "$check/manifest.txt" | grep -E '^(in|out) ' | LC_ALL=C sort) \
        <({ inputs; outputs "$check"; } | LC_ALL=C sort) | awk '{print $1, $3}' | LC_ALL=C sort -u)
    [ -z "$differ" ] || { echo "the writers in $check do not match:"; echo "$differ"; exit 1; }
    echo "the writers in $check match the sources"; exit 0
fi
tmp=$(mktemp -d); inputs > "$tmp/inputs"
# -mno-ms-bitfields: structures as gcc has them. Frames of 4 KiB and more would call a function that checks the stack.
flags="--target=aarch64-pc-windows-msvc -std=gnu2x -O2 -g -gcodeview -ffreestanding -nostdlibinc -isystem km -DWVD_KERNEL -mno-ms-bitfields
 -fno-stack-protector -mno-outline-atomics -fno-strict-aliasing -mgeneral-regs-only -mno-incremental-linker-compatible
 -fdebug-compilation-dir=. -gno-codeview-command-line"          # no time, and nothing of where it was built, in the objects
for i in f2/*.c e4/*.c shim/shim.c vol*.c km/km.c; do
    d=$(dirname $i); case $i in vol_ext4.c) d=e4;; [vsk]*) d=f2;; esac
    o=$d-$(basename $i .c).obj
    clang $flags -Xclang -object-file-name=$o -w -Ishim -I"$core" -I. -I$d -c -o "$out/$o" $i 2>"$tmp/log" || { echo "== $i"; grep -m8 error: "$tmp/log"; bad=1; }
done
[ -z "$bad" ] || exit 1
clang --target=aarch64-pc-windows-msvc -mno-incremental-linker-compatible -c -o "$out/km-utf8data.obj" km/utf8data.S
llvm-nm --undefined-only "$out"/*.obj | awk 'NF==2{print $2}' | sort -u > "$tmp/need"; llvm-nm --defined-only "$out"/*.obj | awk 'NF==3{print $3}' | sort -u > "$tmp/have"
echo "from outside:" $(comm -23 "$tmp/need" "$tmp/have")
inputs | cmp -s - "$tmp/inputs" || { echo "the sources changed while they were compiled: no manifest"; exit 1; }
{ echo "# made by fs/mkkm.sh"; echo "compiler $(clang --version | head -n1)"; cat "$tmp/inputs"; outputs "$out"; } > "$out/manifest.txt"
