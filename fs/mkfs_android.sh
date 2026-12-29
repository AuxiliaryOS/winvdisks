#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mkfs_android.sh FILE: an f2fs with the features and flags of the userdata of a recent Android
mkfs.f2fs -q -O extra_attr,project_quota,inode_checksum,quota,verity,encrypt -C utf8 "$1" || exit 1
python3 - "$1" <<'P'
import struct, sys
f = open(sys.argv[1], 'r+b')
for at in (1024, 5120):                 # both superblocks: s_encoding_flags
    f.seek(at + 2758); e, flags = struct.unpack('<HH', f.read(4)); assert e == 1, e
    f.seek(at + 2758 + 2); f.write(struct.pack('<H', flags | 2))
P
