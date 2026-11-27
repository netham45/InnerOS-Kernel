#!/bin/bash
# fixtures/steam/run-native.sh KIND TAG : the control run on the native Linux VM (starts it when needed; leaves it running).
HERE=$(cd "$(dirname "$0")" && pwd); "$HERE/native-vm.sh" start
for i in $(seq 1 60); do ssh -J kvmhost -p 2399 -i ${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519} -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR ubuntu@127.0.0.1 true 2>/dev/null && break; sleep 5; done
mkdir -p "$HERE/../../artifacts/steam/native-$2"; echo "vm_ram_mib=${NATVM_MEM:-2048} cpus=2 cpu=host" > "$HERE/../../artifacts/steam/native-$2/setup.txt"
exec "$HERE/run-guest.sh" 2399 "$1" "native-$2"
