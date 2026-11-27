#!/bin/sh
# Run as root inside the benchmark guest; writes no data outside this guest.
set -eu
trace=/sys/kernel/tracing
report=/var/log/ps5wl-trace.log
lock=/run/ps5wl-trace-capture.lock
umask 077
if ! mkdir "$lock" 2>/dev/null; then
    printf 'trace_unix=%s status=busy\n' "$(date +%s)" >> "$report"
    exit 1
fi
mountability=already_mounted
saved="$lock/event-states"
: > "$saved"
old_on=
old_clock=
old_size=
cleanup() {
    if [ -n "$old_on" ]; then
        printf '0\n' > "$trace/tracing_on"
        while read -r enabled previous; do
            printf '%s\n' "$previous" > "$enabled"
        done < "$saved"
        if [ -n "$old_clock" ]; then
            printf '%s\n' "$old_clock" > "$trace/trace_clock"
        fi
        if [ -n "$old_size" ]; then
            printf '%s\n' "$old_size" > "$trace/buffer_size_kb"
        fi
        printf '%s\n' "$old_on" > "$trace/tracing_on"
    fi
    rm -f "$saved"
    rmdir "$lock"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
if [ ! -f "$trace/tracing_on" ]; then
    mkdir -p "$trace"
    if ! mount -t tracefs tracefs "$trace" 2>/dev/null; then
        printf 'trace_unix=%s status=tracefs_unavailable\n' "$(date +%s)" >> "$report"
        exit 1
    fi
    mountability=mounted
fi
old_on=$(cat "$trace/tracing_on")
old_clock=$(awk -F '[][]' '{print $2}' "$trace/trace_clock")
old_size=$(cat "$trace/buffer_size_kb")
printf '0\n' > "$trace/tracing_on"
printf '256\n' > "$trace/buffer_size_kb"
if [ -f "$trace/events/sched/sched_switch/enable" ]; then
    event=$trace/events/sched/sched_switch/enable
    printf '%s %s\n' "$event" "$(cat "$event")" >> "$saved"
    printf '1\n' > "$event"
fi
if [ -f "$trace/events/sched/sched_wakeup/enable" ]; then
    event=$trace/events/sched/sched_wakeup/enable
    printf '%s %s\n' "$event" "$(cat "$event")" >> "$saved"
    printf '1\n' > "$event"
fi
for event in "$trace"/events/irq/*/enable "$trace"/events/syscalls/*/enable; do
    [ -f "$event" ] || continue
    printf '%s %s\n' "$event" "$(cat "$event")" >> "$saved"
    printf '1\n' > "$event"
done
if [ -n "$old_clock" ]; then
    case "$(cat "$trace/trace_clock")" in
        *x86-tsc*) printf 'x86-tsc\n' > "$trace/trace_clock" ;;
    esac
fi
clock=$(awk -F '[][]' '{print $2}' "$trace/trace_clock")
: > "$trace/trace"
printf '1\n' > "$trace/tracing_on"
start=$(date +%s)
sleep 10
printf '0\n' > "$trace/tracing_on"
printf 'trace_unix=%s duration_s=10 tracefs=%s clock=%s status=complete\n' "$start" "$mountability" "$clock" >> "$report"
awk '
    /^[[:space:]]*#/ {next}
    {
        count++
        if (index($0, "sched_switch:")) sw++
        else if (index($0, "sched_wakeup:")) wake++
        else if (index($0, "irq_")) irq++
        else if (index($0, "sys_enter_") || index($0, "sys_exit_")) sys++
        if (sample++ < 48) print "sample=" substr($0, 1, 220)
    }
    END {
        printf "trace_events=%d sched_switch=%d sched_wakeup=%d irq=%d syscalls=%d\n", count, sw, wake, irq, sys
    }
' "$trace/trace" >> "$report"
