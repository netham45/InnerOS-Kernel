#!/bin/sh
# Benchmark image only: sustained local APT, bytecode compilation, and file-copy I/O.
set -u
repo=/opt/ps5wl-benchmark
source_list=$repo/apt.sources
apt_opts="-o Dir::Etc::sourcelist=$source_list -o Dir::Etc::sourceparts=- -o DPkg::Lock::Timeout=120"
output=/var/log/ps5wl-bench-load-actions.log
work=/var/tmp/ps5wl-benchmark
mkdir -p "$work"
mark() {
    printf 'bench_load unix_s=%s action=%s result=%s %s\n' "$(date +%s)" "$1" "$2" "${3:-}"
}
run_action() {
    action=$1
    shift
    action_log=$work/$action.last.log
    mark "$action" begin
    if timeout -k 5s 120s "$@" > "$action_log" 2>&1; then
        cat "$action_log" >> "$output"
        mark "$action" ok
    else
        rc=$?
        cat "$action_log" >> "$output"
        mark "$action" error "rc=$rc"
        tail -n 12 "$action_log" | while IFS= read -r line; do
            mark "$action" diagnostic "line=$(printf '%.320s' "$line")"
        done
    fi
}
# The graphics half logs its own timestamped actions as the auto-logged-in desktop user.
# Relaying both halves through the existing benchmark log makes them visible to
# the PS5 core's already-running read-only guest profiler follower.
tail -n +1 -F /home/ps5bench/ps5wl-graphics.log &
relay_pid=$!
trap 'kill "$relay_pid" 2>/dev/null || :; wait "$relay_pid" 2>/dev/null || :' EXIT
mark load_service begin
cycle=0
while :; do
    cycle=$((cycle + 1))
    mark cycle begin "index=$cycle"
    run_action apt_update apt-get $apt_opts update
    run_action apt_read apt-cache $apt_opts stats
    # APT can discard a local Packages entry when stock PackageKit refreshes
    # lists concurrently; an explicit local .deb keeps a real APT/dpkg
    # reinstall workload without relying on that transient index filename.
    run_action apt_local_install apt-get $apt_opts -y install --reinstall "$repo/repo/ps5wl-bench-load_1.0_all.deb"
    run_action compile_python python3 -m compileall -f -q /usr/lib/python3.12
    run_action file_source dd if=/dev/urandom "of=$work/source.bin" bs=1M count=64 status=none
    run_action file_copy cp -- "$work/source.bin" "$work/copy.bin"
    run_action file_verify cmp -s "$work/source.bin" "$work/copy.bin"
    rm -f "$work/source.bin" "$work/copy.bin"
    mark cycle end "index=$cycle"
    sleep 10
done
