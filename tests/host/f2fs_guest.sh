#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# f2fs_guest.sh DIR COMMAND...: COMMAND in a small guest with the kernel of this machine, so that a kernel that stops costs a
# guest and not the machine. The guest sees the files of this machine read-only, has a tmpfs on /mnt, and starts COMMAND in
# the folder that this was started in. DIR gets the initramfs and console.log. A warning, an oops or a task that hangs for
# 60 s makes the kernel panic, with the reason on the console. MEM (4G) and CPUS (4) of the guest; KEEP=FILE is a raw disk
# that the guest has as /dev/vda. Needs root, qemu and /dev/kvm. The exit status is that of COMMAND, 125 without one.
set -u
d=$1; shift
mkdir -p "$d"
d=$(realpath "$d")
here=$PWD
k=$(uname -r)
command=$(printf '%q ' "$@")
root=$d/initramfs
rm -rf "$d/initramfs"
mkdir -p "$root"/{bin,proc,sys,dev,newroot,modules}
for tool in bash insmod mount switch_root; do
    path=$(command -v $tool)
    cp "$path" "$root/bin/$tool"
    for lib in $(ldd "$path" | grep -o '/[^ )]*'); do
        mkdir -p "$root$(dirname "$lib")"
        cp -L "$lib" "$root$lib"
    done
done
n=0
for module in virtio_pci virtio_blk 9pnet_virtio 9p loop f2fs; do
    modprobe --show-depends $module | awk '$1 == "insmod" {print $2}'
done | awk '!seen[$0]++' > "$d/modules"
while read -r file; do
    n=$((n + 1))
    zstdcat -f "$file" > "$root/modules/$(printf '%03d' $n).ko"
done < "$d/modules"
cat > "$root/init" <<'INIT'
#!/bin/bash
export PATH=/bin
for m in /modules/*.ko; do insmod $m; done
mount -t devtmpfs dev /dev
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t 9p -o trans=virtio,version=9p2000.L,msize=524288,cache=loose,ro host /newroot
exec switch_root /newroot /usr/bin/bash -c "$(< /run.sh)"
INIT
chmod +x "$root/init"
{
    echo 'mkdir -p /dev/shm /dev/pts 2>/dev/null'
    echo 'mount -t tmpfs tmp /tmp; mount -t tmpfs run /run; mount -t tmpfs -o size=90% work /mnt'
    echo 'mount -t devpts pts /dev/pts; mount -t tmpfs shm /dev/shm'
    echo '[ -e /dev/fd ] || ln -s /proc/self/fd /dev/fd'
    echo 'export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin HOME=/tmp TERM=dumb'
    echo 'if [ -e /dev/loop-control ]; then'
    echo "cd $(printf '%q' "$here") && $command"
    echo 'echo "guest-status $?"'
    echo 'else echo "GUEST BROKEN: no loop devices, the command was not started"; fi'
    echo 'echo o > /proc/sysrq-trigger; read -r -t 30 < /dev/console'
} > "$root/run.sh"
(cd "$root" && find . | cpio -o -H newc --quiet) > "$d/initramfs.cpio"
disk=()
[ -n "${KEEP:-}" ] && disk=(-drive "file=$KEEP,format=raw,if=virtio,cache=unsafe")
qemu-system-x86_64 -enable-kvm -cpu host -m "${MEM:-4G}" -smp "${CPUS:-4}" -no-reboot -nographic -nic none \
    -kernel "/usr/lib/modules/$k/vmlinuz" -initrd "$d/initramfs.cpio" \
    -append "console=ttyS0 quiet loglevel=4 panic=-1 panic_on_warn=1 oops=panic hung_task_panic=1 sysctl.kernel.hung_task_timeout_secs=60" \
    -virtfs local,path=/,mount_tag=host,security_model=none,readonly=on,multidevs=remap "${disk[@]}" \
    < /dev/null 2>&1 | tee "$d/console.log" | sed -u 's/\r$//'
status=$(sed -n 's/^guest-status \([0-9]*\).*/\1/p' "$d/console.log" | tail -1)
if [ -z "$status" ]; then
    echo "GUEST FAILED: the command did not come to an end, see $d/console.log" >&2
    exit 125
fi
exit "$status"
