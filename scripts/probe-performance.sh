#!/bin/sh
set -u

if [ "$#" -ne 3 ]; then
    echo "usage: $0 RUNTIME TRANSLATED_RUNNER ROOTFS" >&2
    exit 2
fi
runtime=$1
runner=$2
rootfs=$3
if [ "${LKL_ROOTFS_ISOLATED:-}" != "$rootfs" ]; then
    exec python3 scripts/rootfs_isolation.py run \
        --canonical "$rootfs" --prefix desktop-performance-rootfs \
        --marker DESKTOP_PERFORMANCE_CANONICAL_ROOTFS_SHA256 -- \
        "$0" "$runtime" "$runner" @ROOTFS@
fi

work=/tmp/lkl-performance-$$
mkdir -p "$work" || exit 1
trap 'rm -rf "$work"' EXIT HUP INT TERM
cpu_count=$(sysctl -n hw.ncpu) || exit 1
printf '{"event":"performance_environment","logical_cpus":%s,"supervisor_affinity":"scheduler"}\n' "$cpu_count"

run_startup()
{
    label=$1
    log="$work/startup-$label.log"
    env LKL_SYSCALL_TRACE=0 LKL_EXEC_ATTRIBUTION=1 \
        LKL_TRANSLATION_PROFILE=1 \
        "$runtime" "$runner" "$rootfs" exec /bin/sh -c \
        'i=0; while [ "$i" -lt 8 ]; do /bin/true || exit $?; i=$((i + 1)); done' \
        >"$log" 2>&1
    runtime_status=$?
    cat "$log"
    if [ "$runtime_status" -ne 0 ]; then
        echo "STARTUP_${label}_RUNTIME_STATUS=$runtime_status" >&2
        return "$runtime_status"
    fi
    python3 scripts/summarize-performance.py --label "$label" "$log"
}

printf '%s\n' STAGE_E_COLD_BEGIN
run_startup cold || exit $?
printf '%s\n' STAGE_E_WARM_BEGIN
run_startup warm || exit $?

native_log="$work/ls-native.log"
guest_log="$work/ls-translated.log"
LC_ALL=C /usr/bin/time -p -o "$native_log" /bin/ls -R /usr >/dev/null 2>&1
native_status=$?
cat "$native_log"
if [ "$native_status" -ne 0 ]; then
    echo "NATIVE_LS_STATUS=$native_status" >&2
    exit "$native_status"
fi
env LKL_SYSCALL_TRACE=0 \
    "$runtime" "$runner" "$rootfs" exec /bin/bash -c \
    'export LC_ALL=C; TIMEFORMAT="LKL_LS_SECONDS=%R"; time /bin/ls -R /usr >/dev/null' \
    >"$guest_log" 2>&1
guest_status=$?
cat "$guest_log"
if [ "$guest_status" -ne 0 ]; then
    echo "TRANSLATED_LS_STATUS=$guest_status" >&2
    exit "$guest_status"
fi
python3 scripts/check-ls-performance.py "$native_log" "$guest_log"
