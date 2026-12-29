#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# hide_boot_test.sh BOOTDIR NEWDRIVERS OLDDRIVERS [SECONDS-PER-START]
# Start Windows from a virtual disk whose image is on a disk with the vendor ClassFun and the product "Android userdata", and take
# that system through the update and the ways back. STANDIN=ahci (default, a disk that is there early), usb-uas (4096-byte
# sectors; NEEDS A FULL WINDOWS in the image, with uaspstor as a boot driver: the unpacked PE does not have it) or usb-bot. WVDGROUP=NAME: see below. Exit 2:
# no result, as the first start, without the new drivers, did not show the stand-in as the drivers need it. BOOTDIR: of make_bootdisk.sh made with OLDDRIVERS; only
# its disk.raw is used, and only read. NEWDRIVERS: wvdhide.sys and winvdisks.sys, signed. OLDDRIVERS: winvdisks.sys of the version before.
# A value that the guest did not report is a failure, never "fine".
# Needs root for loop devices. Exit 1: failed. The files of the run stay in BOOTDIR/hide.*.
set -euo pipefail
here=$(dirname "$(realpath "$0")"); boot=$(realpath "$1"); new=$(realpath "$2"); old=$(realpath "$3"); limit=${4:-3600}
sum() { sha256sum < "$1" | cut -d' ' -f1; }
new_bus=$(sum "$new/winvdisks.sys"); old_bus=$(sum "$old/winvdisks.sys"); new_hide=$(sum "$new/wvdhide.sys")
[ "$new_bus" != "$old_bus" ] || { echo "the old and the new winvdisks.sys are the same file" >&2; exit 1; }
# WINTOOL=PATH: the offline steps are done by "wintool image add-driver" on the image, and NEWDRIVERS and OLDDRIVERS are
# whole driver folders (.inf .sys .cat). Four starts, the last one after "remove-driver" took wvdhide out.
# WINTOOL_LIBS: its libraries, by default the folder that it is in.
tool=; libs=
if [ -n "${WINTOOL:-}" ]; then
    tool=$(realpath "$WINTOOL"); libs=$(realpath "${WINTOOL_LIBS:-$(dirname "$tool")}")
    [ -z "${WVDGROUP:-}" ] || { echo "WINTOOL and WVDGROUP do not go together" >&2; exit 1; }
fi
sector=512
case ${STANDIN:-ahci} in
    ahci) standin=(-device ich9-ahci,id=ahci -device 'ide-hd,bus=ahci.0,drive=ud,model=ClassFun Android userdata');;
    usb-uas) sector=4096
          standin=(-device usb-uas,id=uas -device
                   'scsi-hd,bus=uas.0,drive=ud,vendor=ClassFun,product=Android userdata,logical_block_size=4096,physical_block_size=4096');;
    usb-bot) standin=(-device usb-bot,id=bot -device 'scsi-hd,bus=bot.0,drive=ud,vendor=ClassFun,product=Android userdata');;
    # 4096-byte sectors, there as early as wvdufs' disk: vioscsi is a boot-start miniport of the group "SCSI miniport", too.
    # Windows does not have it: VIOSCSI is the folder with its INF, which wintool puts into the image.
    virtio) sector=4096
          standin=(-device virtio-scsi-pci,id=scsi -device
                   'scsi-hd,bus=scsi.0,drive=ud,vendor=ClassFun,product=Android userdata,logical_block_size=4096,physical_block_size=4096')
          [ -n "$tool" ] && [ -d "${VIOSCSI:-}" ] || { echo "STANDIN=virtio needs WINTOOL and VIOSCSI" >&2; exit 1; }
          VIOSCSI=$(realpath "$VIOSCSI");;
    *) echo "STANDIN is ahci, usb-uas, usb-bot or virtio, not $STANDIN" >&2; exit 1;;
esac
# ACCEL=kvm on a machine that can: the guest stays on the CPUS (0-3), as cores of two kinds do not go together with -cpu host.
fw=/usr/share/edk2/aarch64/QEMU
[ -e ${fw}_CODE.fd ] || fw=/usr/share/AAVMF/AAVMF
if [ "${ACCEL:-tcg}" = kvm ]; then
    qemu=(taskset -c "${CPUS:-0-3}" qemu-system-aarch64 -M virt,gic-version=host,highmem=on -cpu host -accel kvm); every=5
