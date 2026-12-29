#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# full_boot_test.sh BASE.vhdx DRIVERS DIR [SECONDS]: a whole Windows that has never been started, from its image on the disk that
# wvdhide.sys hides, to the desktop. The machine says that its processor is from Qualcomm, as a tablet does: only then, and in a
# desktop Windows, does partmgr.sys (PmEnforceService) fail the start of a fixed disk whose layout it cannot read. That was the 0x7B
# on the tablet with 1.0.16.0, which had passed every test in virtual machines without this. CPU_MAKER: another name.
# COPY=told: the system is started from a copy of the image with another name, whose registry names the first file, and the firmware
# says which one it is (bootvar.efi of DRIVERS stands for AuxOS). C: has to be the copy, and the first file must not change. COPY=untold:
# the firmware does not say it. That has to fail, or this shows nothing. COPY=bad: what it says has a flag that is not known. Windows
# has to stop then (0x7B), so this fails, too, but neither of the two files may have changed: "VALUE untouched" for both.
# CYCLES=N KIND=r|s: after the report N more starts, each to the desktop, which end with a restart or a shutdown while files are written
# and read (cycle.ps1). The image has to be whole after each. How one has ended is only seen in the next: 11 for ten. SECONDS is for one start.
# BASE: made with "wintool uup build ... --format vhdx", or another format that qemu-img knows; only read. DRIVERS: .inf .sys .cat of
# winvdisks, wvdufs and wvdhide, wvdctl.exe, disksum.exe. WINTOOL: the program, VIOSCSI: the folder of vioscsi.inf, ROOT_CA: the certificate of the CA that the
# drivers' one is from. CPUS, MEM: of the machine. Needs KVM and root.
# The partition is there twice, as on a tablet: encrypted on a write protected disk, and decrypted with another GUID.
# Exit 0: passed, 1: failed, 2: no result.
set -euo pipefail
here=$(dirname "$(realpath "$0")"); base=$(realpath "$1"); drv=$(realpath "$2"); mkdir -p "$3"; cd "$3"; limit=${4:-1500}
[ -z "$(ls -A)" ] || { echo "$3 is not empty" >&2; exit 2; }
tool=$(realpath "${WINTOOL:?}"); vio=$(realpath "${VIOSCSI:?}"); ca=$(realpath "${ROOT_CA:?}"); late=$(realpath "${LATE:-/}")
guid=77766469-736b-4000-9000-0000000000
mib=40960
started=win.vhdx; [ -z "${COPY:-}" ] || started=copy.vhdx
case ${COPY:-} in ''|told|untold|bad) ;; *) echo "COPY is told, untold or bad" >&2; exit 2 ;; esac
mkdir m n look
loop=; nbd=; view=; q=
# Something on the host may look into a new file system for a moment.
let_go() { local t; for t in 1 2 3 4 5 6 7 8 9; do ! mountpoint -q "$1" && return; umount "$1" 2>/dev/null && return; sleep 1; done; umount "$1"; }
cleanup() {
    [ -z "$q" ] || { kill "$q" 2>/dev/null; wait "$q" 2>/dev/null; } || true
    let_go n || true
    let_go esp || true
    [ -z "$nbd" ] || qemu-nbd -d "$nbd" >/dev/null || true
    let_go look || true
    [ -z "$view" ] || losetup -d "$view" || true
    let_go m || true
    [ -z "$loop" ] || losetup -d "$loop" || true
}
trap cleanup EXIT
modprobe nbd max_part=8

