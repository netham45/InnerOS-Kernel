#!/bin/bash
# fixtures/steam/native-vm.sh start|stop|status|reset : the native Linux control VM for the Windows-Steam-under-Wine goal, on kvmhost.
# Ubuntu 24.04 cloud image (/root/klkl/natvm/disk.qcow2 is the READ-ONLY backing file, never written), a private qcow2 OVERLAY in /root/klkl/steam-wine-natvm
# (reset = fresh overlay), seed.img attached readonly, KVM -cpu host, 2 vCPUs, ssh 127.0.0.1:2399 inside kvmhost.  RAM: NATVM_MEM (default 2048, record it in
# the receipts and use the same as the LKL core RAM).  Serial log and pid live in the private dir; stop is by exact PID.  Coordinate with other users of
# the 2399 forward via /root/klkl/natvm/OWNER.
set -u
K=${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519}; MEM=${NATVM_MEM:-2048}; W=/root/klkl/steam-wine-natvm
KH() { ssh -i "$K" -o IdentitiesOnly=yes -o BatchMode=yes kvmhost "$@"; }
case "${1:-status}" in
  reset) KH "mkdir -p $W && cd $W && { [ -f qemu.pid ] && kill -0 \$(cat qemu.pid) 2>/dev/null && echo running-stop-first && exit 1; }; rm -f overlay.qcow2 && qemu-img create -q -f qcow2 -b /root/klkl/natvm/disk.qcow2 -F qcow2 overlay.qcow2 16G && echo overlay-reset" ;;
  start) KH "mkdir -p $W && cd $W && { [ -f qemu.pid ] && kill -0 \$(cat qemu.pid) 2>/dev/null && echo already-running && exit 0; }; \
      [ -f overlay.qcow2 ] || qemu-img create -q -f qcow2 -b /root/klkl/natvm/disk.qcow2 -F qcow2 overlay.qcow2 16G; rm -f qemu.pid; \
      qemu-system-x86_64 -name steam-wine-natvm -machine pc -accel kvm -cpu host -smp ${NATVM_SMP:-2} -m $MEM -display none -serial file:$W/serial.log \
      -drive file=$W/overlay.qcow2,format=qcow2,if=virtio -drive file=/root/klkl/natvm/seed.img,format=raw,if=virtio,readonly=on \
      -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2399-:22 -device virtio-net-pci,netdev=n0 -daemonize -pidfile $W/qemu.pid && echo started pid=\$(cat $W/qemu.pid) ram=$MEM" ;;
  stop)  KH "cd $W && [ -f qemu.pid ] && P=\$(cat qemu.pid) && ps -o pid,args -p \$P | grep -q steam-wine-natvm && kill -TERM \$P; sleep 3; kill -0 \$P 2>/dev/null && echo still-alive \$P || { rm -f qemu.pid; echo stopped; }" ;;
  status) KH "cd $W 2>/dev/null && [ -f qemu.pid ] && ps -o pid,etime,args -p \$(cat qemu.pid) | cut -c1-120 || echo not-running" ;;
esac
