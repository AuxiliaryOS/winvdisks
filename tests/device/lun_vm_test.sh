#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# lun_vm_test.sh PE.iso PAYLOAD DIR [SECONDS]: luntest.cmd in WinPE, in QEMU with KVM. Hidden LUNs: what Windows still sees of them,
# and what drivers read through \Device\AuxUfsDisk%u, compared with the disks themselves.
# PAYLOAD: wvdhide.sys .inf .cat, lunprobe.sys, cert.reg, disksum.exe, kdlog.exe. VIOSCSI: the folder of vioscsi.inf. CPUS: for taskset.
# Needs root for loop devices. DIR has to be new or empty. Exit 1: failed, 2: no result.
set -euo pipefail
here=$(dirname "$(realpath "$0")"); iso=$(realpath "$1"); pay=$(realpath "$2"); vio=$(realpath "${VIOSCSI:?}")
mkdir -p "$3"; cd "$3"; limit=${4:-300}
[ -z "$(ls -A)" ] || { echo "$3 is not empty" >&2; exit 1; }
mkdir -p payload m
cp "$pay"/{wvdhide.sys,wvdhide.inf,wvdhide.cat,lunprobe.sys,cert.reg,disksum.exe,kdlog.exe} "$vio"/vioscsi.{sys,inf,cat} payload/
cp "$here/luntest.cmd" payload/test.cmd
out=wvd-out-$(date +%m%d%H%M%S)$RANDOM.txt; printf '%s\r\n' "$out" > payload/outname.txt
bash "$here/make_winpe.sh" "$iso" payload pe.img 2>&1 | tail -1

truncate -s 210M out.raw
printf 'size=200M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' | sfdisk -q --label gpt out.raw
loop=; cleanup() { mountpoint -q m && umount m; [ -z "$loop" ] || losetup -d "$loop"; }; trap cleanup EXIT
loop=$(losetup -fP --show out.raw); udevadm settle
mkfs.vfat -n WVDOUT ${loop}p1 >/dev/null
mount ${loop}p1 m; : > m/$out; umount m; losetup -d "$loop"; loop=

# As on a tablet: 4096-byte sectors, Android's types, sizes below the MiB that is read at once, and one FAT partition, which Windows
# would give a volume. Random contents, so that no two places are alike.
for n in 1 2 3; do
    head -c $((48 * 1048576)) /dev/urandom > lun$n.raw
    loop=$(losetup -b 4096 -f --show lun$n.raw)
    {
        echo 'label: gpt'
        echo 'size=8K, type=2C86E742-745E-4FDD-BFD8-B6A7AC638772, name=ssd'
        echo 'size=4M, type=DEA0BA2C-CBDD-4805-B4F9-F428251C3E98, name=xbl_a'
        echo 'size=20M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=modem_a'
        [ $n = 1 ] || echo 'size=1028K, type=97D7B011-54DA-4835-B3C4-917AD6E73D74, name=vendor_boot_b'
    } | sfdisk -q --wipe never "$loop"
    losetup -d "$loop"; loop=
    python3 -I - lun$n.raw $n >> expected.txt <<'EOF'
import struct, sys, zlib
d = open(sys.argv[1], 'rb').read()
S = 4096
h = d[S:2 * S]
at, count, size = struct.unpack_from('<QII', h, 72)
parts = [d[at * S + i * size:][:size] for i in range(count)]
parts = [p for p in parts if any(p[:16])]
print('lun', sys.argv[2], len(parts), S, len(d))
for i, p in enumerate(parts, 1):
    first, last = struct.unpack_from('<QQ', p, 32)
    body = d[first * S:(last + 1) * S]
    name = p[56:128].decode('utf-16-le').rstrip('\0')
    print('part', sys.argv[2], i, first * S, len(body), '%08x' % zlib.crc32(body[:1 << 20]), name)
EOF
done
# The first table of 2 has good sums, but its second partition starts inside the first one.
python3 -I - <<'EOF'
import struct, zlib
S = 4096
with open('lun2.raw', 'r+b') as f:
    d = bytearray(f.read(8 * S))
    at, count, size = struct.unpack_from('<QII', d, S + 72)
    one, two = at * S, at * S + size
    d[two + 32:two + 40] = d[one + 40:one + 48]
    struct.pack_into('<I', d, S + 88, zlib.crc32(d[one:one + count * size]))
    d[S + 16:S + 20] = bytes(4)
    struct.pack_into('<I', d, S + 16, zlib.crc32(d[S:S + struct.unpack_from('<I', d, S + 12)[0]]))
    f.seek(0)
    f.write(d)
EOF
for s in 1 $((48 * 256 - 1)); do dd if=/dev/zero of=lun3.raw bs=4096 seek=$s count=1 conv=notrunc status=none; done
sha256sum lun?.raw > before.sha256

disks=()
for n in 1 2 3; do
    disks+=(-drive "if=none,id=lun$n,format=raw,file=lun$n.raw,cache=writeback" -device
            "scsi-hd,bus=scsi.0,lun=$n,drive=lun$n,vendor=ClassFun,product=UFS LUN,serial=lun$n,logical_block_size=4096,physical_block_size=4096")