# The two disks: 4096-byte sectors, the partition 1 MiB in on the decrypted one. Not on AHCI or NVMe: Windows gives those disks no
# vendor of their own, and the drivers know the decrypted one by its vendor.
truncate -s $((mib + 300))M ud.raw twin.raw
loop=$(losetup -b 4096 -f --show ud.raw)
echo "size=${mib}M, type=linux, uuid=${guid}a4, name=userdata" | sfdisk -q --label gpt "$loop"
losetup -d "$loop"; loop=
loop=$(losetup -b 4096 -f --show twin.raw)
printf 'size=8K, type=2C86E742-745E-4FDD-BFD8-B6A7AC638772, name=ssd\nstart=1024, size=200M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=modem_a\nsize=%sM, type=1B81E7E6-F50D-419B-A739-2AEEF8DA3335, uuid=%s01, name=userdata\n' $mib $guid | sfdisk -q --label gpt "$loop"
losetup -d "$loop"; loop=
# The firmware's partition has a file system on a tablet: without one it is a drive that asks to be formatted.
loop=$(losetup -b 4096 -f --show -o $((1024 * 4096)) --sizelimit $((200 << 20)) twin.raw)
mkfs.vfat -S 4096 -s 1 -F 16 -n MODEM "$loop" >/dev/null
losetup -d "$loop"; loop=
open_disk() { loop=$(losetup -b 4096 -f --show -o 1048576 --sizelimit $((mib * 1048576)) ud.raw) && mount -t f2fs "$loop" m; }
close_disk() { sync -f m && let_go m && losetup -d "$loop" && loop=; }
loop=$(losetup -b 4096 -f --show -o 1048576 --sizelimit $((mib * 1048576)) ud.raw)
mkfs.f2fs -q -f -g android "$loop" >/dev/null
losetup -d "$loop"; loop=
open_disk
mkdir -p m/auxos/disks
image=m/auxos/disks/win.vhdx
case $base in
*.vhdx) cp --sparse=always "$base" $image ;;
*) qemu-img convert -O vhdx -o subformat=dynamic,block_size=2M "$base" $image ;;
esac
wt() { "$tool" image "$1" "$image" "${@:2}" > "wintool-$1.txt" 2>&1 || { echo "ENVIRONMENT: wintool $1 failed"; tail -n 5 "wintool-$1.txt"; exit 2; }; }
mkdir -p pack/vioscsi; cp "$vio"/vioscsi.{inf,sys,cat} pack/vioscsi/
for d in winvdisks wvdufs wvdhide; do
    [ -e "$drv/$d.inf" ] || continue
    mkdir pack/$d; cp "$drv/$d".{inf,sys,cat} pack/$d/
done
# LATE=FOLDER: latereader.sys, .inf and .cat are there. Every shutdown and restart then reads files of C: after the disks that do not
# carry paging have been turned off. That hung with all versions up to 1.0.17.0: then this ends with "it did not shut down".
if [ -n "${LATE:-}" ]; then
    mkdir pack/latereader; cp "$late"/latereader.{inf,sys,cat} pack/latereader/
fi
openssl pkcs7 -inform DER -in "$drv/winvdisks.cat" -print_certs 2>/dev/null | openssl x509 -out cert.pem
# Without its root, Windows takes the package for unsigned, and the first setup puts disk.inf in the place of wvdhide.inf.
"$tool" image add-certificate "$image" "$ca" ROOT > wintool-ca.txt 2>&1
"$tool" image add-certificate "$image" cert.pem TrustedPublisher > wintool-cert.txt 2>&1
wt add-driver pack --recurse
wt set-boot-disk --partition "{${guid}01}" --path /auxos/disks/win.vhdx
cp "$here/full-unattend.xml" unattend.xml
wt set-unattend unattend.xml

