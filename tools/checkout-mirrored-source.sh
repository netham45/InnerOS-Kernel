#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
source_pin=$1
output=$2
while read -r source asset sha; do
    if [[ $source == "$source_pin" ]]; then
        archive="$root/.cache/ci-sources/$asset"
        python3 "$root/tools/source_cache.py" "$archive" "$asset" "$sha"
        git init -q "$output"
        tar -xzf "$archive" -C "$output/.git"
        git -C "$output" checkout -q --detach "${source_pin##*@}"
        exit
    fi
done < "$root/.github/git-sources.lock"
exit 44 # Only checked-in, public source pins are mirrored.
