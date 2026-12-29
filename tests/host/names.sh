#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# names.sh WVDTEST DIR: how a new child may name its parent. The driver follows the same names later (parent_folder in
# drivers/winvdisks/source.c), so that no child is made that cannot be attached. Needs mkfs.ext4.
t=$(realpath "$1") || exit 2
mkdir -p "$2" && work=$(mktemp -d "$(realpath "$2")/names.XXXXXX") && cd "$work" || exit 2
trap 'cd / && rm -rf "$work"' EXIT
planned=0 passed=0

# try 0|1 PATH PARENT: is the child made?
try() {
    planned=$((planned + 1))
    "$t" fschild p "$2" "$3" >out 2>&1
    if [ $? = "$1" ] && { [ "$1" = 0 ] || grep -q "parent image cannot be opened" out; }; then
        passed=$((passed + 1))
    else
        echo "FAIL $2 with $3: $(head -n 2 out | tr '\n' ' ')"
    fi
}

truncate -s 512M p && mkfs.ext4 -q -F p || exit 2
for base in base..vhdx a/base.vhdx a/b/..c.vhdx; do
    "$t" -f vhdx fscreate p "/$base" 33554432 512 >/dev/null 2>&1 || { echo "FAIL create $base"; exit 1; }
done
try 0 /one.vhdx base..vhdx
try 0 /a/two.vhdx ../base..vhdx
try 0 a/three.vhdx ../base..vhdx
try 0 a/b/four.vhdx ../../base..vhdx
try 0 /a/five.vhdx base.vhdx
try 0 /six.vhdx a/b/..c.vhdx
try 1 /no.vhdx ../base..vhdx
try 1 /a/no.vhdx ../../base..vhdx
try 1 a/no.vhdx ../../base..vhdx
try 1 /no.vhdx /base..vhdx
try 1 /no.vhdx C:base..vhdx
try 1 /no.vhdx missing.vhdx
try 1 /no.vhdx 'a\base.vhdx'

# More slashes than needed, and "./": the same parent as without them, when the child is made and when it is opened
yes() { planned=$((planned + 1)); if "$@" >out 2>&1; then passed=$((passed + 1)); else echo "FAIL $*: $(head -n 2 out | tr '\n' ' ')"; fi; }
try 0 /a//b///seven.vhdx ../../base..vhdx
try 0 //a/eight.vhdx ./.././base..vhdx
yes "$t" -f vhdx fscrash p /a/b/seven.vhdx q 1 1 true
yes "$t" -f vhdx fscrash p //a///b//seven.vhdx q 1 1 true
yes "$t" -f vhdx fscrash p /a//eight.vhdx q 1 1 true

# No child is made that has more parents than may be opened: 16, or as many as the options say
deep() { planned=$((planned + 1)); if ! "$@" >out 2>&1 && grep -q "unsupported image feature" out; then passed=$((passed + 1)); else echo "FAIL $*: $(head -n 2 out | tr '\n' ' ')"; fi; }
before=base..vhdx
for i in $(seq 16); do yes "$t" fschild p /c$i.vhdx $before; before=c$i.vhdx; done
yes "$t" -f vhdx fscrash p /c16.vhdx q 1 1 true
deep "$t" fschild p /c17.vhdx c16.vhdx
yes env DEPTH=1 "$t" fschild p /d1.vhdx base..vhdx
deep env DEPTH=1 "$t" fschild p /d2.vhdx d1.vhdx
yes sh -c "! debugfs -R 'ls -p /' p 2>/dev/null | grep -E 'c17|d2|wvd-new'"
e2fsck -fn p >out 2>&1 || { echo "FAIL e2fsck"; passed=-1; }
echo "$passed of $planned passed"
[ "$passed" = "$planned" ]
