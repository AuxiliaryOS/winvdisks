#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# make_winpe.sh PE.iso PAYLOAD OUT.img [DEBUG.reg KDNET.dll]
# Make a WinPE boot disk (GPT, one FAT32 partition) from an ARM64 PE ISO, put PAYLOAD into boot.wim as \wvd and
# start its test.cmd instead of the shell of the PE, with test signing on. It restarts the device ten minutes after
# the test, or twenty minutes after the start if the test hangs, as nobody may be there to do it; with cut.txt in PAYLOAD
# much later, as somebody cuts the power then.
# The .cmd files of PAYLOAD and run.cmd may have either kind of line end: cmd needs CR LF, and the copies that go into the image
# get that. No file of PAYLOAD or of the tree is written to.
# DEBUG.reg is merged into the BCD: the kernel debugger settings. It holds the debug key, so it is not in the tree.
# KDNET.dll is kdnet.dll of the same Windows build, for a PE that has it stripped: without it there is no network
# debugging at all, and no message says so.
# Needs root for the loop devices, wimlib, hivexregedit and dosfstools.
set -euo pipefail
src=$(realpath "$1"); payload=$(realpath "$2"); out=$3; debug=${4:-}; kdnet=${5:-}
here=$(dirname "$(realpath "$0")")     # run.cmd, winpeshl-run.ini and winpe.reg are next to this
f=$here/winpeshl-run.ini
[ -s "$f" ] && ! grep -qv $'\r$' "$f" || { echo "make_winpe: $f is not there with CR LF line ends" >&2; exit 1; }
work=$(mktemp -d "$(dirname "$(realpath -m "$out")")/make.XXXXXX")
to=
cleanup() {
    mountpoint -q "$work/in" && umount "$work/in"
    mountpoint -q "$work/to" && umount "$work/to"
    [ -z "$to" ] || losetup -d "$to"
    rm -rf "$work"
}
trap cleanup EXIT
mkdir "$work/in" "$work/to" "$work/add"
# The payload as it goes into the image. The batch files in it get exactly one CR before each LF; nothing else may differ.
cp -r "$payload" "$work/add/wvd"
for f in "$payload"/*.cmd "$here/run.cmd"; do
    s=$work/add/wvd/$(basename "$f")
    rm -f "$s"          # a link would be written through
    sed -z 's/\r*\n/\r\n/g' "$f" > "$s"
    cmp -s <(tr -d '\r' < "$f") <(tr -d '\r' < "$s") || { echo "make_winpe: the copy of $f differs in more than line ends" >&2; exit 1; }
    [ -s "$s" ] && ! grep -qv $'\r$' "$s" || { echo "make_winpe: $f does not get CR LF line ends" >&2; exit 1; }
done
mount -o ro,loop "$src" "$work/in"
rm -f "$out"
truncate -s $(($(du -sm "$work/in" | cut -f1) + $(du -sm "$payload" | cut -f1) + 100))M "$out"
echo 'type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B' | sfdisk -q --label gpt "$out"
to=$(losetup -fP --show "$out")
mkfs.vfat -F 32 -n WINPE "${to}p1" >/dev/null
mount "${to}p1" "$work/to"
cp -r --no-preserve=mode "$work/in/." "$work/to/"

wim=$(find "$work/to" -iname boot.wim)
cp "$here/winpeshl-run.ini" "$work/add/winpeshl.ini"
index=$(wimlib-imagex info "$wim" | sed -n 's/^Boot Index: *//p')
# Keep storufs off the UFS controller: the test needs no real disk, and without DMA mappings it hangs until bugcheck 0x1D5.
# The filter mask lets the debugger show every debug message without a component.
wimlib-imagex extract "$wim" "$index" /Windows/System32/config/SYSTEM --dest-dir="$work" --no-acls >/dev/null
hivexregedit --merge --prefix 'HKEY_LOCAL_MACHINE\SYSTEM' "$work/SYSTEM" "$here/winpe.reg"
if [ -n "$kdnet" ]; then
    wimlib-imagex update "$wim" "$index" --command="add '$(realpath "$kdnet")' /Windows/System32/kdnet.dll" >/dev/null
fi
if [ -n "$debug" ] && ! wimlib-imagex dir "$wim" "$index" | grep -ix '/Windows/System32/kdnet.dll' >/dev/null; then
    echo "the PE has no kdnet.dll: give one" >&2; exit 1
fi
wimlib-imagex update "$wim" "$index" <<EOF
add '$work/add/wvd' /wvd
add '$work/add/winpeshl.ini' /Windows/System32/winpeshl.ini
add '$work/SYSTEM' /Windows/System32/config/SYSTEM
EOF

# AllowPrereleaseSignatures for the loader entry of WinPE: the one with an NT device (22000002)
bcd=$(find "$work/to" -ipath '*/efi/microsoft/boot/bcd')
hivexregedit --export "$bcd" '\' > "$work/bcd.txt"
entry=$(sed -n 's/^\[\\Objects\\\({[^}]*}\)\\Elements\\22000002\]\r*$/\1/p' "$work/bcd.txt")
[ "$(echo "$entry" | wc -w)" = 1 ]
cat > "$work/bcd.reg" <<EOF
Windows Registry Editor Version 5.00

[\\Objects\\$entry\\Elements\\16000049]
"Element"=hex(3):01
EOF
hivexregedit --merge "$bcd" "$work/bcd.reg"
if [ -n "$debug" ]; then
    printf '\n[\\Objects\\%s\\Elements\\260000a0]\n"Element"=hex(3):01\n' "$entry" >> "$work/bcd.reg"
    hivexregedit --merge "$bcd" "$work/bcd.reg"
    hivexregedit --merge "$bcd" "$debug"
fi
sync
df -h "$work/to" | tail -1
