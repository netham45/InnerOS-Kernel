#!/bin/sh
# Differential test + microbenchmark of mapping_registry_apply on overlapping/unordered batches.
set -e
here=$(cd "$(dirname "$0")" && pwd); root=$(dirname "$here")
tmp=$(mktemp -d)
cc -O2 -g -fsanitize=address,undefined -Wall -Wextra -I"$root/include" -I"$root/host/freebsd" -o "$tmp/t" "$here/registry_seq_diff.c" -DSANITIZED
"$tmp/t" | head -1
cc -O2 -Wall -Wextra -I"$root/include" -I"$root/host/freebsd" -o "$tmp/t" "$here/registry_seq_diff.c"
"$tmp/t"
rm -rf "$tmp"