# The Windows partition of the image on n
open_image() { # [ro]
    # The number is chosen and taken under the lock that the other scripts on this host use, and is ours only once that has worked.
    local d free= p
    exec 9> /run/winvdisks-nbd.lock
    flock -w 600 9 || { echo "ENVIRONMENT: the nbd lock stays taken"; exit 2; }
    for d in /sys/block/nbd*; do [ -e "$d/pid" ] || { free=/dev/${d##*/}; break; }; done
    [ -n "$free" ] && qemu-nbd ${1:+--read-only} -c "$free" -f vhdx "$image" 9>&- || { echo "ENVIRONMENT: no nbd device"; exit 2; }
    nbd=$free
    flock -u 9
    udevadm settle
    for p in "$nbd"p*; do
        [ "$(blkid -o value -s TYPE "$p")" = ntfs ] || continue
        ntfs-3g ${1:+-o ro} "$p" n && [ -d n/Windows ] && return
        ! mountpoint -q n || umount n
    done
    echo "ENVIRONMENT: no Windows in the image"; exit 2
}
close_image() { let_go n; qemu-nbd -d "$nbd" >/dev/null; nbd=; udevadm settle; }
open_image
mkdir -p n/wvd; cp "$drv"/{wvdctl.exe,disksum.exe} n/wvd/; sed 's/\r*$/\r/' "$here/fullboot.ps1" > n/wvd/fullboot.ps1
if [ -n "${CYCLES:-}" ]; then
    sed 's/\r*$/\r/' "$here/cycle.ps1" > n/wvd/cycle.ps1; printf '%s\r\n' "${KIND:?}" > n/wvd/kind.txt
fi
# PORTABLE=1: the disks stay portable, as vioscsi.sys has them, and partmgr.sys is not as strict with them as on a tablet.
[ -n "${PORTABLE:-}" ] || hivexregedit --merge n/Windows/System32/config/SYSTEM "$here/fixed-disks.reg" ||
    { echo "ENVIRONMENT: the disks could not be made fixed ones"; exit 2; }
# The drivers are signed by a certificate of our own: without this the loader stops with 0xC0000428.
mkdir esp; for p in "$nbd"p*; do [ "$(blkid -o value -s TYPE "$p")" != vfat ] || { mount "$p" esp; break; }; done
bcd=$(find esp -ipath 'esp/efi/microsoft/boot/bcd' | head -n 1)
[ -n "$bcd" ] && "$tool" bcd set "$bcd" '{default}' testsigning on > wintool-bcd.txt 2>&1 && "$tool" bcd enum "$bcd" >> wintool-bcd.txt 2>&1 ||
    { echo "ENVIRONMENT: testsigning is not on"; exit 2; }
printf '%s\r\n' "/auxos/disks/$started" > n/wvd/image.txt
if [ -n "${COPY:-}" ]; then
    bootaa=$(find esp -ipath 'esp/efi/boot/bootaa64.efi' | head -n 1)
    [ -n "$bootaa" ] || { echo "ENVIRONMENT: no bootaa64.efi"; exit 2; }
    cp "$drv/bootvar.efi" "$bootaa"
    [ "$COPY" = untold ] || python3 -I - "${guid}01" "/auxos/disks/$started" "$COPY" > "$(dirname "$(dirname "$bootaa")")/auxboot.bin" <<'EOF'
import struct, sys, uuid
path = sys.argv[2].encode()
flags = 2 if sys.argv[3] == 'bad' else 0                # no driver knows that one
value = b'ABIM' + struct.pack('<HHII16sI', 1, 36, 36 + len(path), flags, uuid.UUID(sys.argv[1]).bytes_le, len(path)) + path
sys.stdout.buffer.write(struct.pack('<I', 6) + value)   # boot service and runtime access: volatile
EOF
fi
let_go esp
close_image
# The registry in the copy goes on naming the first file, as in a copy that somebody has made.
if [ -n "${COPY:-}" ]; then
    cp --sparse=always $image m/auxos/disks/$started
    first=$image; first_sum=$(sha256sum < $first)
    image=m/auxos/disks/$started
fi
close_disk

# The boot manager and the loader read the image through the firmware, which knows no f2fs: they get it from the same file, by a
# second look at that disk. It is only used until Windows has its own drivers. What Windows has written since is not in it, so a
# restart ends QEMU, and the next start has a new look: with the old one the loader would take the registry of before.
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
SECONDS=0; i=0; bad=0; starts=0
while :; do
starts=$((starts + 1))
view=$(losetup -r -b 4096 -f --show -o 1048576 --sizelimit $((mib * 1048576)) ud.raw)
mount -t f2fs -o ro "$view" look
# Windows makes an entry of its own for its boot manager. With that the firmware would not start bootvar.efi any more.
[ -z "${COPY:-}" ] || cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
rm -f mon
taskset -c "${CPUS:-4-7}" qemu-system-aarch64 -name winvdisks-fullboot -M virt,gic-version=host,highmem=on -cpu host -accel kvm -smp 4 \
    -m "${MEM:-5G}" -smbios "type=4,manufacturer=${CPU_MAKER:-Qualcomm},version=winvdisks test" -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd \
    -drive if=pflash,format=raw,file=vars.fd -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
    -drive if=none,id=fw,format=vhdx,file=look/auxos/disks/$started,snapshot=on -device virtio-blk-pci,drive=fw,bootindex=1 \
    -device virtio-scsi-pci,id=scsi \
    -drive if=none,id=twin,format=raw,file=twin.raw,readonly=on -device \
    'scsi-hd,bus=scsi.0,lun=0,drive=twin,vendor=SAMSUNG,product=KLUGG8NHHB,logical_block_size=4096,physical_block_size=4096' \
    -drive if=none,id=ud,format=raw,file=ud.raw,cache=writeback,discard=unmap -device \
    'scsi-hd,bus=scsi.0,lun=6,drive=ud,vendor=ClassFun,product=Android userdata,logical_block_size=4096,physical_block_size=4096' \
    -serial file:serial-$starts.txt -monitor unix:mon,server,nowait &
q=$!
echo "start $starts at $SECONDS s"
until=$((SECONDS + limit))
while kill -0 $q 2>/dev/null && [ $SECONDS -lt $until ]; do
    sleep 5; i=$((i + 1))
    echo "screendump screen-$(printf %03d $i).ppm" | timeout 5 socat - unix-connect:mon >/dev/null 2>&1 || true
    # A stop screen is nearly all one blue: no need to wait for the time to be up.
    f=screen-$(printf %03d $((i - 1))).ppm
    if [ -s "$f" ] && python3 -I - "$f" <<'EOF'
import sys
d = open(sys.argv[1], 'rb').read()[-300000:]
n = len(d) // 3
sys.exit(sum(d[3 * i:3 * i + 3] in (b'\x00\x3c\x92', b'\x00\x78\xd7', b'\x00\x3c\x91') for i in range(n)) < n * 6 // 10)
EOF
    then echo "FAIL: stop screen after $SECONDS s: $f"; bad=1; break; fi
done
echo "ended after $SECONDS s"
# What latereader.sys has said. It is not there yet in a shutdown before its setup.
if [ -n "${LATE:-}" ]; then
    tr -d '\r\0' < serial-$starts.txt | grep '^latereader' | sed 's/^/LATE /' || true
    if tr -d '\r\0' < serial-$starts.txt | grep -q '^latereader .* started'; then
        late_seen=1
        tr -d '\r\0' < serial-$starts.txt | grep -q '^latereader .* ok: read' || { echo "FAIL: start $starts: nothing was read in the shutdown"; bad=1; }
    fi
fi
# Only a machine that has shut itself down is a good one, whatever its report says.
if kill -0 $q 2>/dev/null; then
    [ $bad = 1 ] || echo "FAIL: it did not shut down in $limit s"
    bad=1; kill $q; wait $q 2>/dev/null || true
else
    wait $q || { echo "FAIL: QEMU failed"; bad=1; }
fi
q=
let_go look; losetup -d "$view"; view=
open_disk
# As Windows has left it, before anything is written. A restart may leave entries in the log of the image: they are played back, as
# every reader has to, and that is noted. Anything else is a fault, and the image stays as it is.
if qemu-img check -f vhdx $image > check-$starts.txt 2>&1; then
    echo "VALUE start $starts: the image is whole"
elif grep -q 'log that needs to be replayed' check-$starts.txt; then
    echo "VALUE start $starts: the log of the image is played back"
    qemu-img check -q -r all -f vhdx $image && qemu-img check -q -f vhdx $image || { echo "FAIL: the image is damaged"; exit 1; }
else
    echo "FAIL: the image is damaged: $(tail -n 1 check-$starts.txt)"; exit 1
fi
open_image ro
cp n/wvd/result.txt result.txt 2>/dev/null || true
[ ! -e n/wvd/cycles.txt ] || tr -d '\r' < n/wvd/cycles.txt > cycles.txt
close_image
if [ "${COPY:-}" = bad ]; then
    for f in $first $image; do
        if [ "$(sha256sum < $f)" = "$first_sum" ]; then echo "VALUE untouched $f"; else echo "FAIL: $f has been written"; bad=1; fi
    done
elif [ -n "${COPY:-}" ] && [ "$(sha256sum < $first)" != "$first_sum" ]; then
    echo "FAIL: started from the copy, and the first file has been written"; bad=1
fi
close_disk
[ $bad = 0 ] || break
if grep -q '^END' result.txt 2>/dev/null; then
    done=0; [ ! -e cycles.txt ] || done=$(wc -l < cycles.txt)
    [ "$done" -lt "${CYCLES:-0}" ] || break
fi
# The first setup restarts once or twice. A stop screen that no picture has caught restarts, too, and never gets to the end.
[ $starts -lt $((6 + ${CYCLES:-0})) ] || { echo "FAIL: $starts starts, and no report"; bad=1; break; }
done
[ -z "${LATE:-}" ] || [ -n "${late_seen:-}" ] || { echo "FAIL: latereader.sys has never run"; bad=1; }
[ -s result.txt ] || { echo "FAIL: Windows did not come to the desktop, or gave no report"; echo FAILED; exit 1; }
tr -d '\r' < result.txt > result.lf
grep -E '^(ok|FAIL|VALUE)' result.lf
grep -qx END result.lf && ! grep -q '^FAIL' result.lf || bad=1
grep -q "^VALUE processor '${CPU_MAKER:-Qualcomm}'" result.lf || { echo "FAIL: Windows did not see the processor's maker"; bad=1; }
# Each check once, no more and no less: they are read from the script that makes them.
sed -n "s/^ *check '\([a-z-]*\)'.*/\1/p" "$here/fullboot.ps1" | sort > want.txt
sed -n 's/^ok //p' result.lf | sort > got.txt
diff want.txt got.txt > /dev/null || { echo "FAIL: not every check once: $(diff want.txt got.txt | grep '^[<>]' | tr '\n' ' ')"; bad=1; }
if [ -n "${CYCLES:-}" ]; then
    [ ! -e cycles.txt ] || cat cycles.txt
    [ "$(grep -c '^ok cycle' cycles.txt 2>/dev/null)" = "$CYCLES" ] || { echo "FAIL: not $CYCLES good cycles"; bad=1; }
fi
[ $bad = 0 ] && echo PASSED || echo FAILED
exit $bad
