#!/bin/bash
# natvm.sh COMMAND SLOT [ARGS]   Native Linux control VM for the graphics workloads on kvmhost (Ubuntu 24.04 cloud image, KVM, `-cpu host`, 2 vCPUs, 4 GiB: the same shape as the
# FreeBSD slot VMs).  Uses only the slot you name (2, 3 or 5: loopback ssh port 2300+10*SLOT+2) and /root/klkl/gfx/natSLOT/ on kvmhost (ephemeral working data).
#   up SLOT           boot a fresh overlay of the Ubuntu noble cloud image with the graphics root image attached as virtio disk serial `out` (first `up` creates it from the canonical root image)
#   down SLOT         power off and remove the overlay
#   ssh SLOT CMD...   run CMD in the VM as `ubuntu` (sudo is passwordless)
#   build SLOT        install the graphics packages into a copy of the canonical image (scripts/gfx/build-rootfs.sh): the result is /root/klkl/gfx/gfx-root.ext4 on kvmhost
#   extra SLOT        install the stage-2 packages + Google Chrome (.deb) into the existing gfx image
#   grow SLOT SIZE    grow the image (e.g. 15G) and its ext4
#   ctr SLOT          install the container / heavy-build stage (install-ctr.sh)
#   (run honours GFX_SCRIPT=ctr.sh and GFX_USER: gfx by default; set GFX_USER="" to run as root)
#   run SLOT NAMES [OUTDIR]  pivot_root (not chroot: user namespaces are refused inside a chroot) into gfx-root.ext4 in the VM and run workloads.sh NAMES natively as `gfx` (results in the VM's /tmp/gfx-out, copied to OUTDIR on the workstation)
# NEVER start this while a formal matrix is running on kvmhost (its performance gates measure the neighbours).
set -eu
cmd=$1; slot=$2; shift 2
here=$(cd "$(dirname "$0")" && pwd)
key=${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519}
port=$((2300 + slot * 10 + 2))
dir=/root/klkl/gfx/nat$slot
base=/root/klkl/images/rootfs.base.ext4
out=/root/klkl/gfx/gfx-root.ext4
kh() { ssh -o BatchMode=yes kvmhost "$@"; }
vm() { ssh -J kvmhost -p "$port" -i "$key" -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR ubuntu@127.0.0.1 "$@"; }
case $cmd in
  up)
    kh "set -e; mkdir -p $dir; test ! -e $dir/pid || { echo 'slot $slot native VM already up'; exit 1; }
        qemu-img create -q -f qcow2 -b /root/klkl/natvm/noble.img -F qcow2 $dir/disk.qcow2 40G
        if [ ! -e $out ]; then   # the out image starts as a copy of the canonical root; its LABEL is changed so the VM's own root=LABEL=cloudimg-rootfs is not ambiguous (build restores it)
          cp --sparse=always $base $out.tmp && truncate -s 12G $out.tmp && e2fsck -fy $out.tmp >/dev/null; resize2fs $out.tmp >/dev/null && e2label $out.tmp gfxroot && mv $out.tmp $out
        fi
        qemu-system-x86_64 -name gfxnat-slot$slot -machine pc -accel kvm -cpu host -smp 2 -m 4096 \\
          -drive file=$dir/disk.qcow2,format=qcow2,if=none,id=dsys -device virtio-blk-pci,drive=dsys,bootindex=0 \\
          -drive file=/root/klkl/natvm/seed.img,format=raw,if=none,id=dseed,readonly=on -device virtio-blk-pci,drive=dseed \\
          -drive file=$out,format=raw,if=none,id=dout -device virtio-blk-pci,drive=dout,serial=out \\
          -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0 \\
          -display none -serial file:$dir/serial.log -daemonize -pidfile $dir/pid"
    for _ in $(seq 1 90); do vm true 2>/dev/null && { echo "slot $slot native VM up (ssh port $port)"; exit 0; }; sleep 2; done
    echo "native VM did not answer ssh" >&2; exit 1 ;;
  down)
    kh "test -e $dir/pid && kill \$(cat $dir/pid) || true; rm -rf $dir" ;;
  ssh) vm "$@" ;;
  build)
    vm 'sudo mkdir -p /opt/gfx && sudo chown ubuntu /opt/gfx'
    cat "$here/build-rootfs.sh" | vm 'cat > /opt/gfx/build-rootfs.sh && chmod +x /opt/gfx/build-rootfs.sh'
    cat "$here/packages.txt" | vm 'cat > /opt/gfx/packages.txt'
    vm 'sudo /opt/gfx/build-rootfs.sh - /dev/disk/by-id/virtio-out 12G /opt/gfx/packages.txt' ;;
  extra)
    cat "$here/install-extra.sh" | vm 'cat > /opt/gfx/install-extra.sh && chmod +x /opt/gfx/install-extra.sh' 2>/dev/null || { vm 'sudo mkdir -p /opt/gfx && sudo chown ubuntu /opt/gfx'; cat "$here/install-extra.sh" | vm 'cat > /opt/gfx/install-extra.sh && chmod +x /opt/gfx/install-extra.sh'; }
    cat "$here/packages.txt" | vm 'cat > /opt/gfx/packages.txt'
    vm 'sudo mkdir -p /mnt/gfxroot; mountpoint -q /mnt/gfxroot || sudo mount /dev/disk/by-id/virtio-out /mnt/gfxroot; sudo /opt/gfx/install-extra.sh /mnt/gfxroot' ;;
  grow)
    sz=$1; kh "truncate -s $sz $out"
    vm 'sudo umount -R /mnt/gfxroot 2>/dev/null; sudo e2fsck -fy /dev/disk/by-id/virtio-out >/dev/null; sudo resize2fs /dev/disk/by-id/virtio-out' ;;
  ctr)
    cat "$here/install-ctr.sh" | vm 'cat > /opt/gfx/install-ctr.sh && chmod +x /opt/gfx/install-ctr.sh'
    vm 'sudo mkdir -p /mnt/gfxroot; mountpoint -q /mnt/gfxroot || sudo mount /dev/disk/by-id/virtio-out /mnt/gfxroot; sudo /opt/gfx/install-ctr.sh /mnt/gfxroot' ;;
  run)
    names=$1; od=${2:-artifacts/gfx-native-$names}
    GU=${GFX_USER-gfx}; RU=${GU:+runuser -u $GU --}
    cat "$here/${GFX_SCRIPT:-workloads.sh}" | vm 'cat > /tmp/gfx-workloads.sh && chmod +x /tmp/gfx-workloads.sh'
    cat "$here/webgl.html" | vm 'cat > /tmp/gfx-webgl.html'
    printf '%s\n' "${GFX_ENV:-:}" | vm 'cat > /tmp/gfx-env'
    launch="set -e; sudo mkdir -p /mnt/gfxroot; mountpoint -q /mnt/gfxroot || sudo mount /dev/disk/by-id/virtio-out /mnt/gfxroot
        for m in dev dev/pts proc sys; do mountpoint -q /mnt/gfxroot/\$m || sudo mount --bind /\$m /mnt/gfxroot/\$m; done; mountpoint -q /mnt/gfxroot/sys/fs/cgroup || { sudo umount -R /mnt/gfxroot/sys 2>/dev/null; sudo mount --rbind /sys /mnt/gfxroot/sys; }; mountpoint -q /mnt/gfxroot/dev/shm || { sudo umount -R /mnt/gfxroot/dev 2>/dev/null; sudo mount --rbind /dev /mnt/gfxroot/dev; }
        sudo cp /tmp/gfx-workloads.sh /tmp/gfx-webgl.html /tmp/gfx-env /mnt/gfxroot/tmp/; sudo rm -rf /mnt/gfxroot/tmp/gfx-out
        sudo unshare -m sh -c 'mount --make-rprivate /; mount --rbind /mnt/gfxroot /mnt/gfxroot; mount --make-rprivate /mnt/gfxroot; cd /mnt/gfxroot; mkdir -p mnt/old; pivot_root . mnt/old; umount -l /mnt/old; mount -t tmpfs -o mode=755 tmpfs /run; mkdir -p /run/dbus; [ -S /run/dbus/system_bus_socket ] || dbus-daemon --system --fork; exec $RU /tmp/gfx-workloads.sh $names /tmp/gfx-out'; echo workloads_rc=\$?"
    printf '%s\n' "$launch" | vm 'cat > /tmp/gfx-launch.sh'
    # detached: a dropped ssh session must not kill a multi-hour run; poll until the done marker appears (transport errors just retry)
    vm 'rm -f /tmp/gfx-run.done /tmp/gfx-run.log; nohup sh -c "bash /tmp/gfx-launch.sh > /tmp/gfx-run.log 2>&1; touch /tmp/gfx-run.done" > /dev/null 2>&1 < /dev/null &'
    until vm 'test -f /tmp/gfx-run.done' 2>/dev/null; do sleep 30; done
    vm 'cat /tmp/gfx-run.log' || true
    mkdir -p "$od"; until vm 'sudo tar -C /mnt/gfxroot/tmp -cf - gfx-out' | tar -C "$od" -xf -; do sleep 30; done ;;
  *) echo "unknown command $cmd" >&2; exit 2 ;;
esac