else
    qemu=(qemu-system-aarch64 -M virt,gic-version=3,highmem=on -cpu max,pauth-impdef=on -accel tcg,thread=multi); every=30
fi
# As a tablet: partmgr.sys is stricter with a processor from Qualcomm (see full_boot_test.sh).
qemu+=(-smbios "type=4,manufacturer=Qualcomm,version=winvdisks test")
# The kernel may not have ntfs3.
mount_ntfs() { if modinfo ntfs3 >/dev/null 2>&1; then mount -t ntfs3 "$1" "$2"; else ntfs-3g "$1" "$2"; fi; }
w=$(mktemp -d "$boot/hide.XXXXXX"); cd "$w"
mkdir m n
loop=; nbd=; server=; source=
if [ $sector = 512 ]; then
    cp --sparse=always "$boot/disk.raw" ud.raw
else
    : > ud.raw                 # made below, once the cleanup stands
fi
# Is that nbd device connected by the qemu-nbd of this run? The kernel notes the thread that runs the connection.
ours() {
    local pid
    pid=$(cat "/sys/block/${1##*/}/pid" 2>/dev/null) || return 1
    [ -n "$pid" ] && [ -n "$server" ] && [ -e "/proc/$server/task/$pid" ]
}
# Only what this run has: a number whose server is gone may be another one's by now.
cleanup() {
    mountpoint -q n && umount n
    if [ -n "$nbd" ] && ours "$nbd"; then
        qemu-nbd -d "$nbd" >/dev/null || true
    elif [ -n "$server" ]; then
        kill "$server" 2>/dev/null || true
    fi
    [ -z "$server" ] || wait "$server" || true
    mountpoint -q m && umount m
    [ -z "$loop" ] || losetup -d "$loop" || true
    [ -z "$source" ] || losetup -d "$source" || true
}
trap cleanup EXIT
modprobe nbd

# The disk of make_bootdisk.sh has a table for 512-byte sectors. For 4096: a new one, with the same partition and the image.
if [ $sector != 512 ]; then
    source=$(losetup -r -f --show -o 1048576 "$boot/disk.raw")
    mount -t f2fs -o ro "$source" n
    truncate -s 6G ud.raw
    loop=$(losetup -b $sector -f --show ud.raw)
    # TWIN=1: as on a tablet, where the partition is there twice: encrypted on a physical disk, write protected, with the GUID that
    # the configuration names, and decrypted on this one with another last byte (^ 0xA5).
    last=01; [ -z "${TWIN:-}" ] || last=a4
    printf 'label: gpt\nsize=5900M, type=linux, uuid=77766469-736b-4000-9000-0000000000%s, name=data\n' $last | sfdisk -q "$loop"
    losetup -d "$loop"; loop=
    if [ -n "${TWIN:-}" ]; then
        truncate -s 6G twin.raw
        loop=$(losetup -b $sector -f --show twin.raw)
        { echo 'label: gpt'
          echo 'size=8K, type=2C86E742-745E-4FDD-BFD8-B6A7AC638772, name=ssd'
          echo 'size=20M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=modem_a'
          echo 'size=5900M, type=1B81E7E6-F50D-419B-A739-2AEEF8DA3335, uuid=77766469-736b-4000-9000-000000000001, name=userdata'
        } | sfdisk -q "$loop"
        dd if=/dev/urandom of="$loop" bs=1M seek=22 count=64 conv=notrunc status=none
        losetup -d "$loop"; loop=
        standin+=(-drive "if=none,id=twin,format=raw,file=twin.raw,readonly=on" -device
                  'scsi-hd,bus=scsi.0,lun=2,drive=twin,vendor=SAMSUNG,product=KLUGG8NHHB,logical_block_size=4096,physical_block_size=4096')
    fi
    loop=$(losetup -b $sector -o 1048576 --sizelimit $((5900 * 1048576)) -f --show ud.raw)
    mkfs.f2fs -q -f -g android "$loop" >/dev/null
    mount -t f2fs "$loop" m
    mkdir "m/Virtual Disks"
    cp --sparse=never "n/Virtual Disks/Windows.vhdx" "m/Virtual Disks/Windows.vhdx"
    sync -f m; umount m; losetup -d "$loop"; loop=
    umount n; losetup -d "$source"; source=
fi

