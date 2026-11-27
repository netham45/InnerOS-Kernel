#!/bin/sh
set -u

ROOT=/run/ps5-lmbench
export PATH="$ROOT:$PATH"
export ENOUGH=1000
export LOOP_O=0
export TIMING_O=0
DATA=/tmp/ps5-lmbench-data
cd /tmp

# Keep each lmbench child short and make every line independently parseable.
run_lmbench() {
    tool=$1
    shift
    "$ROOT/$tool" "$@" 2>&1 |
        while IFS= read -r line; do
            printf 'lmbench %s %s\n' "$tool" "$line"
        done > /dev/kmsg
}

printf 'lmbench begin enough_us=%s repetitions=1\n' "$ENOUGH" > /dev/kmsg
dd if=/dev/zero of="$DATA" bs=1M count=1 status=none
cp "$ROOT/hello" /tmp/hello
chmod 755 /tmp/hello

for mode in null read write stat fstat open; do
    if [ "$mode" = null ]; then
        run_lmbench lat_syscall -N 1 "$mode"
    else
        run_lmbench lat_syscall -N 1 "$mode" "$DATA"
    fi
done
for mode in install catch; do
    run_lmbench lat_sig -N 1 "$mode"
done
run_lmbench lat_sig -N 1 prot "$DATA"
{ "$ROOT/guest-signal-return"; printf 'exit_status=%s\n' "$?"; } 2>&1 |
    while IFS= read -r line; do
        printf 'lmbench guest-signal-return %s\n' "$line"
    done > /dev/kmsg
run_lmbench lat_pipe -N 1
run_lmbench lat_unix -N 1

"$ROOT/lat_tcp" -s >/dev/null 2>&1
sleep 0.1
run_lmbench lat_tcp -N 1 127.0.0.1
run_lmbench lat_tcp -S 127.0.0.1
"$ROOT/lat_connect" -s >/dev/null 2>&1
sleep 0.1
run_lmbench lat_connect -N 1 127.0.0.1
run_lmbench lat_connect -S 127.0.0.1
"$ROOT/lat_udp" -s >/dev/null 2>&1
sleep 0.1
run_lmbench lat_udp -N 1 127.0.0.1
run_lmbench lat_udp -S 127.0.0.1

for mode in fork exec shell; do
    run_lmbench lat_proc -N 1 "$mode"
done
run_lmbench lat_ctx -N 1 -s 0 2
run_lmbench lat_ctx -N 1 -s 16 2
run_lmbench lat_mmap -N 1 1m "$DATA"
run_lmbench lat_pagefault -N 1 "$DATA"
run_lmbench lat_fs -N 1 -s 0 -n 16 /tmp
run_lmbench lat_select -N 1 -n 16 file
run_lmbench lat_fcntl -N 1
run_lmbench bw_pipe -N 1 -m 4k -M 1m
run_lmbench bw_unix -N 1 -m 4k -M 1m
run_lmbench bw_mem -N 1 1m rd
run_lmbench bw_mem -N 1 1m cp
run_lmbench bw_file_rd -N 1 1m io_only "$DATA"

rm -f "$DATA" /tmp/hello
printf 'lmbench total status=complete invocations=35 enough_us=%s repetitions=1\n' "$ENOUGH" > /dev/kmsg
