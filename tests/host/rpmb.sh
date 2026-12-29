#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# rpmb.sh: what drivers/wvdufs/rpmb.c lets through to the RPMB of the UFS. Needs external/winufs.
set -eu
top=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -r "$work"' EXIT
gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -fsanitize=address,undefined -fshort-wchar \
    -I "$top/tests/host/wdk" -I "$top/external/winufs/src" -o "$work/rpmb_t" \
    "$top/tests/host/rpmb_t.c" "$top/drivers/wvdufs/rpmb.c" "$top/external/winufs/src/uke_ufs_codec.c"
"$work/rpmb_t"
