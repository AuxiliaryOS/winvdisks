#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# build.sh OUT: the host test on Linux, with the address and undefined behaviour sanitizers.
set -e
root=$(cd "$(dirname "$0")/../.." && pwd); writers=$(realpath "${WRITERS:-$root/fs/ov}"); mkdir -p "$1"; cd "$1"
# WRITERS=none: without them, as on Windows; no volume can be changed then, and only what needs none of that works.
none=; [ "${WRITERS:-}" != none ] || none=$root/tests/host/no_writers.c
obj=$(mktemp -d "$PWD/obj.XXXXXX"); trap 'rm -rf "$obj"' EXIT; cd "$obj"       # all objects in here are linked: only those of this build
z="$root/external/zlib"; s="$root/external/zstd/lib"
o="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -DWVD_TESTING -DZ_SOLO -DNO_GZIP -DHAVE_MEMCPY -I$z -I$s"
gcc $o -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-missing-field-initializers -c $(ls "$root"/core/*.c | grep -v plat_km) "$root/tests/host/wvdtest.c" $none
gcc $o -w -fno-sanitize=undefined -include string.h -c "$z/adler32.c" "$z/inffast.c" "$z/inflate.c" "$z/inftrees.c"
gcc $o -w -fno-sanitize=undefined -include "$root/core/zstd_port.h" -DZSTD_LEGACY_SUPPORT=0 -DDEBUGLEVEL=0 -DXXH_NAMESPACE=ZSTD_ -DXXH_NO_STDLIB -DZSTD_DISABLE_ASM \
    -c "$s"/common/{entropy_common,error_private,fse_decompress,xxhash,zstd_common}.c \
    "$s"/decompress/{huf_decompress,zstd_ddict,zstd_decompress,zstd_decompress_block}.c
# The writers of fs/, see mkv.sh; WRITERS: the folder that has them built
[ -n "$none" ] && writers= || writers=$(find "$writers" -name '*.o' ! -name '*vtest*')
gcc -fsanitize=address,undefined *.o $writers -o wvdtest
rm wvdtest.o; ar rcs wvdcore.a *.o $writers      # all but the test itself, for ext4_state.sh and ext4_replay.sh
mv -f wvdtest wvdcore.a ..
