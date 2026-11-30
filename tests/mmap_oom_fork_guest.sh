#!/bin/sh
# Run as root inside the SMP Ubuntu guest with stress-ng installed.
set -eu
stress=${STRESS_NG:-stress-ng}
group=/sys/fs/cgroup/lkl-mmap-oom-$$
mkdir "$group"
cleanup() {
    if [ -e "$group/cgroup.kill" ]; then
        echo 1 > "$group/cgroup.kill" || :
    fi
    rmdir "$group" || :
}
trap cleanup EXIT HUP INT TERM
echo $((256 * 1024 * 1024)) > "$group/memory.max"
echo 256 > "$group/pids.max"
# The controller remains outside the constrained cgroup, so an OOM kill
# cannot suppress the outcome check or leave pressure running indefinitely.
rc=0
timeout 60 sh -c 'echo "$$" > "$1/cgroup.procs"; exec "$2" --fork 4 --mmap 4 --mmap-bytes 96M --timeout 40s --metrics-brief' sh "$group" "$stress" || rc=$?
[ "$rc" -ne 124 ] || { echo 'fork/OOM workload timed out' >&2; exit 1; }
oom_kill=$(awk '$1 == "oom_kill" {print $2}' "$group/memory.events")
[ "${oom_kill:-0}" -gt 0 ] || { echo 'fork/OOM workload did not exercise OOM kill' >&2; exit 1; }
printf 'FORK_OOM_PASS oom_kill=%s stress_status=%s\n' "$oom_kill" "$rc"
