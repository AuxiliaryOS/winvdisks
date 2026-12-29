#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# vm_parts.sh PE.iso PAYLOAD DIR [SECONDS]: test.cmd of vm_test.sh (SCRIPT=test.cmd) in parts that run side by side, one
# virtual machine each, all from one PE image. PAYLOAD as for vm_test.sh. DIR has to be new or empty. SECONDS: the longest
# a machine may run. Needs root for loop devices.
# PARTS="BLOCKS;BLOCKS;...": the blocks of each machine, the longest first; together the eight of test.cmd, each once.
# ACCEL: tcg (default) or kvm. JOBS: machines at once (3). CPU, SMP, MEM: of each. FW_CODE, FW_VARS: the UEFI firmware.
# CPUS="SET;SET": host CPUs for the machines, each SET as taskset takes it, one for each machine that runs at once; none by
# default. With kvm the guest has the CPU of the host, so on a host with two kinds of cores a SET has to name one kind
# (SC8280XP: "0-3;4-7"). JOBS is the number of SETs when there are several and it is not given.
# The last line is always "EXIT n". Exit 0: all 60 checks passed, each once; 1: not.
set -euo pipefail
here=$(dirname "$(realpath "$0")")
all="files partitions windows growing parents extras boot pending"
PARTS=${PARTS:-"growing windows;extras boot pending;files partitions parents"}
trap 'echo "EXIT $?"' EXIT          # until there is something to clean up
SMP=${SMP:-4}; MEM=${MEM:-5G}; ACCEL=${ACCEL:-tcg}; CPUS=${CPUS:-}
case $ACCEL in
    tcg) CPU=${CPU:-max,pauth-impdef=on}; machine=virt,gic-version=3,highmem=on; accel=tcg,thread=multi;;
    kvm) CPU=${CPU:-host}; machine=virt,gic-version=host,highmem=on; accel=kvm
        [ -w /dev/kvm ] || { echo "ACCEL=kvm: no /dev/kvm to write to" >&2; exit 1; };;
    *) echo "ACCEL is tcg or kvm, not $ACCEL" >&2; exit 1;;