done
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
taskset -c "${CPUS:-0-3}" qemu-system-aarch64 -name winvdisks-luntest -M virt,gic-version=host,highmem=on -cpu host -accel kvm -smp 4 -m 3G \
    -smbios "type=4,manufacturer=Qualcomm,version=winvdisks test" \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.fd -drive if=pflash,format=raw,file=vars.fd \
    -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
    -drive if=none,id=pe,format=raw,file=pe.img,snapshot=on -device virtio-blk-pci,drive=pe,bootindex=1 \
    -drive if=none,id=out,format=raw,file=out.raw,cache=writeback -device nvme,drive=out,serial=wvdout \
    -device virtio-scsi-pci,id=scsi "${disks[@]}" -serial file:serial.txt -monitor unix:mon,server,nowait &
q=$!; n=0; SECONDS=0
while kill -0 $q 2>/dev/null && [ $SECONDS -lt $limit ]; do
    sleep 2; n=$(((n + 1) % 40)); echo "screendump screen-$(printf %02d $n).ppm" | timeout 5 socat - unix-connect:mon >/dev/null 2>&1 || true
done
[ $SECONDS -lt $limit ] || echo "TIME IS UP"
kill $q 2>/dev/null || true; wait $q 2>/dev/null || true; echo "ended after $SECONDS s"

loop=$(losetup -fP --show out.raw); udevadm settle
mount -o ro ${loop}p1 m; iconv -f GBK -t UTF-8 -c m/$out | tr -d '\r' > out.txt || true; umount m; losetup -d "$loop"; loop=
sha256sum -c --quiet before.sha256 > changed.txt 2>&1 || true
python3 -I - <<'EOF'
import re, sys
out = open('out.txt', errors='replace').read()
ok = bad = 0
def check(name, good, what=''):
    global ok, bad
    ok, bad = ok + bool(good), bad + (not good)
    print(('ok ' if good else 'FAIL ') + name + ('' if good else ': ' + str(what)))
def look(name):
    m = re.search(r'^-- %s$(.*?)^-- %s done$' % (name, name), out, re.M | re.S)
    t = m.group(1) if m else ''
    n = {k: int(v) for k, v in re.findall(r'^(interfaces|opened|refused|other) (\d+)$', t, re.M)}
    n['diskpart'] = len(re.findall(r'^\s+\S+ \d+\s+\S+\s+\d+ [KMGT]?B', t, re.M))
    n['volumes'] = len(re.findall(r'Volume\{', t))
    n['filter'] = len(re.findall(r'^\s+\S*\s*wvdhide\s*$', t, re.M))
    n['present'] = len(set(re.findall(r'SCSI\\Disk&Ven_ClassFun&Prod_UFS_LUN\\\S+', t)))
    return n
want, name = {}, None
for l in open('expected.txt'):
    w = l.split()
    want.setdefault(w[1], []).append(w[2:])
before, after, again = look('before'), look('after'), look('again')
if after.get('present') != 3 or before.get('present') or 'interfaces' not in before:
    print('ENVIRONMENT: the stand-in disks did not come, or too early: no result', before, after)
    sys.exit(2)
check('finished', re.search(r'^END flush 0', out, re.M) and 'RESULT done' in out, 'no end')
# Of the three only the third is one more disk. It has no table, and so no volume.
for name, now in ('after', after), ('again', again):
    check(name + '-interfaces', now.get('interfaces') == before['interfaces'] + 1, (before, now))
    check(name + '-opened', now.get('opened') == before['opened'] + 1 and now.get('refused') == 2 and now.get('other') == 0, now)
    check(name + '-diskpart', before['diskpart'] and now['diskpart'] == before['diskpart'] + 1, (before, now))
    check(name + '-volumes', now['volumes'] == before['volumes'], (before, now))
    check(name + '-filter', now['filter'] == 3 and now['present'] == 3, now)
state = dict(re.findall(r'^\s+(Lun\d?)\s+REG_SZ\s+(.*)$', out, re.M))
check('state', state == {'Lun0': 'hidden', 'Lun1': 'hidden', 'Lun': 'visible: partitions not read'}, state)
runs = re.split(r'^PROBE .*$|^AGAIN .*$', out, flags=re.M)[1:]
check('two-probes', len(runs) == 2, len(runs))
for i, t in enumerate(runs, 1):
    luns = {}
    for l in t.splitlines():
        w = l.split()
        if w[:1] == ['lun']:
            luns[w[1]] = [[w[3], w[5], w[7]]]
            check('probe%d-pdo-%s' % (i, w[1]), w[9] == 'yes', l)
        elif w[:1] == ['part'] and w[1] in luns:
            luns[w[1]].append(w[2:])
    # The numbers go by the order in which the disks start: each has to be one of the two, and both have to be there.
    got = sorted(luns.values())
    check('probe%d-contents' % i, got == sorted([want['1'], want['2']]), got)
    check('probe%d-no-failure' % i, not re.search(r'^failed ', t, re.M), re.findall(r'^failed .*$', t, re.M))
    check('probe%d-end' % i, re.search(r'^END 2$', t, re.M), 'not two')
    for what, status in ('small', 'c0000023'), ('write', 'c00000a2'), ('number', 'c0000034'):
        got = re.findall(r'^refused \d %s (\w+)$' % what, t, re.M)
        check('probe%d-%s' % (i, what), got == [status] * 2, got)
user = re.search(r'AuxUfsDisk0\\Partition1: open error (\d+)$', out, re.M)
check('user-refused', user and user.group(1) == '5', user and user.group(0))
check('disks-unchanged', not open('changed.txt').read().strip(), 'see changed.txt')
print('RESULT passed=%d failed=%d' % (ok, bad))
print('FAILED' if bad else 'PASSED')
sys.exit(bool(bad))
EOF
