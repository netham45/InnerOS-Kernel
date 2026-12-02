#!/usr/bin/env bash
# Run on kvmhost with storage-deep-dive/up.py from a sealed source archive and matching blob.
set -euo pipefail
source_tree=$(realpath "${1:?source archive path}")
blob=$(realpath "${2:?sealed blob path}")
label=${3:?unique result label}
iterations=${4:-3}
[[ $label =~ ^[A-Za-z0-9_-]+$ && $iterations =~ ^[1-9][0-9]*$ ]]
root=/root/klkl-smp
out=$root/storage-deep-dive/$label
port=2342
key=/root/klkl/id_ed25519
marker=$root/.quiet-window
owner="select_swap_refault $label $$"
mkdir "$out"
exec > >(tee "$out/runner.log") 2>&1
export PATH=$root/bin:$PATH KVM_KMOD_KEY=$key K6_BOOT_EXTRA='--ncpus 8'
ssh_args=(-i "$key" -o BatchMode=yes -o ConnectTimeout=3 -o IdentitiesOnly=yes -o StrictHostKeyChecking=accept-new -o "UserKnownHostsFile=$out/known_hosts")
finish() {
    rc=$?
    trap - EXIT
    if (( started )); then
        (cd "$source_tree" && python3 scripts/core-interactive.py down --slot 4 --host 127.0.0.1 --reset-slot) >"$out/down.log" 2>&1 || rc=1
        for proof in 'HALT=0' 'RESET=0' 'UNLOAD=0' 'slot reset rc 0' '"stopped": true'; do
            grep -Fq "$proof" "$out/down.log" || rc=1
        done
    fi
    if grep -Fxq "$owner" "$marker" 2>/dev/null; then rm -- "$marker"; fi
    exit "$rc"
}
exec 9>"$root/.build.lock"
flock 9
[[ ! -e $marker ]] || { echo 'Quiet window in use'; exit 75; }
[[ ! -e /root/klkl/slot4/qemu.pid ]] || { echo 'Slot 4 in use'; exit 75; }
(set -o noclobber; printf '%s\n' "$owner" > "$marker")
trap finish EXIT
started=1
python3 "$root/storage-deep-dive/up.py" "$source_tree" "$blob" --slot 4 --smp 8 </dev/null >"$out/up.log" 2>&1
for ((ready=0; ready<45; ready++)); do
    if ssh "${ssh_args[@]}" -p "$port" ubuntu@127.0.0.1 'test "$(nproc)" = 8' </dev/null >"$out/ready.log" 2>&1; then break; fi
    sleep 1
done
(( ready<45 )) || { cat "$out/ready.log"; exit 1; }
cc -std=gnu11 -O2 -pthread -Wall -Wextra -Werror "$source_tree/tests/guest/select_swap_refault.c" -o "$out/select_swap_refault"
ssh "${ssh_args[@]}" -p "$port" ubuntu@127.0.0.1 'cat >/tmp/select_swap_refault && chmod +x /tmp/select_swap_refault' <"$out/select_swap_refault"
ssh "${ssh_args[@]}" -p "$port" ubuntu@127.0.0.1 'swapon --show' </dev/null >"$out/swap.log"
for ((i=1; i<=iterations; i++)); do
    ssh "${ssh_args[@]}" -p "$port" ubuntu@127.0.0.1 'timeout -k 2s 40s /tmp/select_swap_refault' </dev/null >"$out/iteration-$i.log" 2>&1 || {
        rc=$?
        cat "$out/iteration-$i.log"
        exit "$rc"
    }
done
echo "PASS: $iterations iterations, source $source_tree, blob $blob"
