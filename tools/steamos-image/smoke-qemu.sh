#!/bin/sh
set -eu

# Local smoke boot of the finished image's userland (NOT the LKL core, NOT the PS5): qemu/KVM boots the image's own kernel+initramfs
# (Valve's neptune 6.16, copied out of the image read-only) with the image attached as an overlay, so the image file is never written.
# It proves: systemd boots this fstab/unit set, mounts, sshd + NetworkManager DHCP, ssh keys, growfs on a larger disk.
#   smoke-qemu.sh IMAGE OUTDIR [GROW_GIB]
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
image=$(realpath -- "$1")
out=$2
grow=${3:-16}
key=$root/build/test-image-keys/id_ed25519_gputest
port=${SMOKE_PORT:-2291}
mkdir -p "$out"
debugfs -R "dump /boot/vmlinuz-linux-neptune-616 $out/vmlinuz" "$image" >/dev/null 2>&1
debugfs -R "dump /boot/initramfs-linux-neptune-616.img $out/initramfs.img" "$image" >/dev/null 2>&1
rm -f "$out/overlay.qcow2"
qemu-img create -q -f qcow2 -b "$image" -F raw "$out/overlay.qcow2" "${grow}G"
qemu-system-x86_64 -name steamos-smoke -machine q35 -accel ${SMOKE_ACCEL:-tcg} -cpu ${SMOKE_CPU:-max} -smp 4 -m 6G \
    -kernel "$out/vmlinuz" -initrd "$out/initramfs.img" \
    -append "root=/dev/vda rw rootfstype=ext4 disablehooks=steamos rd.luks=0 rd.lvm=0 rd.md=0 rd.dm=0 audit=0 console=ttyS0 loglevel=4 systemd.log_level=info" \
    -drive file="$out/overlay.qcow2",if=none,id=d0,format=qcow2 -device virtio-blk-pci,drive=d0 \
    -nic user,hostfwd=tcp:127.0.0.1:$port-:22 -display none -serial file:"$out/serial.log" -monitor none -daemonize -pidfile "$out/qemu.pid"
echo "qemu pid $(cat "$out/qemu.pid"), ssh port $port"