# The disk with the image, mounted on m. Every step stops the run if it fails, also inside an "&&" list.
open_disk() {
    loop=$(losetup -b $sector -f --show -o 1048576 ud.raw) || exit 1
    mount -t f2fs "$loop" m || exit 1
}
close_disk() {
    sync -f m || exit 1
    umount m || exit 1
    losetup -d "$loop" || exit 1
    loop=
}
# The Windows partition of the image, mounted on n: in the one image that every start uses, in place (as upgrade.sh), so that
# what one start wrote is what the next one starts from.
open_image() {
    local d free= sectors i
    open_disk
    sectors=$(qemu-img info --output=json "m/Virtual Disks/Windows.vhdx" | python3 -I -c 'import json,sys; print(json.load(sys.stdin)["virtual-size"] // 512)') || exit 1
    # The number is taken and connected under the lock that the other scripts on this host use too (upgrade.sh of wvd-tests).
    exec 9> /run/winvdisks-nbd.lock
    flock -w 600 9 || { echo "the nbd lock stays taken" >&2; exit 1; }
    for d in /sys/block/nbd*; do [ -e "$d/pid" ] || { free=/dev/${d##*/}; break; }; done
    [ -n "$free" ] || { echo "no free nbd device" >&2; exit 1; }
    # -v keeps it in the foreground of this job, so that its process is known and its end can be waited for: until then it
    # holds the file, and the volume under it. It does not get the lock.
    qemu-nbd -v -c "$free" -f vhdx "m/Virtual Disks/Windows.vhdx" > nbd.log 2>&1 9>&- &
    server=$!
    # Ours only when the kernel names our process and the device has the size of our image.
    for ((i = 0; i < 600; i++)); do
        ours "$free" && [ "$(cat "/sys/block/${free##*/}/size")" = "$sectors" ] && { nbd=$free; break; }
        kill -0 "$server" 2>/dev/null || break
        sleep 0.1
    done
    flock -u 9
    [ -n "$nbd" ] || { echo "$free was not connected to our image, see nbd.log" >&2; exit 1; }
    udevadm wait --timeout=60 "${nbd}p2" || exit 1
    mount_ntfs "${nbd}p2" n || exit 1
}
close_image() {
    umount n || exit 1
    ours "$nbd" || { echo "$nbd is not connected by this run any more" >&2; exit 1; }
    qemu-nbd -d "$nbd" >/dev/null || exit 1
    nbd=
    wait "$server" || exit 1
    server=
    udevadm settle
    close_disk
}

# NAME: one start, until the system powers off
start() {
    # The boot manager and the loader read the boot drivers and the registry from what the firmware sees, not through Windows:
    # that has to be what is in the image now.
    rm -f firmware.raw
    open_disk
    qemu-img check -q -f vhdx "m/Virtual Disks/Windows.vhdx" || { echo "FAIL $1: the image is damaged"; bad=1; }
    qemu-img convert -O raw "m/Virtual Disks/Windows.vhdx" firmware.raw || exit 1
    close_disk
    cp ${fw}_VARS.fd vars.fd || return 1
    rm -f mon
    "${qemu[@]}" -name winvdisks-hideboot -smp 4 -m 4G \
        -drive if=pflash,format=raw,readonly=on,file=${fw}_CODE.fd -drive if=pflash,format=raw,file=vars.fd \
        -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
        -drive if=none,id=fw,format=raw,file=firmware.raw,snapshot=on -device virtio-blk-pci,drive=fw,bootindex=1 \
        -drive if=none,id=ud,format=raw,file=ud.raw,cache=writeback "${standin[@]}" \
        -serial file:serial-$1.txt -monitor unix:mon,server,nowait &
    local q=$! n=0 from=$SECONDS
    while kill -0 $q 2>/dev/null && [ $((SECONDS - from)) -lt $limit ]; do
        sleep $every; n=$((n + 1))
        echo "screendump screen-$1-$(printf %03d $n).ppm" | timeout 5 socat - unix-connect:mon >/dev/null 2>&1 || true
    done
    if kill -0 $q 2>/dev/null; then kill $q; wait $q 2>/dev/null || true; echo "FAIL $1: it did not shut down in time"; return 1; fi
    wait $q || { echo "FAIL $1: QEMU failed"; return 1; }
}

# The rest of the first line of the report FILE that starts with these words
field() { sed -n "s/^$2 *//p" "$1" | head -n 1; }

# NAME hidden|seen FILTER-IN-STACK(yes|no) WINVDISKS-SHA WVDHIDE(running|absent)
check() {
    local name=$1 want=$2 filter=$3 bus=$4 hide=$5 f=result-$1.txt drive state sha one two block ok=1
    wrong() { echo "FAIL $name: $1"; ok=0; }
    open_image
    rm -f "$f"
    # The words of Windows in it are in the code page of the PE, 936 for the one in use.
    [ -f n/wvd/result.txt ] && iconv -f GBK -t UTF-8 -c n/wvd/result.txt | tr -d '\r' > "$f"
    [ -f "$f" ] || : > "$f"
    rm -f n/wvd/result.txt
    close_image
    # The first start has none of the new drivers: what it does not show is the fault of the stand-in, and nothing is tested.
    if [ "$name" = 1-before ]; then
        if ! { [[ $(field "$f" USERDATA) =~ ^[0-9]+$ ]] && grep -qiF 'SCSI\DiskClassFunAndroid_userdata' "$f" &&
               grep -qF 'ClassFun Android userdata' "$f"; }; then
            echo "ENVIRONMENT: no stand-in disk, no result"; exit 2
        fi
    fi

    [ "$(field "$f" STEP)" = "$name" ] || wrong "no report of this start"
    grep -qx 'END' "$f" || wrong "the report is not complete"
    drive=$(field "$f" USERDATA)
    case $want in
        hidden) [ "$drive" = none ] || wrong "userdata is '$drive', not hidden";;
        seen) [[ $drive =~ ^[0-9]+$ ]] || wrong "userdata is '$drive', not a drive";;
        any) [[ $drive =~ ^[0-9]+$|^none$ ]] || wrong "userdata is '$drive'";;
    esac
    # Why, in wvdhide's own words; without the filter there is no such value.
    local reason; reason=$(field "$f" REASON)
    echo "$name: userdata $drive, wvdhide says: $reason"
    case $hide:$want in
        running:hidden) [ "$reason" = hidden ] || wrong "the reason is '$reason'";;
        running:seen) [[ $reason == "visible: "* ]] || wrong "the reason is '$reason'";;
        running:any) [[ $reason == hidden || $reason == "visible: "* ]] || wrong "the reason is '$reason'";;
        absent:*) [ "$reason" = unread ] || wrong "a reason without the filter: '$reason'";;
    esac
    state=; sha=
    read -r state sha <<< "$(field "$f" 'DRIVER winvdisks')" || true
    [ "$state" = running ] && [ "$sha" = "$bus" ] || wrong "winvdisks is '${state:-unread}' ${sha:-unread}"
    state=; sha=
    read -r state sha <<< "$(field "$f" 'DRIVER wvdhide')" || true
    case $hide in
        running) [ "$state" = running ] && [ "$sha" = "$new_hide" ] || wrong "wvdhide is '${state:-unread}' ${sha:-unread}";;
        absent) [ "$state" = absent ] || wrong "wvdhide is '${state:-unread}', not absent";;
    esac
    # The real stack of that disk: from the line with its instance ID to that of the next disk. Every disk's ID has "&Prod_";
    # the words in front of it are in the language of the PE.
    block=$(awk '/^STACK-BEGIN/{s=1;next} /^STACK-END/{s=0} s && /&Prod_/{b=/Prod_Android_userdata/} s && b' "$f")
    if [ "$(field "$f" STACKRC)" != 0 ] || ! grep -qiw disk <<< "$block" || ! grep -qiw partmgr <<< "$block"; then
        wrong "the device stack of the disk was not read"
    elif grep -qiw wvdhide <<< "$block"; then
        [ "$filter" = yes ] || wrong "wvdhide is in the stack"
    else
        [ "$filter" = no ] || wrong "wvdhide is not in the stack"
    fi
    one=; two=
    read -r one two <<< "$(field "$f" SUMS)" || true
    [[ $one =~ ^[0-9a-f]{64}$ ]] && [ "$two" = "$one" ] || wrong "the two copies: '${one:-unread}' '${two:-unread}'"
    # An image that was made through ntfs-3g has errors from the start, which chkdsk names in the first run, too: then all that
    # can be said is that they do not get more. The copies above and the check of the VHDX do not depend on it.
    local disk; disk=$(field "$f" CHKDSK)
    if [ "$name" = 1-before ]; then
        chkdsk_ref=$disk
        [ "$disk" = 0 ] || echo "NOTE: chkdsk $disk already before the new drivers, from the making of the image"
        [[ $disk =~ ^[0-9]+$ ]] || wrong "chkdsk: '$disk'"
    else
        [ "$disk" = 0 ] || [ "$disk" = "${chkdsk_ref:-0}" ] || wrong "chkdsk: '$disk'"
    fi
    [ "$(field "$f" GROUP)" = "$group" ] || wrong "the group of winvdisks is '$(field "$f" GROUP)', not '$group'"
    # The boot configuration stays as the first start had it.
    local config; config=$(awk '/^BOOT-BEGIN/{s=1;next} /^BOOT-END/{s=0} s' "$f")
    if ! grep -q 'REG_' <<< "$config"; then
        wrong "the boot configuration was not read"
    elif [ "$name" = 1-before ]; then
        printf '%s\n' "$config" > boot.ref
    elif [ "$config" != "$(cat boot.ref 2>/dev/null)" ]; then
        wrong "the boot configuration is not what it was"
    fi
    [ $ok = 1 ] && { echo "ok $name"; return 0; }
    return 1
}

