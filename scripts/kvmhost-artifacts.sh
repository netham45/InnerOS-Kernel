#!/bin/sh
# Pull structured KVM-host evidence and its raw command logs into this checkout.
set -eu

host=${1:-kvmhost}
source_root=${2:-/root/lkl-freebsd}
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
command -v rsync >/dev/null 2>&1 || {
    echo "rsync is required" >&2
    exit 1
}
destination=$root/artifacts/kvmhost
mkdir -p "$destination"
rsync --archive --prune-empty-dirs \
    --include='*/' --include='*.md' --include='*.json' --include='*.log' \
    --include='*.txt' --exclude='*' \
    "$host:$source_root/artifacts/" "$destination/"
