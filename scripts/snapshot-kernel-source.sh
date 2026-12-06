#!/usr/bin/env bash
# Usage: scripts/snapshot-kernel-source.sh SOURCE_REPO SOURCE_REV CLEAN_DEST_CHECKOUT
# Preserve tracked nested build/ sources; omit only generated top-level build/ and artifacts/.
set -euo pipefail

if (( $# != 3 )); then
    echo "Usage: $0 SOURCE_REPO SOURCE_REV CLEAN_DEST_CHECKOUT" >&2
    exit 2
fi
source_repo=$1
source_rev=$2
dest=$3
if [[ $(git -C "$dest" rev-parse --is-inside-work-tree) != true ]] ||
   [[ -n $(git -C "$dest" status --porcelain) ]]; then
    echo 'destination must be a clean Git checkout' >&2
    exit 2
fi
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT

git -C "$source_repo" archive "$source_rev" | tar -x -C "$scratch"
rsync -a --delete --exclude='/.git/' --exclude='/build/' --exclude='/artifacts/' \
    --exclude='/scripts/snapshot-kernel-source.sh' \
    "$scratch/" "$dest/"