esac
IFS=';' read -r -a sets <<< "$CPUS"
[ -n "${JOBS:-}" ] || { [ ${#sets[@]} -gt 1 ] && JOBS=${#sets[@]} || JOBS=3; }
# The firmware as Arch or Ubuntu have it
fw() { local f; for f; do [ ! -e "$f" ] || { echo "$f"; return; }; done; }
FW_CODE=${FW_CODE:-$(fw /usr/share/edk2/aarch64/QEMU_CODE.fd /usr/share/AAVMF/AAVMF_CODE.no-secboot.fd /usr/share/AAVMF/AAVMF_CODE.fd)}
FW_VARS=${FW_VARS:-$(fw /usr/share/edk2/aarch64/QEMU_VARS.fd /usr/share/AAVMF/AAVMF_VARS.fd)}
[ -s "$FW_CODE" ] && [ -s "$FW_VARS" ] || { echo "no UEFI firmware: give FW_CODE and FW_VARS" >&2; exit 1; }
FW_CODE=$(realpath "$FW_CODE"); FW_VARS=$(realpath "$FW_VARS")
# All that is used, before anything is made
for t in qemu-system-aarch64 qemu-img wimlib-imagex hivexregedit sfdisk losetup mkfs.vfat mkfs.ext4 mkfs.f2fs mkfs.ntfs \
    gcc socat ${CPUS:+taskset}; do
    command -v "$t" >/dev/null || { echo "$t is missing" >&2; exit 1; }
done
loop=; pids=(); mounted=
cleanup() {
    for q in "${pids[@]}"; do kill "$q" 2>/dev/null || true; done
    wait 2>/dev/null || true
    [ -z "$mounted" ] || umount m || true
    [ -z "$loop" ] || losetup -d "$loop" || true
}
trap 'r=$?; cleanup; echo "EXIT $r"' EXIT
trap 'exit 130' INT TERM HUP

[ $# -ge 3 ] || { echo "usage: vm_parts.sh PE.iso PAYLOAD DIR [SECONDS]" >&2; exit 1; }
IFS=';' read -r -a parts <<< "$PARTS"
# Each block in exactly one part, before anything is made.
have=$(for p in "${parts[@]}"; do for b in $p; do echo "$b"; done; done | sort)
want=$(for b in $all; do echo "$b"; done | sort)
[ "$have" = "$want" ] || { echo "PARTS does not name each block once: $PARTS" >&2; exit 1; }
iso=$(realpath "$1"); pay=$(realpath "$2"); mkdir -p "$3"; cd "$3"; limit=${4:-3600}
[ -z "$(ls -A)" ] || { echo "$3 is not empty" >&2; exit 1; }
start_all=$SECONDS

mkdir -p payload m
cp "$pay"/{winvdisks.sys,winvdisks.inf,winvdisks.cat,cert.reg,wvdctl.exe,disksum.exe,kdlog.exe} payload/
cp "$here/test.cmd" payload/test.cmd
t=$SECONDS
bash "$here/make_payload.sh" payload > payload.log
bash "$here/make_grow.sh" "$PWD/payload/grow.qcow2" >> payload.log
echo "test images made in $((SECONDS - t)) s"; t=$SECONDS
out=wvd-out-$(date +%m%d%H%M%S)$RANDOM.txt; printf '%s\r\n' "$out" > payload/outname.txt
bash "$here/make_winpe.sh" "$iso" payload pe.img 2>&1 | tail -1
echo "pe.img made in $((SECONDS - t)) s"

# The output disk of each part, with the blocks it runs
for i in "${!parts[@]}"; do
    d=part$i; mkdir "$d"
    truncate -s 210M "$d/out.raw"
    printf 'size=200M, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' | sfdisk -q --label gpt "$d/out.raw"
    loop=$(losetup -fP --show "$d/out.raw"); udevadm settle
    mkfs.vfat -n WVDOUT "${loop}p1" >/dev/null
    mount "${loop}p1" m; mounted=1
    : > "m/$out"; printf '%s\r\n' "${parts[$i]}" > m/part.txt
    umount m; mounted=; losetup -d "$loop"; loop=
done
echo "made in $((SECONDS - start_all)) s: pe.img and ${#parts[@]} parts"

declare -A running=() began=() took=() slot=()
start() { # NUMBER
    local d=part$1
    # The lowest place that no running machine has, and the CPUs of it
    local k=0 j pin=()
    for ((j = 0; j < JOBS; j++)); do
        case " ${slot[*]:-} " in *" $j "*) ;; *) k=$j; break;; esac
    done
    slot[$1]=$k
    [ ${#sets[@]} = 0 ] || pin=(taskset -c "${sets[k % ${#sets[@]}]}")
    cp "$FW_VARS" "$d/vars.fd"
    (
        cd "$d"
        exec ${pin[@]+"${pin[@]}"} qemu-system-aarch64 -name "winvdisks-part$1" -M "$machine" -cpu "$CPU" -accel "$accel" \
            -smp "$SMP" -m "$MEM" -smbios "type=4,manufacturer=Qualcomm,version=winvdisks test" \
            -drive if=pflash,format=raw,readonly=on,file="$FW_CODE" -drive if=pflash,format=raw,file=vars.fd \
            -device ramfb -display none -device qemu-xhci -device usb-kbd -nic none -no-reboot \
            -drive if=none,id=pe,format=raw,file=../pe.img,snapshot=on -device virtio-blk-pci,drive=pe,bootindex=1 \
            -drive if=none,id=disk,format=raw,file=out.raw,cache=writeback,discard=unmap,detect-zeroes=off \
            -device nvme,drive=disk,serial=wvdtest -serial file:serial.txt -monitor unix:mon,server,nowait > qemu.log 2>&1
    ) &
    pids[$1]=$!; running[$1]=1; began[$1]=$SECONDS
    echo "part $1 started${pin[2]:+ on CPUs ${pin[2]}}: ${parts[$1]}"
}

next=0; n=0; late=()
while [ $next -lt ${#parts[@]} ] || [ ${#running[@]} -gt 0 ]; do
    while [ $next -lt ${#parts[@]} ] && [ ${#running[@]} -lt "$JOBS" ]; do start $next; next=$((next + 1)); done
    sleep 3; n=$(((n + 1) % 100))
    for i in "${!running[@]}"; do
        if ! kill -0 "${pids[$i]}" 2>/dev/null; then
            wait "${pids[$i]}" || true
            took[$i]=$((SECONDS - began[$i])); unset "running[$i]" "slot[$i]"
            echo "part $i ended after ${took[$i]} s"
        elif [ $((SECONDS - began[$i])) -ge "$limit" ]; then
            kill "${pids[$i]}" 2>/dev/null || true
            late[$i]=1
        else
            echo "screendump screen-$(printf %02d $n).ppm" | timeout 5 socat - "unix-connect:part$i/mon" >/dev/null 2>&1 || true
        fi
    done
done
pids=()

bad=0; blocks=; planned=0; passed=0
for i in "${!parts[@]}"; do
    d=part$i; part_bad=0
    fail() { echo "FAIL part $i: $1"; part_bad=1; bad=1; }
    : > "$d/out.txt"
    loop=$(losetup -fP --show "$d/out.raw"); udevadm settle
    if mount -o ro "${loop}p1" m; then
        mounted=1
        tr -d '\r' < "m/$out" > "$d/out.txt" || true
        umount m; mounted=
    fi
    losetup -d "$loop"; loop=
    [ -z "${late[$i]:-}" ] || fail "time is up after $limit s"
    ! grep '^FAIL' "$d/out.txt" || { part_bad=1; bad=1; }
    grep -q '^END flush 0' "$d/out.txt" || fail "the run did not finish: no END line of run.cmd, or its flush failed"
    result=$(grep '^RESULT ' "$d/out.txt" || true)
    case $result in
        *" failed=0 "*" skipped=0 verdict=OK") ;;
        *) fail "${result:-no RESULT from the guest}";;
    esac
    # The blocks that ran are those of the part, in the order of test.cmd.
    expect=; for b in $all; do case " ${parts[$i]} " in *" $b "*) expect="$expect $b";; esac; done
    ran=$(sed -n 's/^BLOCKS *//p' "$d/out.txt")
    [ " $ran" = "$expect" ] || fail "it ran the blocks '$ran', not '${expect# }'"
    blocks="$blocks $ran"
    k=$(sed -n 's/.* planned=\([0-9]*\) .*/\1/p' <<< "$result"); planned=$((planned + ${k:-0}))
    k=$(sed -n 's/^RESULT passed=\([0-9]*\) .*/\1/p' <<< "$result"); passed=$((passed + ${k:-0}))
    echo "part $i (${parts[$i]}): ${took[$i]:-?} s, ${result:-no RESULT}$([ $part_bad = 0 ] || echo ' -- FAILED')"
    grep '^BLOCK ' "$d/out.txt" | sed 's/^/    /' || true
done
have=$(for b in $blocks; do echo "$b"; done | sort)
[ "$have" = "$want" ] || { echo "FAIL: not each block ran once:$blocks"; bad=1; }
# Every check says "ok NAME" once: 60 different ones, whatever the parts.
different=$(cat part*/out.txt | grep '^ok ' | sort -u | wc -l)
echo "all parts: planned=$planned passed=$passed different=$different, $((SECONDS - start_all)) s in all"
[ $planned = 60 ] && [ $passed = 60 ] && [ "$different" = 60 ] || { echo "FAIL: not 60 different checks planned and passed"; bad=1; }
[ $bad = 0 ] && echo PASSED || echo FAILED
exit $bad
