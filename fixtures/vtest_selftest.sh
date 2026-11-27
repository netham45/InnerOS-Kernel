#!/bin/sh
# vtest_selftest.sh - native self-test of fixtures/vtest_peer.c against fixtures/vtest_client.c on the workstation (Linux), warning-free build included.
# usage: fixtures/vtest_selftest.sh [WORKDIR]   (default: a fresh mktemp -d, removed at the end)
# Every client run prints its JSON line; the script exits non-zero at the first run whose "ok" is not true, or when a build warns.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)}
own=0; [ $# -eq 0 ] && own=1
mkdir -p "$work/d" || exit 2
peerpid=
fail=0
stop() { [ -n "$peerpid" ] && kill "$peerpid" 2>/dev/null; wait "$peerpid" 2>/dev/null; peerpid=; }
start() { stop; rm -f "$work/d/vt"; "$work/peer" "$work/d" vt --log "$work/peer.log" "$@" >"$work/peer.out" 2>&1 & peerpid=$!; i=0; while [ ! -S "$work/d/vt" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; }
run() { want=$1; shift; out=$("$work/client" "$work/d/vt" "$@") ; echo "$out" | cut -c1-300
  case "$out" in *'"ok":true'*) got=true;; *) got=false;; esac
  [ "$got" = "$want" ] || { echo "UNEXPECTED ok=$got for: $*" >&2; fail=1; }; }
for tool in peer client; do
  src=vtest_$tool.c; opt=; [ $tool = peer ] && opt=-pthread
  out=$(gcc -std=gnu11 -O2 -g -Wall -Wextra $opt -o "$work/$tool" "$here/$src" 2>&1) || { echo "$out"; exit 2; }
  [ -z "$out" ] || { echo "WARNINGS in $src:"; echo "$out"; fail=1; }
done
gcc -std=gnu11 -O2 -g -static -pthread -fno-pie -no-pie -Wall -Wextra -o "$work/gpu_probe" "$here/gpu_probe.c" 2>&1 | grep . && fail=1
start; run true selftest; run true caps --expect-builtin; run true ctx 50; run true sync
run true blob 67108864 1; run true blob 4096 500; run true script
start --delay-ms 25; run true fence 4 12
start --max-ctx 4; run true maxctx 4
start --doorbell keep; run true selftest
"$work/peer" --print-capset | head -c 40; echo
for kind in idle fence blob; do start; run true lost $kind "$peerpid"; done
start; run true lost inflight
start --refuse-context; run false handshake 1000
start --capset-file /dev/null 2>/dev/null; run false handshake 500
kill -USR1 "$peerpid" 2>/dev/null; sleep 0.2; stop
grep '"ev":"violation"' "$work/peer.log" >/dev/null && echo "(violations logged by the refusal runs only)"
[ $own -eq 1 ] && rm -rf "$work"
[ $fail -eq 0 ] && echo "vtest self-test OK" || { echo "vtest self-test FAILED" >&2; exit 1; }
