#!/bin/sh
# FreeBSD 11 root, one BOOT per invocation; no VM lifecycle or calibration loop.
# Usage and receipt format are documented here so this runner is self-contained.
# The selected ctl/module/blob must be a compatible bundle. BOOT_FLAGS are
# forwarded unchanged (pass --perf explicitly). No wired fixture is permitted.
# Anonymous fixture geometry is evidence, NOT an order>=2 zero-run gate:
# unwired retained pages can move/page out, and MADV_FREE need not reclaim now.
# status.tsv is append-only: BEGIN without END means a command never returned.
# Each command has raw .argv (one argument per line), .stdout and .stderr files.
# Only boot.time measures latency; preparation/receipts/cleanup are outside it.
# A timed-out BOOT has timeout's actual status, not an invented ctl exit status;
# boot.time may be unavailable if time itself is terminated. Cleanup is best
# effort and bounded per command, but an unkillable kernel wait cannot be reaped
# by any shell deadline. Do not run concurrent loader owners in this guest.
set -u
PATH=/sbin:/bin:/usr/sbin:/usr/bin
LC_ALL=C
export PATH LC_ALL

usage()
{
    echo 'usage: movable-boot.sh --ctl PATH --module PATH --blob PATH --fixture PATH --mib N --stride N --keep N [--ram-mib 512] --output-dir DIR [--boot-timeout 180] [--step-timeout 30] -- BOOT_FLAGS' >&2
    exit 2
}
ctl=
module=
blob=
fixture=
mib=
stride=
keep=
ram_mib=512
output=
boot_timeout=180
step_timeout=30
prepare_timeout=180
separator=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --) separator=1; shift; break ;;
        --ctl|--module|--blob|--fixture|--mib|--stride|--keep|--ram-mib|--output-dir|--boot-timeout|--step-timeout)
            [ "$#" -ge 2 ] || usage
            case "$1" in
                --ctl) ctl=$2 ;;
                --module) module=$2 ;;
                --blob) blob=$2 ;;
                --fixture) fixture=$2 ;;
                --mib) mib=$2 ;;
                --stride) stride=$2 ;;
                --keep) keep=$2 ;;
                --ram-mib) ram_mib=$2 ;;
                --output-dir) output=$2 ;;
                --boot-timeout) boot_timeout=$2 ;;
                --step-timeout) step_timeout=$2 ;;
            esac
            shift 2 ;;
        *) usage ;;
    esac
done
[ "$separator" -eq 1 ] && [ -n "$ctl" ] && [ -n "$module" ] &&
    [ -n "$blob" ] && [ -n "$fixture" ] && [ -n "$output" ] || usage
for value in "$mib" "$stride" "$keep" "$ram_mib" "$boot_timeout" "$step_timeout"; do
    case "$value" in ''|*[!0-9]*) usage ;; esac
done
for value in "$mib" "$stride" "$ram_mib" "$boot_timeout" "$step_timeout"; do
    [ "$value" -gt 0 ] || usage
