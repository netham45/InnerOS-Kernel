#!/bin/bash
# vm-place.sh LOCK SLOT MIB COMMAND...: runs a test with a VM of its own (kvm-kmod.py --slot SLOT --mem-mib MIB) under /root/lanes/LOCK.lock (game or small).
# It waits for the memory without the lock, and the VM is gone before the lock is: whatever comes next waits without holding memory.
# Installed on kvmhost as /root/lanes/vm.
lock=$1 slot=$2 mib=$3; shift 3
others() { ps -C qemu-system-x86_64 -o args= | awk -v own="klkl-slot$slot" '{ own_vm = 0; m = 0; for (i = 1; i < NF; i++) { if ($i == "-name" && $(i + 1) == own) own_vm = 1; if ($i == "-m") m = $(i + 1) } if (!own_vm) sum += m } END { print sum + 0 }'; }
# as scripts/kvm-kmod/remote.py asks: all VMs together leave 4 GiB of the machine, and 2 GiB stay available
fits() { awk -v mib="$mib" -v others="$(others)" '{ m[$1] = $2 / 1024 } END { exit !(others + mib <= m["MemTotal:"] - 4096 && m["MemAvailable:"] >= mib + 2048) }' /proc/meminfo; }
qemu() { pgrep -f "^qemu-system-x86_64 -name klkl-slot$slot "; }
gone() {
    pid=$(qemu) || return
    kill $pid; for _ in $(seq 100); do qemu > /dev/null || return; sleep 0.1; done; kill -9 $pid
}
exec 7>> "/root/lanes/slot$slot.lock"; flock 7
exec 8>> "/root/lanes/$lock.lock"
while :; do
    until fits; do sleep 5; done
    flock -s /root/lanes/first.lock true    # a desktop run that waits for this lock goes first: it holds first.lock meanwhile
    flock 8
    fits && flock -sn /root/lanes/first.lock true && break
    flock -u 8
done
trap gone EXIT; trap 'exit 143' TERM HUP; trap 'exit 130' INT
"$@" 7>&- 8>&-
