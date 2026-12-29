# SPDX-License-Identifier: GPL-2.0-or-later
# What f2fs.sh needs: fscrypt, atomic writes, and looking at and changing the metadata of an f2fs image.
import fcntl, hashlib, os, struct, sys, zlib

MAGIC = 0xF2F52010
KEY = bytes(range(64))


def add_key(mount):
    arg = bytearray(struct.pack('<II32sII32x', 2, 0, b'', len(KEY), 0) + KEY)
    f = os.open(mount, os.O_RDONLY)
    fcntl.ioctl(f, 0xC0506617, arg)
    os.close(f)
    return bytes(arg[8:24])


def encrypt_folder(mount, folder):
    ident = add_key(mount)
    os.mkdir(folder)
    f = os.open(folder, os.O_RDONLY)
    fcntl.ioctl(f, 0x800C6613, struct.pack('<BBBB4x16s', 2, 1, 4, 0, ident))
    os.close(f)


def blocks(path):
    # FIEMAP: the physical block of each block of the file, in order
    out = []
    f = os.open(path, os.O_RDONLY)
    start = 0
    while True:
        arg = bytearray(struct.pack('<QQIIII', start, 2**64 - 1 - start, 1, 0, 512, 0) + bytes(56 * 512))
        fcntl.ioctl(f, 0xC020660B, arg)
        count = struct.unpack_from('<I', arg, 20)[0]
        last = False
        for i in range(count):
            logical, physical, length = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
            flags = struct.unpack_from('<I', arg, 32 + 56 * i + 40)[0]
            if not flags & 0x200:       # not inline
                out += [(physical + j) // 4096 for j in range(0, length, 4096)]
            start = logical + length
            last = bool(flags & 1)
        if last or not count:
            break
    os.close(f)
    return out


class Image:
    def __init__(self, path):
        self.f = open(path, 'r+b')
        sb = self.read_at(1024, 3072)
        assert struct.unpack_from('<I', sb)[0] == MAGIC
        self.cp = struct.unpack_from('<I', sb, 76)[0]
        self.main = struct.unpack_from('<I', sb, 92)[0]
        self.payload = struct.unpack_from('<I', sb, 1664)[0]

    def read_at(self, at, n):
        self.f.seek(at)
        return self.f.read(n)

    def block(self, b):
        return self.read_at(b * 4096, 4096)

    def put(self, b, data):
        self.f.seek(b * 4096)
        self.f.write(data)

    def pack(self, start):
        head = self.block(start)
        return struct.unpack_from('<Q', head)[0], struct.unpack_from('<I', head, 136)[0]

    def newer(self):
        # one that was written to its end: its first and last block have the same version
        whole = [s for s in (self.cp, self.cp + 512)
                 if 2 < self.pack(s)[1] <= 512 and self.pack(s + self.pack(s)[1] - 1)[0] == self.pack(s)[0]]
        return max(whole, key=lambda s: self.pack(s)[0])

    def set_cp_flag(self, flag):
        for start in (self.cp, self.cp + 512):
            total = self.pack(start)[1]
            for b in (start, start + total - 1):
                page = bytearray(self.block(b))
                struct.pack_into('<I', page, 132, struct.unpack_from('<I', page, 132)[0] | flag)
                at = struct.unpack_from('<I', page, 164)[0]
                crc = zlib.crc32(page[:at], MAGIC ^ 0xFFFFFFFF) ^ 0xFFFFFFFF
                if at < 4092:
                    crc = zlib.crc32(page[at + 4:], crc ^ 0xFFFFFFFF) ^ 0xFFFFFFFF
                struct.pack_into('<I', page, at, crc)
                self.put(b, page)

    def set_feature(self, feature):
        for at in (1024, 4096 + 1024):
            sb = bytearray(self.read_at(at, 3072))
            struct.pack_into('<I', sb, 2180, struct.unpack_from('<I', sb, 2180)[0] | feature)
            if struct.unpack_from('<I', sb, 2180)[0] & 0x800:
                struct.pack_into('<I', sb, 3068, zlib.crc32(sb[:3068], MAGIC ^ 0xFFFFFFFF) ^ 0xFFFFFFFF)
            self.f.seek(at)
            self.f.write(sb)

    def orphans(self):
        start = self.newer()
        head = self.block(start)
        assert struct.unpack_from('<I', head, 132)[0] & 2, 'no orphans'
        b = start + 1 + self.payload
        page = self.block(b)
        return b, list(struct.unpack_from('<%dI' % struct.unpack_from('<I', page, 4088)[0], page))

    def add_orphans(self, inos):
        b, there = self.orphans()
        page = bytearray(self.block(b))
        there += inos
        struct.pack_into('<%dI' % len(there), page, 0, *there)
        struct.pack_into('<I', page, 4088, len(there))
        self.put(b, page)

    def unmark(self):
        # take the mark of a sync off the nodes that wait after the checkpoint: nodes that were only written back
        head = self.block(self.newer())
        segment = struct.unpack_from('<I', head, 40)[0]
        block = self.main + segment * 512 + struct.unpack_from('<H', head, 70)[0]
        version = struct.unpack_from('<Q', head)[0] & 0xFFFFFFFF
        count = 0
        while True:
            page = bytearray(self.block(block))
            flags, low = struct.unpack_from('<II', page, 4080)     # the footer: flags, low half of cp_ver
            nxt = struct.unpack_from('<I', page, 4092)[0]
            if low != version:
                return count
            struct.pack_into('<I', page, 4080, flags & ~2)
            self.put(block, page)
            count += 1
            block = nxt

    def inode_block(self, ino):
        # the latest copy of the inode: the one of the highest checkpoint version
        best = None
        for b in range(self.main, os.fstat(self.f.fileno()).st_size // 4096):
            foot = self.read_at(b * 4096 + 4072, 20)
            nid, owner = struct.unpack_from('<II', foot)
            if nid == ino and owner == ino:
                version = struct.unpack_from('<Q', foot, 12)[0]
                if best is None or version >= best[0]:
                    best = (version, b)
        return best[1]


def node_block(i, nid):
    # where the newer checkpoint says that the node is: the NAT journal, else the NAT
    start = i.newer()
    head = i.block(start)
    flags, total, first = struct.unpack_from('<III', head, 132)
    if flags & 4:
        journal = i.block(start + first)
    else:
        journal = i.block(start + total - (7 if flags & 0x21 else 4))[3584:]
    for k in range(struct.unpack_from('<H', journal)[0]):
        if struct.unpack_from('<I', journal, 2 + 13 * k)[0] == nid:
            return struct.unpack_from('<I', journal, 2 + 13 * k + 9)[0]
    sit_bytes, nat_bytes = struct.unpack_from('<II', head, 156)
    whole = b''.join(i.block(start + k) for k in range(i.payload + 1))
    at = 196 if flags & 0x400 else 192 if i.payload else 192 + sit_bytes
    index = nid // 455
    second = whole[at + index // 8] >> (7 - index % 8) & 1
    nat = struct.unpack_from('<I', i.read_at(1024, 3072), 84)[0]
    page = i.block(nat + (index // 512 * 2 + second) * 512 + index % 512)
    return struct.unpack_from('<I', page, nid % 455 * 9 + 5)[0]


def forget_lost_parent(i, ino):
    # as a writer leaves a renamed file that does not say that its parent is lost
    b = node_block(i, ino)
    page = bytearray(i.block(b))
    page[2] &= ~2
    seal(i, page)
    i.put(b, page)


def seal(i, page):
    # the sum of an inode that was changed, where it has one
    if page[3] & 0x20 and struct.unpack_from('<H', page, 360)[0] >= 12:
        def crc(data, seed):
            return zlib.crc32(data, seed ^ 0xFFFFFFFF) ^ 0xFFFFFFFF
        c = crc(i.read_at(1024 + 108, 16), 0xFFFFFFFF)
        c = crc(bytes(page[4076:4080]), c)
        c = crc(bytes(page[68:72]), c)
        c = crc(bytes(page[:368]), c)
        c = crc(bytes(4), c)
        struct.pack_into('<I', page, 368, crc(bytes(page[372:]), c))


def superblock(i):
    sb = i.read_at(1024, 3072)
    return {'ssa': struct.unpack_from('<I', sb, 88)[0], 'nat': struct.unpack_from('<I', sb, 84)[0],
            'segments': struct.unpack_from('<I', sb, 68)[0]}


def summary_at(i, block):
    # where the summary entry of a data block is: in the checkpoint for a current segment, else in the summary area
    segment, off = divmod(block - i.main, 512)
    start = i.newer()
    head = i.block(start)
    flags, total, first = struct.unpack_from('<III', head, 132)
    for log in range(3):
        if struct.unpack_from('<I', head, 84 + 4 * log)[0] != segment:
            continue
        if not flags & 4:
            return (start + first + log) * 4096 + off * 7
        at, page = 1014, start + first              # packed behind the two journals
        for k in range(3):
            entries = 512 if head[176 + k] else struct.unpack_from('<H', head, 116 + 2 * k)[0]
            for j in range(entries):
                if at + 7 > 4091:
                    at, page = 0, page + 1
                if k == log and j == off:
                    return page * 4096 + at
                at += 7
        raise ValueError('not in the current summary')
    return (superblock(i)['ssa'] + segment) * 4096 + off * 7


def node_of(i, nid, ino):
    # the block of the latest copy of a node
    best = None
    for b in range(i.main, os.fstat(i.f.fileno()).st_size // 4096):
        foot = i.read_at(b * 4096 + 4072, 20)
        if struct.unpack_from('<II', foot) == (nid, ino):
            version = struct.unpack_from('<Q', foot, 12)[0]
            if best is None or version >= best[0]:
                best = (version, b)
    return best[1]


def spoil(path, what, ino, block, other):
    # block: the first data block of the file ino, as Linux says
    i = Image(path)

    def change(at, data):
        i.f.seek(at)
        i.f.write(data)
    at = summary_at(i, block)
    nid, version, slot = struct.unpack('<IBH', i.read_at(at, 7))
    if what == 'slot':
        change(at, struct.pack('<IBH', nid, version, slot + 1))
    elif what == 'nid':
        change(at, struct.pack('<IBH', other, version, slot))
    elif what == 'version':
        change(at, struct.pack('<IBH', nid, version + 1 & 255, slot))
    elif what == 'checksum':                        # the time of the last change, not the sum of it
        b = i.inode_block(ino)
        change(b * 4096 + 48, bytes([i.block(b)[48] ^ 1]))
    elif what == 'offset':                          # the first direct node says that it is another one
        page = i.block(i.inode_block(ino))
        b = node_of(i, struct.unpack_from('<I', page, 4052)[0], ino)
        change(b * 4096 + 4080, struct.pack('<I', struct.unpack_from('<I', i.block(b), 4080)[0] + 8))


def sit_entry(i, segment, raw=False):
    # the numbers of the blocks that the newer checkpoint has as valid in a segment, and whether it is a current one
    start = i.newer()
    head = i.block(start)
    flags, total, first = struct.unpack_from('<III', head, 132)
    if flags & 4:
        journal = i.block(start + first)[507:]
    else:
        journal = i.block(start + total - (7 if flags & 0x21 else 4) + 2)[3584:]
    entry = None
    for k in range(struct.unpack_from('<H', journal)[0]):
        if struct.unpack_from('<I', journal, 2 + 78 * k)[0] == segment:
            entry = journal[6 + 78 * k:6 + 78 * k + 74]
    if entry is None:
        sb = i.read_at(1024, 3072)
        sit, sit_blocks = struct.unpack_from('<I', sb, 80)[0], struct.unpack_from('<I', sb, 56)[0] // 2 * 512
        sit_bytes, nat_bytes = struct.unpack_from('<II', head, 156)
        whole = b''.join(i.block(start + k) for k in range(i.payload + 1))
        at = 196 + nat_bytes if flags & 0x400 else 4096 if i.payload else 192
        index = segment // 55
        second = whole[at + index // 8] >> (7 - index % 8) & 1
        page = i.block(sit + index + second * sit_blocks)
        entry = page[segment % 55 * 74:segment % 55 * 74 + 74]
    valid = [k for k in range(512) if entry[2 + k // 8] >> (7 - k % 8) & 1]
    current = [struct.unpack_from('<I', head, o + 4 * k)[0] for o in (36, 84) for k in range(3)]
    if raw:
        return struct.unpack_from('<H', entry)[0] >> 10, len(valid), segment in current
    return valid, segment in current


def chain(i):
    # the nodes that were written after the newer checkpoint, from the warm node log on
    head = i.block(i.newer())
    block = i.main + struct.unpack_from('<I', head, 40)[0] * 512 + struct.unpack_from('<H', head, 70)[0]
    version = struct.unpack_from('<Q', head)[0] & 0xFFFFFFFF
    while True:
        page = i.block(block)
        if struct.unpack_from('<I', page, 4084)[0] != version:
            return
        yield block, page
        block = struct.unpack_from('<I', page, 4092)[0]


def place(i, ino, index, orphan_blocks):
    # The block number index of the file ino, synced after the checkpoint, goes into a free place of a segment in which only
    # blocks of an orphan are left, as Linux puts it there when it fills the gaps of segments (SSR).
    target = None
    for block, page in chain(i):
        if struct.unpack_from('<II', page, 4072) == (ino, ino):
            target = block
    page = bytearray(i.block(target))
    extra = struct.unpack_from('<H', page, 360)[0] if page[3] & 0x20 else 0
    at = 360 + extra + 4 * index
    old = struct.unpack_from('<I', page, at)[0]
    orphan = set(orphan_blocks)
    for segment in sorted({(b - i.main) // 512 for b in orphan}):
        valid, current = sit_entry(i, segment)
        base = i.main + segment * 512
        if current or not valid or len(valid) == 512 or not all(base + k in orphan for k in valid):
            continue
        new = base + next(k for k in range(512) if k not in valid)
        i.put(new, i.block(old))
        struct.pack_into('<I', page, at, new)
        seal(i, page)
        i.put(target, page)
        return new, len(valid)
    raise ValueError('no segment of the orphan alone')


def patch(i, ino, offset, value):
    # a field of an inode, and not its checksum
    b = node_block(i, ino)
    page = bytearray(i.block(b))
    struct.pack_into('<I', page, offset, value)
    i.put(b, page)


def redirect(i, ino, logical, block):
    # the pointer of the block number logical of the file ino, which is in its first direct node, says another block
    inode = i.block(node_block(i, ino))
    extra = struct.unpack_from('<H', inode, 360)[0] // 4 if inode[3] & 0x20 else 0
    direct = 923 - extra - (50 if inode[3] & 0x01 else 0)
    b = node_block(i, struct.unpack_from('<I', inode, 4052)[0])
    page = bytearray(i.block(b))
    assert direct <= logical < direct + 1018
    struct.pack_into('<I', page, 4 * (logical - direct), block)
    i.put(b, page)


def full_folder_block():
    # a block of a folder with every slot taken, by names that nobody looks for
    page = bytearray(4096)
    page[:26] = b'\xff' * 26
    page[26] = 0x3F
    for k in range(214):
        struct.pack_into('<IIHB', page, 30 + 11 * k, 1, 3, 8, 1)
        page[30 + 11 * 214 + 8 * k:38 + 11 * 214 + 8 * k] = b'n%07d' % k
    return bytes(page)


def point(i, ino, index, block):
    # a pointer in the inode itself
    b = node_block(i, ino)
    page = bytearray(i.block(b))
    extra = struct.unpack_from('<H', page, 360)[0] if page[3] & 0x20 else 0
    struct.pack_into('<I', page, 360 + extra + 4 * index, block)
    seal(i, page)
    i.put(b, page)


def digest(path):
    return hashlib.sha256(open(path, 'rb').read()).hexdigest()[:16]


if __name__ == '__main__':
    what = sys.argv[1]
    if what == 'key':
        add_key(sys.argv[2])
    elif what == 'newer':           # newer IMAGE head|tail: the bytes of one block of the newer checkpoint
        i = Image(sys.argv[2])
        start = i.newer()
        print('%d:4096' % ((start + (i.pack(start)[1] - 1 if sys.argv[3] == 'tail' else 0)) * 4096))
    elif what == 'flag':            # flag IMAGE VALUE
        Image(sys.argv[2]).set_cp_flag(int(sys.argv[3], 0))
    elif what == 'orphans':         # orphans IMAGE [INO...]: add, then print all
        i = Image(sys.argv[2])
        if sys.argv[3:]:
            i.add_orphans([int(x) for x in sys.argv[3:]])
        print(' '.join(str(x) for x in i.orphans()[1]))
    elif what == 'spoil':           # spoil IMAGE WHAT INO BLOCK OTHER
        spoil(sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6]))
    elif what == 'ssa':             # ssa IMAGE: the bytes of the summary area
        i = Image(sys.argv[2])
        s = superblock(i)
        print('%d:%d' % (s['ssa'] * 4096, (i.main - s['ssa']) * 4096))
    elif what == 'cpflags':         # cpflags IMAGE
        i = Image(sys.argv[2])
        print('%#x' % struct.unpack_from('<I', i.block(i.newer()), 132)[0])
    elif what == 'files':           # files MOUNT: every file with blocks of its own that can be opened to write
        for root, _, names in os.walk(sys.argv[2]):
            for n in names:
                p = os.path.join(root, n)
                if os.path.islink(p) or not os.path.isfile(p) or not os.path.getsize(p):
                    continue
                f = os.open(p, os.O_RDONLY)
                flags = struct.unpack('<I', fcntl.ioctl(f, 0x80086601, b'\0' * 4))[0]
                os.close(f)
                # encrypted, compressed, verity, inline: not for the light reader
                if not flags & (0x800 | 0x4 | 0x100000 | 0x10000000):
                    print(p[len(sys.argv[2]):])
    elif what == 'feature':         # feature IMAGE VALUE
        Image(sys.argv[2]).set_feature(int(sys.argv[3], 0))
    elif what == 'unmark':          # unmark IMAGE: print how many nodes there were
        print(Image(sys.argv[2]).unmark())
    elif what == 'inode':           # inode IMAGE INO: links, parent and advice
        i = Image(sys.argv[2])
        page = i.block(node_block(i, int(sys.argv[3])))
        print(struct.unpack_from('<I', page, 12)[0], struct.unpack_from('<I', page, 84)[0], '%#x' % page[2])
    elif what == 'unlost':          # unlost IMAGE INO
        forget_lost_parent(Image(sys.argv[2]), int(sys.argv[3]))
    elif what == 'place':           # place IMAGE INO INDEX BLOCKS-OF-THE-ORPHAN: print the new block
        print(*place(Image(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), [int(x) for x in open(sys.argv[5])]))
    elif what == 'patch':           # patch IMAGE INO OFFSET VALUE
        patch(Image(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5], 0))
    elif what == 'first':           # first IMAGE INO: the first block that the inode points to
        i = Image(sys.argv[2])
        page = i.block(node_block(i, int(sys.argv[3])))
        extra = struct.unpack_from('<H', page, 360)[0] if page[3] & 0x20 else 0
        print(struct.unpack_from('<I', page, 360 + extra)[0])
    elif what == 'redirect':        # redirect IMAGE INO LOGICAL BLOCK
        redirect(Image(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]))
    elif what == 'fullblock':       # fullblock FILE
        open(sys.argv[2], 'wb').write(full_folder_block())
    elif what == 'pointer':         # pointer IMAGE INO INDEX BLOCK
        point(Image(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]))
    # types IMAGE: segments with valid blocks whose summary on the disk is not of the type that Linux takes for their section,
    # that of its first segment. Without the current logs, whose summaries are in the checkpoint: the writer's own check
    # before each commit (f2fs_tx_check_types) looks at those, too.
    elif what == 'types':
        i = Image(sys.argv[2])
        sb = i.read_at(1024, 3072)
        main, ssa = struct.unpack_from('<I', sb, 68)[0], struct.unpack_from('<I', sb, 88)[0]
        wrong = []
        for s in range(main):
            kind, valid, current = sit_entry(i, s, True)
            per = struct.unpack_from('<I', sb, 24)[0]  # Linux takes the type of the section's first segment for all
            head = sit_entry(i, s // per * per, True)[0]
            if valid and not current and i.block(ssa + s)[4091] != (head >= 3):
                wrong.append('[section %d, first segment %d of type %d; segment %d of type %d, %d blocks, summary %d]' % (
                    s // per, s // per * per, head, s, kind, valid, i.block(ssa + s)[4091]))
        print('%d wrong: %s' % (len(wrong), ' '.join(wrong[:6])))
    elif what == 'empty':           # empty IMAGE: segments without a valid block and without a log, by the SIT
        i = Image(sys.argv[2])
        main = struct.unpack_from('<I', i.read_at(1024, 3072), 68)[0]
        print(sum(1 for s in range(main) if sit_entry(i, s) == ([], False)))
    elif what == 'listed':          # listed IMAGE: the inode numbers on the orphan list of the newer checkpoint, or none
        i = Image(sys.argv[2])
        start = i.newer()
        head = i.block(start)
        listed = []
        if struct.unpack_from('<I', head, 132)[0] & 2:
            for b in range(1 + i.payload, struct.unpack_from('<I', head, 140)[0]):
                page = i.block(start + b)
                listed += struct.unpack_from('<%dI' % struct.unpack_from('<I', page, 4088)[0], page, 0)
        print(' '.join(str(x) for x in listed))
    elif what == 'nodes':           # nodes IMAGE INO: the direct nodes of that file
        i = Image(sys.argv[2])

        def named(nid):             # what an indirect node names
            return [x for x in struct.unpack_from('<1018I', i.block(node_block(i, nid)), 0) if x]

        top = struct.unpack_from('<5I', i.block(node_block(i, int(sys.argv[3]))), 4052)
        direct = sum(1 for x in top[:2] if x)
        direct += sum(len(named(x)) for x in top[2:4] if x)
        direct += sum(len(named(y)) for y in named(top[4])) if top[4] else 0
        print(direct)
    elif what == 'nid':             # nid IMAGE INO K: the block of the node that the inode names in i_nid[K]
        i = Image(sys.argv[2])
        page = i.block(node_block(i, int(sys.argv[3])))
        print(node_block(i, struct.unpack_from('<I', page, 4052 + 4 * int(sys.argv[4]))[0]))
    elif what == 'addr':            # addr IMAGE INO...: where the first block of each is
        i = Image(sys.argv[2])
        for ino in sys.argv[3:]:
            page = i.block(node_block(i, int(ino)))
            extra = struct.unpack_from('<H', page, 360)[0] if page[3] & 0x20 else 0
            print(ino, struct.unpack_from('<I', page, 360 + extra)[0])
    elif what == 'twice':           # twice IMAGE nat|sit: the first entry of that journal is in it once more
        i = Image(sys.argv[2])
        start = i.newer()
        flags, total, first = struct.unpack_from('<III', i.block(start), 132)
        sit = sys.argv[3] == 'sit'
        size = 78 if sit else 13
        if flags & 4:
            at, into = start + first, 507 if sit else 0
        else:
            at, into = start + total - (7 if flags & 0x21 else 4) + (2 if sit else 0), 3584
        page = bytearray(i.block(at))
        count = struct.unpack_from('<H', page, into)[0]
        if not count:
            sys.exit('the journal is empty')
        place = min(count, (507 - 2) // size - 1)   # after the last one, or over it when the journal is full
        page[into + 2 + place * size:into + 2 + (place + 1) * size] = page[into + 2:into + 2 + size]
        struct.pack_into('<H', page, into, place + 1)
        i.put(at, page)
    elif what == 'keeps':           # keeps IMAGE BEFORE: the free segments that are Linux's are there, or no fewer than before
        free, kept = [], 0
        for path in sys.argv[2:4]:
            i = Image(path)
            head = i.block(i.newer())
            sb = i.read_at(1024, 3072)
            per, main = struct.unpack_from('<I', sb, 24)[0], struct.unpack_from('<I', sb, 68)[0]
            if per == 1:
                free.append(struct.unpack_from('<I', head, 32)[0])
            else:                   # as Linux counts it: sections that are free as a whole
                free.append(sum(per for first in range(0, main, per)
                                if all(sit_entry(i, s) == ([], False) for s in range(first, first + per))))
            if not kept:
                kept = max(struct.unpack_from('<I', head, 24)[0], 8 * per) + 2 * per
        if free[0] < min(kept, free[1]):
            sys.exit('%d free segments, %d before, %d are Linux\'s' % (free[0], free[1], kept))
    elif what == 'counts':          # counts IMAGE: free segments, valid and user blocks; the logs' allocation types
        i = Image(sys.argv[2])
        head = i.block(i.newer())
        print('%d free segments, %d of %d blocks, %d reserved, alloc types %s' % (
            struct.unpack_from('<I', head, 32)[0], struct.unpack_from('<Q', head, 16)[0],
            struct.unpack_from('<Q', head, 8)[0], struct.unpack_from('<I', head, 24)[0],
            ''.join(str(x) for x in head[176:182])))
    elif what == 'point':           # point IMAGE INO OTHER: the first block of INO becomes the inode block of OTHER
        i = Image(sys.argv[2])
        b = i.inode_block(int(sys.argv[3]))
        page = bytearray(i.block(b))
        extra = struct.unpack_from('<H', page, 360)[0] if page[3] & 0x20 else 0
        struct.pack_into('<I', page, 360 + extra, i.inode_block(int(sys.argv[4])))
        i.put(b, page)
    else:
        sys.exit('?')
