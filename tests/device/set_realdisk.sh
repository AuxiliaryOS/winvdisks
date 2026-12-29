#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# set_realdisk.sh DIR PARTITION-GUID PATH DEBUG.reg KDNET.dll: from DIR/target.raw of make_realdisk.sh make, for one device,
#   DIR/real.raw   the firmware starts Windows from this, in RAM
#   DIR/real.vhdx  the same content, for PATH on that partition: the system disk of the running Windows
# Both are there only if every step here went well. The system says "RESULT done run=..." with the number that this prints.
set -euo pipefail
here=$(dirname "$(realpath "$0")")     # realboot.cmd, real.cmd and winpe.reg are next to this
for f in "$here/realboot.cmd" "$here/real.cmd"; do
    [ -s "$f" ] && ! grep -qv $'\r$' "$f" || { echo "set_realdisk: $f is not there with CR LF line ends" >&2; exit 1; }
done
debug=$(realpath "$4"); kdnet=$(realpath "$5"); cd "$1"
for f in real.raw real.vhdx; do
    [ ! -e $f ] && [ ! -L $f ] || { echo "set_realdisk: $1 has $f already: nothing is made" >&2; exit 1; }
done
# All that is made on the way is in a folder of this run, the only thing that is removed afterwards.
w=$(mktemp -d "$PWD/set_realdisk.XXXXXX")
loop=; cleanup() { mountpoint -q "$w/m" && umount "$w/m"; [ -z "$loop" ] || losetup -d "$loop"; mountpoint -q "$w/m" || rm -rf "${w:?}"; }; trap cleanup EXIT
run=$(date +%m%d%H%M%S)$RANDOM
target=$PWD/target.raw; out=$PWD
cd "$w"
mkdir m r; cp --sparse=always "$target" real.raw.part
loop=$(losetup -fP --show real.raw.part); mount -t ntfs3 "${loop}p2" m
sys=$(find m -ipath 'm/windows/system32' -maxdepth 2); hive=$(find "$sys/config" -maxdepth 1 -iname SYSTEM)
cp "$kdnet" "$sys/kdnet.dll"; rm -rf m/wvd/{offline.cmd,ufs,tmp}
sz() { python3 -c "import sys;print('hex(7):'+','.join('%02x'%b for b in (sys.argv[1].replace('|','\0')+'\0').encode('utf-16le')))" "$1"; }
cat > r/sys.reg <<EOF
Windows Registry Editor Version 5.00

[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\winvdisks\\Parameters\\Boot]
"Disk"=$(sz "partition=$2|path=$3|format=vhdx|writable|")
EOF
cp "$hive" r/SYSTEM; for f in r/sys.reg "$here/winpe.reg"; do hivexregedit --merge --prefix 'HKEY_LOCAL_MACHINE\SYSTEM' r/SYSTEM "$f"; done; cat r/SYSTEM > "$hive"
hivexregedit --export r/SYSTEM '\ControlSet001\Services\wvdufs' | grep -E '^\[|"(Start|Group)"' | head
cp "$here/realboot.cmd" m/wvd/boot.cmd
cp "$here/real.cmd" m/wvd/real.cmd
printf '%s\r\n' "$run" > m/wvd/run.txt
umount m; mount "${loop}p1" m
bcd=m/EFI/Microsoft/Boot/BCD; hivexregedit --export $bcd '\' > r/bcd.txt
entry=$(sed -n 's/^\[\\Objects\\\({[^}]*}\)\\Elements\\22000002\]\r*$/\1/p' r/bcd.txt); [ "$(echo "$entry" | wc -w)" = 1 ]
printf 'Windows Registry Editor Version 5.00\n\n[\\Objects\\%s\\Elements\\260000a0]\n"Element"=hex(3):01\n' "$entry" > r/bcd.reg
hivexregedit --merge $bcd r/bcd.reg; hivexregedit --merge $bcd "$debug"
umount m; losetup -d "$loop"; loop=
qemu-img create -q -f vhdx -o subformat=dynamic,block_size=32M real.vhdx.part 3900M
qemu-img convert -n -f raw -O vhdx -S 0 real.raw.part real.vhdx.part; qemu-img compare -f raw -F vhdx real.raw.part real.vhdx.part
# ln, not mv: it does not replace what has appeared there meanwhile
ln real.raw.part "$out/real.raw"; ln real.vhdx.part "$out/real.vhdx" || { rm -f "$out/real.raw"; exit 1; }
cd "$out"; ls -l real.raw real.vhdx; echo "run=$run"