done
# The fixture is authoritative for valid keep/stride geometry, including any
# supported zero/full-retention control. Its errors must never cause a fallback.
[ "$(uname -s)" = FreeBSD ] && [ "$(id -u)" = 0 ] || {
    echo 'FreeBSD guest root is required' >&2
    exit 1
}
case "$ctl" in /*) ;; *) ctl="$(pwd)/$ctl" ;; esac
case "$module" in /*) ;; *) module="$(pwd)/$module" ;; esac
case "$blob" in /*) ;; *) blob="$(pwd)/$blob" ;; esac
case "$fixture" in /*) ;; *) fixture="$(pwd)/$fixture" ;; esac
case "$output" in /*) ;; *) output="$(pwd)/$output" ;; esac
case "$0" in /*) runner_source=$0 ;; *) runner_source="$(pwd)/$0" ;; esac
[ -x "$ctl" ] && [ -s "$module" ] && [ -s "$blob" ] &&
    [ -x "$fixture" ] && [ -r "$runner_source" ] || {
    echo 'Readable runner source and executable ctl/fixture, nonempty module/blob are required' >&2
    exit 1
}
# mkdir refuses any existing path, including a prior measurement or symlink.
(umask 077; mkdir "$output") || exit 1
status_file=$output/status.tsv
: > "$status_file"
printf 'KLKL_MOVABLE_BOOT_OUTPUT %s\n' "$output"
failed=0
owned_loader=0
fixture_pid=
init_status=not_run
boot_status=not_run

capture()
{
    label=$1
    shift
    printf 'BEGIN\t%s\n' "$label" >> "$status_file"
    printf 'KLKL_BOOT_BEGIN %s\n' "$label"
    printf '%s\n' "$@" > "$output/$label.argv"
    "$@" > "$output/$label.stdout" 2> "$output/$label.stderr"
    command_status=$?
    printf 'END\t%s\t%s\n' "$label" "$command_status" >> "$status_file"
    printf 'KLKL_BOOT_STDOUT_BEGIN %s\n' "$label"
    cat "$output/$label.stdout"
    printf '\nKLKL_BOOT_STDOUT_END %s\n' "$label"
    printf 'KLKL_BOOT_STDERR_BEGIN %s\n' "$label"
    cat "$output/$label.stderr"
    printf '\nKLKL_BOOT_STDERR_END %s\n' "$label"
    printf 'KLKL_BOOT_STATUS %s %s\n' "$label" "$command_status"
    return "$command_status"
}
required()
{
    capture "$@"
    required_status=$?
    [ "$required_status" -eq 0 ] || failed=1
    return "$required_status"
}
ctl_step()
{
    ctl_label=$1
    shift
    required "$ctl_label" timeout -k 10 -s TERM "$step_timeout" "$ctl" "$@"
}
skip()
{
    printf 'SKIP\t%s\t%s\n' "$1" "$2" >> "$status_file"
    printf 'KLKL_BOOT_STATUS %s %s\n' "$1" "$2"
}
fixture_live()
{
    # kill -0 alone also accepts a zombie; inspect process state first.
    required "$1" timeout -k 10 -s TERM "$step_timeout" /bin/sh -c '
        state=$(ps -p "$1" -o stat=) || exit "$?"
        printf "%s\n" "$state"
        case "$state" in ""|*Z*) exit 1 ;; esac
        kill -0 "$1"
    ' movable-fixture-live "$fixture_pid"
}
geometry()
{
    required "free_$1" sysctl -n vm.stats.vm.v_free_count
    required "buddy_$1" sysctl -n vm.phys_free
    required "vmstat_$1" vmstat
    required "malloc_$1" vmstat -m
}
cleanup()
{
    incoming_status=$?
    trap - EXIT HUP INT TERM
    # Preserve BOOT/failure state before the first destructive cleanup action.
    # Never query/control a loader found present before our own load attempt.
    if [ "$owned_loader" -eq 1 ]; then
        ctl_step state_before_cleanup state
        for kind in build core lease perf; do
            ctl_step "snapshot_$kind" snapshot "$kind"
        done
        ctl_step logs_before_cleanup logs
    else
        for snapshot in state_before_cleanup snapshot_build snapshot_core snapshot_lease snapshot_perf logs_before_cleanup; do
            skip "$snapshot" not_owned
        done
    fi
    if [ -n "$fixture_pid" ]; then
        required fixture_status_after cat "$output/fixture.status.json"
        fixture_live fixture_alive_after
        required fixture_vm_after ps -p "$fixture_pid" -o pid= -o stat= -o rss= -o vsz= -o command=
    else
        skip fixture_status_after not_started
        skip fixture_alive_after not_started
        skip fixture_vm_after not_started
    fi
    geometry after
    required dmesg_after dmesg
    if [ "$owned_loader" -eq 1 ]; then
        # RESET returns the core to BOOTING: HALT again even if RESET fails.
        # Attempt every operation, including when INIT or BOOT never returned.
        ctl_step halt halt
        ctl_step state_after_halt state
        ctl_step logs_after_halt logs
        ctl_step reset reset
        ctl_step halt_after_reset halt
        ctl_step state_after_reset_halt state
        required unload timeout -k 10 -s TERM "$step_timeout" kldunload lkl_loader
        capture loader_after kldstat -q -n lkl_loader
        loader_after=$?
        case "$loader_after" in 1) ;; *) failed=1 ;; esac
    else
        for operation in halt reset halt_after_reset unload; do
            skip "$operation" not_owned
        done
    fi
    # Stop only our direct child, and only after loader cleanup was attempted.
    # ps notices zombies so the bounded wait does not depend on kill -0 alone.
    if [ -n "$fixture_pid" ]; then
        capture fixture_term kill -TERM "$fixture_pid"
        required fixture_stopped timeout -k 1 -s TERM "$step_timeout" /bin/sh -c '
            while kill -0 "$1" 2>/dev/null; do
                state=$(ps -p "$1" -o stat=) || exit 0
                case "$state" in ""|*Z*) exit 0 ;; esac
                sleep 1
            done
        ' movable-fixture-stop "$fixture_pid"
        stop_status=$?
        if [ "$stop_status" -ne 0 ]; then
            capture fixture_kill kill -KILL "$fixture_pid"
        else
            skip fixture_kill exited_after_term
        fi
        capture fixture_reap wait "$fixture_pid"
        fixture_status=$?
        printf 'END\tfixture\t%s\n' "$fixture_status" >> "$status_file"
        printf 'KLKL_BOOT_FIXTURE_STATUS %s\n' "$fixture_status"
        [ "$fixture_status" -eq 0 ] || failed=1
        required fixture_stdout cat "$output/fixture.stdout"
        required fixture_stderr cat "$output/fixture.stderr"
    else
        for operation in fixture_term fixture_stopped fixture_kill fixture_reap; do
            skip "$operation" not_started
        done
    fi
    final_status=$incoming_status
    if [ "$failed" -ne 0 ] && [ "$final_status" -eq 0 ]; then
        final_status=1
    fi
    printf 'INIT\t%s\nBOOT\t%s\nEXIT\t%s\n' "$init_status" "$boot_status" "$final_status" >> "$status_file"
    printf 'KLKL_BOOT_INIT_STATUS %s\nKLKL_BOOT_BOOT_STATUS %s\n' "$init_status" "$boot_status"
    printf 'KLKL_BOOT_RESULT %s\n' "$final_status"
    exit "$final_status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Refusals happen before fixture allocation, blob installation, or loader calls.
capture loader_before kldstat -q -n lkl_loader
loader_before=$?
case "$loader_before" in
    1) ;;
    0) echo 'Refusing stale loaded lkl_loader; it was not unloaded' >&2; exit 1 ;;
    *) echo 'Cannot establish whether lkl_loader is loaded' >&2; exit 1 ;;
esac
capture wired_before kldstat -q -n klkl_fragment
wired_before=$?
case "$wired_before" in
    1) ;;
    0) echo 'Refusing existing wired klkl_fragment; it was not unloaded' >&2; exit 1 ;;
    *) echo 'Cannot establish whether klkl_fragment is loaded' >&2; exit 1 ;;
esac
required uname uname -a || exit "$?"
required kernel_version sysctl kern.version kern.osrelease kern.osreldate || exit "$?"
required runner_source cp "$runner_source" "$output/movable-boot.source.sh" || exit "$?"
required runner_sha256 sha256 -q "$output/movable-boot.source.sh" || exit "$?"
required ctl_sha256 sha256 -q "$ctl" || exit "$?"
required module_sha256 sha256 -q "$module" || exit "$?"
required blob_sha256 sha256 -q "$blob" || exit "$?"
required fixture_sha256 sha256 -q "$fixture" || exit "$?"
if [ -r "$fixture.c" ]; then
    required fixture_source cp "$fixture.c" "$output/memory_movable.source.c" || exit "$?"
    required fixture_source_sha256 sha256 -q "$output/memory_movable.source.c" || exit "$?"
else
    # Binary identity is mandatory; unavailable adjacent source is explicit.
    skip fixture_source adjacent_source_unavailable
    skip fixture_source_sha256 adjacent_source_unavailable
fi
required dmesg_before dmesg || exit "$?"
required page_size_before sysctl -n hw.pagesize || exit "$?"
printf 'PREPARE_TIMEOUT\t%s\nBOOT_TIMEOUT\t%s\nSTEP_TIMEOUT\t%s\n' "$prepare_timeout" "$boot_timeout" "$step_timeout" >> "$status_file"

printf 'BEGIN\tfixture\n' >> "$status_file"
printf '%s\n' "$fixture" --mib "$mib" --stride "$stride" --keep "$keep" \
    --status-file "$output/fixture.status.json" --pid-file "$output/fixture.pid" > "$output/fixture.argv"
"$fixture" --mib "$mib" --stride "$stride" --keep "$keep" \
    --status-file "$output/fixture.status.json" --pid-file "$output/fixture.pid" \
    > "$output/fixture.stdout" 2> "$output/fixture.stderr" &
fixture_pid=$!
printf 'FIXTURE_PID\t%s\n' "$fixture_pid" >> "$status_file"
required fixture_ready timeout -k 1 -s TERM "$prepare_timeout" /bin/sh -c '
    while :; do
        state=$(ps -p "$2" -o stat=) || exit 1
        case "$state" in ""|*Z*) exit 1 ;; esac
        kill -0 "$2" || exit "$?"
        [ ! -s "$1" ] || exit 0
        sleep 1
    done
' movable-fixture-ready "$output/fixture.status.json" "$fixture_pid" || exit "$?"
required fixture_pid_matches /bin/sh -c '
    recorded=$(cat "$1") || exit "$?"
    printf "%s\n" "$recorded"
    [ "$recorded" = "$2" ]
' movable-fixture-pid "$output/fixture.pid" "$fixture_pid" || exit "$?"
required fixture_status_ready cat "$output/fixture.status.json" || exit "$?"
required install_blob install -m 0644 "$blob" /boot/modules/lkl-core.bin || exit "$?"
required installed_blob_sha256 sha256 -q /boot/modules/lkl-core.bin || exit "$?"
required installed_blob_matches cmp -s "$blob" /boot/modules/lkl-core.bin || exit "$?"
# The entry check established absence; from this attempt we own loader cleanup.
owned_loader=1
required load timeout -k 10 -s TERM "$step_timeout" kldload "$module" || exit "$?"
ctl_step init init
init_status=$?
[ "$init_status" -eq 0 ] || exit "$init_status"
geometry before
[ "$failed" -eq 0 ] || exit 1
required fixture_vm_before ps -p "$fixture_pid" -o pid= -o stat= -o rss= -o vsz= -o command= || exit "$?"
required fixture_status_before cat "$output/fixture.status.json" || exit "$?"
# This is the last preparation operation: require a live, non-zombie fixture
# immediately before entering the BOOT clock. No buddy geometry acceptance gate.
fixture_live fixture_alive_before_boot || exit "$?"
required boot timeout -k 10 -s TERM "$boot_timeout" /usr/bin/time -p -o "$output/boot.time" \
    "$ctl" boot --ram-mib "$ram_mib" "$@"
boot_status=$?
if [ -s "$output/boot.time" ]; then
    required boot_time cat "$output/boot.time"
    required time_parse awk '
        $1 == "real" && $2 ~ /^[0-9]+([.][0-9]+)?$/ && NF == 2 { n++; value=$2 }
        END { if (n == 1) print value; else exit 1 }
    ' "$output/boot.time"
    time_status=$?
    if [ "$time_status" -eq 0 ]; then
        boot_seconds=$(cat "$output/time_parse.stdout")
        printf 'KLKL_BOOT_WALL_SECONDS %s\n' "$boot_seconds"
        printf 'BOOT_WALL_SECONDS\t%s\n' "$boot_seconds" >> "$status_file"
    fi
else
    skip time_parse unavailable
    failed=1
fi
exit "$boot_status"