bad=0
# NAME and the other arguments of check
step() {
    open_image; printf '%s\r\n' "$1" > n/wvd/step.txt; rm -f n/wvd/result.txt; close_image
    if ! start "$1"; then
        [ "$1" != 1-before ] || { echo "ENVIRONMENT: the system does not start from the stand-in disk, no result"; exit 2; }
        bad=1
        return 0
    fi
    check "$@" || bad=1
}

open_image
sed 's/\r*$/\r/' "$here/hideboot.cmd" > n/wvd/boot.cmd
cp "$new"/disksum.exe "$new"/wvdctl.exe "$new"/kdlog.exe n/wvd/
close_image
if [ "${STANDIN:-}" = virtio ]; then
    open_disk
    LD_LIBRARY_PATH=$libs "$tool" image add-driver "m/Virtual Disks/Windows.vhdx" "$VIOSCSI" --recurse > wintool-vioscsi.txt 2>&1 ||
        { cat wintool-vioscsi.txt; echo "ENVIRONMENT: the driver of the stand-in does not go into the image, no result"; exit 2; }
    cat wintool-vioscsi.txt
    close_disk
fi
group='Extended Base'
step 1-before seen no "$old_bus" absent
# KNOWN=1: the image knows the disk from an earlier start, as every installed Windows does that gets the update offline.
if [ -n "${KNOWN:-}" ]; then
    open_image
    hive=$(find n -maxdepth 4 -ipath 'n/windows/system32/config/system')
    for f in enum class; do
        iconv -f UTF-16 -t UTF-8 "n/wvd/$f.reg" | tr -d '\r' | sed 's/CurrentControlSet/ControlSet001/' > "$f.reg" || exit 1
        # The Properties of a device are for SYSTEM alone and of types that hivexregedit does not know; Windows makes them anew.
        awk '/^\[/{skip = /\\Properties(\\|\])/} !skip' "$f.reg" > "$f-in.reg"
        hivexregedit --merge --prefix 'HKEY_LOCAL_MACHINE\SYSTEM' "$hive" "$f-in.reg" ||
            { echo "ENVIRONMENT: the keys of the disk do not go into the image, no result"; exit 2; }
    done
    grep -qi 'Ven_ClassFun&Prod_Android_userdata' enum-in.reg || { echo "ENVIRONMENT: the first start did not see the disk"; exit 2; }
    close_image
