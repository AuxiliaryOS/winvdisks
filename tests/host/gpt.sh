#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# gpt.sh OUT: core/gpt.c, the partition table reader for hidden disks, on tables with 512 and 4096 bytes per sector, with the
# address and undefined behaviour sanitizers. OUT: a folder for the program. Takes seconds.
set -e
root=$(cd "$(dirname "$0")/../.." && pwd); mkdir -p "$1"; out=$(realpath "$1")
u=$root/external/winufs
gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -std=c11 -Wall -Wextra -Werror -I"$u/include" -I"$u/src" \
    "$root/core/gpt.c" "$root/tests/host/gpt_t.c" "$u/src/uke_ufs_vlun.c" "$u/src/uke_ufs_handoff.c" \
    -o "$out/gpt_t"
"$out/gpt_t"
