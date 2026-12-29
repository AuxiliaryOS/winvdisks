#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make test images with qemu-img, and the content QEMU reads from them.

usage: make_fixtures.py OUTDIR

Writes images, NAME.ref files (see ref_load in wvdtest.c) and list.txt, which run.ps1 reads:
  check NAME [FORMAT]  |  fail NAME ERROR TEXT
"""
import os, random, shutil, struct, subprocess, sys

out = os.path.abspath(sys.argv[1])
os.makedirs(out, exist_ok=True)
os.chdir(out)
rnd = random.Random(20261226)
cases = []
CHUNK = 65536
MIB = 1 << 20


def qemu(*args, ok=(0,)):
    p = subprocess.run(["qemu-img", *args], capture_output=True, text=True)
    if p.returncode not in ok:
        sys.exit(f"qemu-img {' '.join(args)}: {p.stderr}")


def make_raw(path, size, extents, seed=0):
    r = random.Random(seed)
    with open(path, "wb") as f:
        f.truncate(size)
        for off, length in extents:
            length = min(length, size - off)
            f.seek(off)
            kind = r.randrange(3)
            if kind == 0:
                f.write(r.randbytes(length))
            elif kind == 1:                 # compresses well, but every sector differs
                f.write(b"".join(struct.pack("<QQ", off + i, seed) * 32 for i in range(0, length, 512))[:length])
            else:
                f.write((r.randbytes(700) + bytes(3000)) * (length // 3700 + 1))
                f.truncate(max(size, f.tell()))
                f.truncate(size)


def spread(size, count, seed):
    r = random.Random(seed)
    e = [(0, 70000), (size - 40960, 40960)]
    for _ in range(count):
        e.append((r.randrange(size // 512 - 1) * 512, r.choice([512, 4096, 65536, 200704, 1050624])))
    return e


def write_ref(name, raw):
    size = os.path.getsize(raw)
    pieces = []
    with open(raw, "rb") as f:
        at = 0
        while at < size:
            try:
                at = os.lseek(f.fileno(), at, os.SEEK_DATA) // CHUNK * CHUNK
            except OSError:                 # only a hole is left
                break
            f.seek(at)
            d = f.read(CHUNK)
            if d.strip(b"\0"):
                pieces.append((at, d.ljust(CHUNK, b"\0")))
            at += CHUNK
    with open(name + ".ref", "wb") as f:
        f.write(b"WVDREF1\0" + struct.pack("<QQ", size, len(pieces)))
        for off, d in pieces:
            f.write(struct.pack("<Q", off) + d)


def add(name, fmt, named=None, reference=None):
    """The image NAME is done: note what QEMU reads from it (or from reference)."""
    qemu("convert", "-f", fmt, "-O", "raw", "-S", "4k", reference or name, "tmp.raw")
    write_ref(name, "tmp.raw")
    os.remove("tmp.raw")
    cases.append(f"check {name} {named or ''}".strip())


def convert(name, fmt, src, *opts):
    qemu("convert", "-f", "raw", "-O", fmt, *opts, src, name)
    add(name, fmt)


# ---- plain contents ----
make_raw("a.img", 100 * MIB, spread(100 * MIB, 40, 1), 1)
make_raw("odd.img", 20 * MIB + 7 * 512, spread(20 * MIB + 7 * 512, 15, 2), 2)
make_raw("big.img", 9 << 30, spread(9 << 30, 20, 3) + [((4 << 30) - 4096, 8192), ((8 << 30) - 4096, 8192)], 3)

shutil.copy("odd.img", "raw.img")
add("raw.img", "raw", "raw")
with open("rawtail.img", "wb") as f:
    f.write(random.Random(9).randbytes(100000))
add("rawtail.img", "raw", "raw")

# ---- vhd ----
convert("dyn.vhd", "vpc", "a.img", "-o", "subformat=dynamic")
convert("dynsize.vhd", "vpc", "odd.img", "-o", "subformat=dynamic,force_size=on")
convert("fixed.vhd", "vpc", "odd.img", "-o", "subformat=fixed,force_size=on")
convert("big.vhd", "vpc", "big.img", "-o", "subformat=dynamic,force_size=on")

# The footer is gone: its copy at the start serves.
shutil.copy("dyn.vhd", "nofooter.vhd")
with open("nofooter.vhd", "r+b") as f:
    f.seek(-512, 2)
    f.write(bytes(512))
add("nofooter.vhd", "vpc", reference="dyn.vhd")

# A disk whose user wrote another format's header into sector 0 must not be taken for that format.
shutil.copy("fixed.vhd", "planted.vhd")
with open("planted.vhd", "r+b") as f:
    with open("dyn.vhd", "rb") as g:
        f.write(g.read(512))
add("planted.vhd", "raw", reference=None)
cases.pop()
d = open("planted.vhd", "rb").read()[:-512]
open("tmp2.raw", "wb").write(d)
write_ref("planted.vhd", "tmp2.raw")
os.remove("tmp2.raw")
cases.append("check planted.vhd")
qemu("create", "-q", "-f", "qcow2", "tiny.qcow2", "1M")
shutil.copy("fixed.vhd", "twofaced.vhd")
with open("twofaced.vhd", "r+b") as f:
    f.write(open("tiny.qcow2", "rb").read(512))
cases.append("fail twofaced.vhd more than one format or partition matches")
cases.append("fail odd.img unknown image format")

# ---- vhdx ----
convert("dyn.vhdx", "vhdx", "a.img", "-o", "subformat=dynamic,block_size=1M")
convert("dyn32.vhdx", "vhdx", "odd.img", "-o", "subformat=dynamic,block_size=32M")
convert("fixed.vhdx", "vhdx", "odd.img", "-o", "subformat=fixed,block_size=8M")
convert("big.vhdx", "vhdx", "big.img", "-o", "subformat=dynamic,block_size=1M")  # crosses two bitmap entries


def crc32c(data, crc=0):
    crc ^= 0xFFFFFFFF
    for b in data:
        crc = (crc >> 8) ^ CRC[(crc ^ b) & 255]
    return crc ^ 0xFFFFFFFF


CRC = []
for i in range(256):
    c = i
    for _ in range(8):
        c = (c >> 1) ^ (0x82F63B78 if c & 1 else 0)
    CRC.append(c)

GUID_BAT = bytes.fromhex("6677c22d23f600429d64115e9bfd4a08")


def log_entry(guid, seq, tail, descs, size):
    """descs: (file offset, 4096 bytes) or (file offset, length of zeros)"""
    d, data = b"", b""
    for off, what in descs:
        if isinstance(what, int):
            d += struct.pack("<4sIQQQ", b"zero", 0, what, off, seq)
        else:
            d += struct.pack("<4s4s8sQQ", b"desc", what[-4:], what[:8], off, seq)
            data += struct.pack("<4sI", b"data", seq >> 32) + what[8:-4] + struct.pack("<I", seq & 0xFFFFFFFF)
    head = (64 + len(d) + 4095) // 4096 * 4096
    h = struct.pack("<4sIIIQII16sQQ", b"loge", 0, head + len(data), tail, seq, len(descs), 0, guid, size, size)
    e = bytearray((h + d).ljust(head, b"\0") + data)
    e[4:8] = struct.pack("<I", crc32c(e))
    return bytes(e)


def dirty(name, src, build):
    """
    Copy src and give it a log. build returns (position in the log, entry) pairs, and the descriptors to
    apply in order, or None to have QEMU replay the log. QEMU 11.1.4 cannot replay every valid log: it
    misreads entries with more than 126 descriptors, and picks the wrong run when one wraps around.
    """
    img = bytearray(open(src, "rb").read())
    heads = [img[o:o + 4096] for o in (65536, 131072)]
    cur = max((0, 1), key=lambda i: struct.unpack_from("<Q", heads[i], 8)[0])
    h = bytearray(heads[cur])
    log_size, log_off = struct.unpack_from("<IQ", h, 68)
    guid = bytes(range(1, 17))
    h[8:16] = struct.pack("<Q", struct.unpack_from("<Q", h, 8)[0] + 1)
    h[48:64] = guid
    h[4:8] = bytes(4)
    h[4:8] = struct.pack("<I", crc32c(h))
    at = (131072, 65536)[cur]
    img[at:at + 4096] = h
    n = struct.unpack_from("<I", img, 0x30008)[0]
    for i in range(n):
        e = img[0x30010 + i * 32:0x30030 + i * 32]
        if e[:16] == GUID_BAT:
            bat = struct.unpack_from("<Q", e, 16)[0]
    sector = bytes(img[bat:bat + 4096])
    blocks = [struct.unpack_from("<Q", sector, i * 8)[0] for i in range(512)]
    payload = [b >> 20 << 20 for b in blocks if b & 7 == 6]
    img[bat:bat + 4096] = bytes(4096)           # only the log knows these blocks now
    clean = bytearray(img)
    entries, live = build(guid, len(img), bat, sector, payload, log_size)
    for pos, entry in entries:
        for i in range(0, len(entry), 4096):
            p = log_off + (pos + i) % log_size
            img[p:p + 4096] = entry[i:i + 4096]
    open(name, "wb").write(img)
    if live is None:
        shutil.copy(name, "tmp.vhdx")
        qemu("check", "-q", "-r", "all", "tmp.vhdx", ok=(0, 2, 3))
    else:
        h[48:64] = bytes(16)
        h[4:8] = bytes(4)
        h[4:8] = struct.pack("<I", crc32c(h))
        clean[at:at + 4096] = h
        for off, what in live:
            what = bytes(what) if isinstance(what, int) else what
            clean[off:off + len(what)] = what
        open("tmp.vhdx", "wb").write(clean)
    add(name, "vhdx", reference="tmp.vhdx")
    os.remove("tmp.vhdx")


def simple(guid, size, bat, sector, payload, log_size):
    wrong = bytes(4096)
    e1 = log_entry(guid, 100, 8192, [(bat, wrong)], size)
    e2 = log_entry(guid, 101, 8192, [(bat, sector)], size)
    return [(8192, e1), (8192 + len(e1), e2)], None


def tricky(guid, size, bat, sector, payload, log_size):
    r = random.Random(5)
    # An old run, then the live one, which wraps around the end; its last entry is torn.
    old = log_entry(guid, 7, 40960, [(bat, bytes(4096))], size)
    da = [(bat, sector), (payload[0] + 8192, 12288)]
    db = [(payload[1] + 4096 * i, r.randbytes(4096)) for i in range(150)]
    dc = [(payload[1] + 4096, r.randbytes(4096))]
    a = log_entry(guid, (1 << 32) - 1, log_size - 8192, da, size)
    b = log_entry(guid, 1 << 32, log_size - 8192, db, size)
    c = log_entry(guid, (1 << 32) + 1, log_size - 8192, dc, size)
    torn = log_entry(guid, (1 << 32) + 2, log_size - 8192, [(bat, bytes(4096))], size)
    torn = torn[:5000] + b"\x55" + torn[5001:]
    pos = [log_size - 8192]
    for e in (a, b, c):
        pos.append(pos[-1] + len(e))
    return [(pos[3] % log_size + 65536, old), (pos[0], a), (pos[1], b), (pos[2], c), (pos[3], torn)], da + db + dc


dirty("log.vhdx", "dyn.vhdx", simple)
dirty("logwrap.vhdx", "dyn.vhdx", tricky)

# ---- qcow2 ----
convert("v3.qcow2", "qcow2", "a.img")
convert("v2.qcow2", "qcow2", "a.img", "-o", "compat=0.10")
convert("c512.qcow2", "qcow2", "odd.img", "-o", "cluster_size=512")
convert("c2m.qcow2", "qcow2", "odd.img", "-o", "cluster_size=2M")
convert("zlib.qcow2", "qcow2", "a.img", "-c")
convert("zlib512.qcow2", "qcow2", "odd.img", "-c", "-o", "cluster_size=512")
convert("zlib2m.qcow2", "qcow2", "odd.img", "-c", "-o", "cluster_size=2M")
convert("zstd.qcow2", "qcow2", "a.img", "-c", "-o", "compression_type=zstd")
convert("zstd2m.qcow2", "qcow2", "odd.img", "-c", "-o", "compression_type=zstd,cluster_size=2M")
convert("big.qcow2", "qcow2", "big.img")
convert("prealloc.qcow2", "qcow2", "odd.img", "-o", "preallocation=metadata")
convert("extl2.qcow2", "qcow2", "odd.img", "-o", "extended_l2=on")
cases[-1] = "fail extl2.qcow2 unsupported image feature"
qemu("create", "-q", "-f", "qcow2", "--object", "secret,id=s,data=x", "-o",
     "encrypt.format=luks,encrypt.key-secret=s,encrypt.iter-time=10", "luks.qcow2", "8M")
cases.append("fail luks.qcow2 unsupported image feature")

# chain: raw <- compressed <- overlay, each larger than the one below
base = 20 * MIB + 7 * 512
qemu("create", "-q", "-f", "qcow2", "-b", "odd.img", "-F", "raw", "mid.qcow2", "30M")
qemu("create", "-q", "-f", "qcow2", "-b", "mid.qcow2", "-F", "qcow2", "-o", "cluster_size=4k", "top.qcow2", "40M")


def qemu_io(image, *cmds):
    args = [x for c in cmds for x in ("-c", c)]
    p = subprocess.run(["qemu-io", "-f", "qcow2", *args, image], capture_output=True, text=True)
    if p.returncode or "failed" in p.stdout + p.stderr:
        sys.exit(f"qemu-io {image}: {p.stdout}{p.stderr}")


qemu_io("mid.qcow2", "write -P 0x11 1M 300k", "write -z 3M 1M", "write -P 0x12 25M 70k", f"write -P 0x13 {base - 1024} 4k")
qemu_io("top.qcow2", "write -P 0x21 1100k 12k", "write -z 5M 64k", "write -P 0x22 35M 5k", "write -P 0x23 3500k 512")
add("mid.qcow2", "qcow2")
add("top.qcow2", "qcow2")
qemu("create", "-q", "-u", "-f", "qcow2", "-b", "missing.img", "-F", "raw", "orphan.qcow2", "8M")
cases.append("fail orphan.qcow2 parent image cannot be opened")
for n, b in (("loop.qcow2", "loop2.qcow2"), ("loop2.qcow2", "loop.qcow2")):
    qemu("create", "-q", "-u", "-f", "qcow2", "-b", b, "-F", "qcow2", n, "8M")
cases.append("fail loop.qcow2 unsupported image feature")

for n in ("a.img", "big.img", "tiny.qcow2", "extl2.qcow2.ref"):
    os.remove(n)
with open("list.txt", "w", newline="\n") as f:
    f.write("\n".join(cases) + "\n")
print(len(cases), "cases")
