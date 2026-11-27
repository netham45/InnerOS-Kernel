#!/bin/sh
# Synchronize the current checkout to the dedicated KVM host without VM runtime state.
set -eu

host=${1:-kvmhost}
destination=${2:-/root/lkl-freebsd}
runtime_ssh_port=${3:-2223}
vm_port=${4:-2222}
for port_spec in "runtime SSH:$runtime_ssh_port" "management SSH:$vm_port"; do
    port_name=${port_spec%%:*}
    port=${port_spec#*:}
    case $port in
        ''|*[!0-9]*)
            echo "$port_name port must be numeric" >&2
            exit 2
            ;;
    esac
    [ "$port" -ge 1 ] && [ "$port" -le 65535 ] || {
        echo "$port_name port must be between 1 and 65535" >&2
        exit 2
    }
done
[ "$runtime_ssh_port" -ne "$vm_port" ] || {
    echo "runtime and management SSH ports must be distinct" >&2
    exit 2
}
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
archive=$(python3 -c 'import json, pathlib, sys; lock=json.loads(pathlib.Path(sys.argv[1]).read_text()); print(lock["freebsd"]["url"].rsplit("/", 1)[1])' \
    "$root/sources.lock.json")

[ -f "$root/vm/freebsd-base.qcow2" ] || {
    echo "missing $root/vm/freebsd-base.qcow2; run make fetch first" >&2
    exit 1
}
[ -f "$root/vm/$archive" ] || {
    echo "missing $root/vm/$archive; run make fetch first" >&2
    exit 1
}
command -v rsync >/dev/null 2>&1 || {
    echo "rsync is required" >&2
    exit 1
}

ssh "$host" "mkdir -p '$destination/vm' '$destination/artifacts'"
# --delete keeps source removals authoritative.  The receiver-side protect rule
# is independent of the transfer exclusion so VM state remains undeletable
# even if this command later gains broader delete semantics.
rsync --archive --no-owner --no-group --delete --links --partial --info=stats2 \
    --filter='protect /vm/***' \
    --exclude=/build/ --exclude=/artifacts/ --exclude=/vm/ \
    "$root/" "$host:$destination/"
rsync --archive --no-owner --no-group --partial --info=stats2 \
    "$root/vm/freebsd-base.qcow2" "$root/vm/$archive" \
    "$host:$destination/vm/"
# Seed only small, reviewable evidence; multi-gigabyte trace logs stay local.
rsync --archive --no-owner --no-group --ignore-existing --prune-empty-dirs \
    --exclude=/kvmhost/ --exclude=/vm-command.json --exclude=/vm-provenance.json \
    --exclude=/vm-exit.json --exclude=/image.json \
    --include='*/' --include='*.md' --include='*.json' --exclude='*' \
    "$root/artifacts/" "$host:$destination/artifacts/"
printf 'KVMHOST_SYNC_OK vm_port=%s runtime_ssh_port=%s remote_host=%s\n' \
    "$vm_port" "$runtime_ssh_port" "$host"