fi
if [ -n "$tool" ]; then
    # NAME DIR [--force]: the folder into the image, offline; what wintool says stays in wintool-NAME.txt
    add() {
        open_disk
        LD_LIBRARY_PATH=$libs "$tool" image add-driver "m/Virtual Disks/Windows.vhdx" "$2" --recurse ${3:-} > wintool-$1.txt 2>&1 ||
            { cat wintool-$1.txt; echo "FAIL $1: wintool"; exit 1; }
        cat wintool-$1.txt
        close_disk
    }
    add new "$new"
    # The PE keeps nothing of its registry: the disk is new to it at every start, as to an image that has never been started.
    # So wintool cannot bind it, and Windows has to take the filter from the driver store in the middle of its start.
    grep -qiF 'ROOT\\WINVDISKS' wintool-new.txt || { echo "FAIL new: wintool does not say that the bus is bound"; bad=1; }
    if grep -qiF 'Prod_Android_userdata' wintool-new.txt; then
        echo "the userdata disk is bound by wintool"
    elif [ -n "${KNOWN:-}" ]; then
        echo "FAIL new: the image knows the userdata disk, and wintool does not say that it is bound"; bad=1
    else
        echo "the userdata disk is not known to the image: the first start of a new image"
    fi
    group='Boot Bus Extender'
    step 2-updated hidden yes "$new_bus" running
    add back "$old" --force
    group='Extended Base'
    step 3-rolled-back seen yes "$old_bus" running     # wvdhide stays, and lets the disk go
    # wvdhide taken out of the image, offline, by the name under which the image has its package
    open_disk
    image="m/Virtual Disks/Windows.vhdx"
    wt() { LD_LIBRARY_PATH=$libs "$tool" image "$@" 2>> wintool-remove.err; }
    : > wintool-remove.err
    wt drivers "$image" > wintool-drivers.txt || { cat wintool-drivers.txt wintool-remove.err; echo "FAIL remove: wintool drivers"; exit 1; }
    oem=()
    for n in $(grep -o 'oem[0-9]*\.inf' wintool-drivers.txt | sort -u); do
        info=$(wt driver-info "$image" "$n") || { cat wintool-remove.err; echo "FAIL remove: wintool driver-info $n"; exit 1; }
        ! grep -qiE 'wvdhide\.(sys|inf)' <<< "$info" || oem+=("$n")
    done
    [ ${#oem[@]} -gt 0 ] || { cat wintool-drivers.txt; echo "FAIL remove: the image has no package of wvdhide"; exit 1; }
    wt remove-driver "$image" "${oem[@]}" > wintool-remove.txt ||
        { cat wintool-remove.txt wintool-remove.err; echo "FAIL remove: wintool remove-driver"; exit 1; }
    cat wintool-remove.txt wintool-remove.err
    close_disk
    # The disk that loses its filter has to be among what is bound anew, when the image knows it.
    [ -z "${KNOWN:-}" ] || python3 -I -c '
import json, sys
def bound(v):
    if isinstance(v, dict):
        return [x for k, x in v.items() if k == "bound"] + [y for x in v.values() for y in bound(x)]
    if isinstance(v, list):
        return [y for x in v for y in bound(x)]
    return []
sys.exit("android_userdata" not in json.dumps(bound(json.load(open(sys.argv[1])))).lower())
' wintool-remove.txt || { echo 'FAIL remove: "bound" of wintool does not list the userdata disk'; bad=1; }
    step 4-filter-removed seen no "$old_bus" absent
    [ $bad = 0 ] && echo PASSED || echo FAILED
    exit $bad
fi
group=${WVDGROUP:-Boot Bus Extender}
# WVDGROUP: the experiment on the load order. The group of winvdisks is set to it instead of "Boot Bus Extender", and after
# one start the run ends: it says whether the disk was hidden and why. Nothing is expected of that.
open_image; python3 -I "$here/hide_offline.py" --group "${WVDGROUP:-Boot Bus Extender}" n "$new" || bad=1; close_image
if [ -n "${WVDGROUP:-}" ]; then
    step 2-updated any yes "$new_bus" running
    [ $bad = 0 ] && echo "ORDER with winvdisks in '$WVDGROUP': see the line of 2-updated above" || echo FAILED
    exit $bad
fi
step 2-updated hidden yes "$new_bus" running
step 3-again hidden yes "$new_bus" running
# One package rolled back: the old winvdisks.sys with the filter still there
open_image; cp "$old/winvdisks.sys" "$(find n -ipath 'n/windows/system32/drivers' -maxdepth 3)/winvdisks.sys" || exit 1; close_image
step 4-old-winvdisks seen yes "$old_bus" running
open_image; python3 -I "$here/hide_offline.py" n "$new" || bad=1; close_image
step 5-new-winvdisks hidden yes "$new_bus" running
open_image; python3 -I "$here/hide_offline.py" --undo n || bad=1; close_image
group='Extended Base'
step 6-filter-removed seen no "$new_bus" absent
[ $bad = 0 ] && echo PASSED || echo FAILED
exit $bad
