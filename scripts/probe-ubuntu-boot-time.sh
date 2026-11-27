#!/bin/sh
# Capture systemd boot attribution through the developer-to-guest SSH hop.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

jump=${LKL_SSH_JUMP_HOST:-kvmhost}
host_port=${LKL_HOST_SOCKET_SSH_PORT:-2223}
guest_user=${LKL_SSH_USER:-ubuntu}
guest_key=${LKL_SSH_PROBE_KEY:-build/lkl-ssh-pid1}
prefix=${LKL_BOOT_PROFILE_PREFIX:-artifacts/kvmhost/ubuntu-boot-time}
runtime_source=${LKL_BOOT_RUNTIME_SOURCE:-remote}
runtime_log=${LKL_BOOT_RUNTIME_LOG:-/home/builder/lkl-freebsd/artifacts/ubuntu-pid1-first-boot-runtime.log}
runtime_port=${LKL_BOOT_RUNTIME_SSH_PORT:-${VM_PORT:-2222}}
runtime_user=${LKL_BOOT_RUNTIME_SSH_USER:-builder}
runtime_key=${LKL_BOOT_RUNTIME_SSH_KEY:-vm/id_ed25519}
command_timeout=${LKL_BOOT_PROFILE_COMMAND_TIMEOUT_SECONDS:-60}

validate_port() {
    case $2 in
        ''|*[!0-9]*)
            echo "$1 must be a numeric TCP port" >&2
            exit 2
            ;;
    esac
    if [ "$2" -lt 1 ] || [ "$2" -gt 65535 ]; then
        echo "$1 must be between 1 and 65535" >&2
        exit 2
    fi
}
validate_timeout() {
    case $1 in
        ''|*[!0-9]*)
            echo "LKL_BOOT_PROFILE_COMMAND_TIMEOUT_SECONDS must be numeric" >&2
            exit 2
            ;;
    esac
    if [ "$1" -lt 1 ] || [ "$1" -gt 600 ]; then
        echo "LKL_BOOT_PROFILE_COMMAND_TIMEOUT_SECONDS must be between 1 and 600" >&2
        exit 2
    fi
}
validate_port LKL_HOST_SOCKET_SSH_PORT "$host_port"
validate_port LKL_BOOT_RUNTIME_SSH_PORT "$runtime_port"
validate_timeout "$command_timeout"
case $runtime_source in
    local|remote) ;;
    *)
        echo "LKL_BOOT_RUNTIME_SOURCE must be local or remote" >&2
        exit 2
        ;;
esac
[ -f "$guest_key" ] || {
    echo "probe-provisioned guest SSH key not found: $guest_key" >&2
    exit 2
}
if [ "$runtime_source" = local ]; then
    [ -f "$runtime_log" ] || {
        echo "runtime log not found: $runtime_log" >&2
        exit 2
    }
else
    [ -f "$runtime_key" ] || {
        echo "FreeBSD VM SSH key not found: $runtime_key" >&2
        exit 2
    }
fi
chmod 0600 "$guest_key"
[ "$runtime_source" = local ] || chmod 0600 "$runtime_key"
mkdir -p "$(dirname -- "$prefix")"

status_record=$prefix.status.txt
time_output=$prefix.time.txt
blame_output=$prefix.blame.txt
critical_output=$prefix.critical-chain.txt
plot_output=$prefix.plot.svg
unit_output=$prefix.unit-times.tsv
timeline_output=$prefix.process-timeline.jsonl
process_output=$prefix.process-times.tsv
runtime_profile_output=$prefix.runtime-profile.jsonl
summary_output=$prefix.summary.md
runtime_raw=$prefix.runtime-source.tmp
rm -f "$status_record" "$time_output" "$blame_output" \
    "$critical_output" "$plot_output" "$unit_output" \
    "$timeline_output" "$process_output" "$runtime_profile_output" \
    "$summary_output" "$runtime_raw" "$prefix".*.stderr

printf 'BOOT_PROFILE_BEGIN jump=%s guest_port=%s guest_user=%s runtime_source=%s runtime_log=%s command_timeout=%s\n' \
    "$jump" "$host_port" "$guest_user" "$runtime_source" "$runtime_log" \
    "$command_timeout" >"$status_record"

profile_status=0
record_status() {
    printf '%s_STATUS=%s\n' "$1" "$2" >>"$status_record"
    if [ "$2" -ne 0 ]; then
        profile_status=1
    fi
}
guest_ssh() {
    timeout -k 5 "$command_timeout" \
        ssh -T -J "$jump" -p "$host_port" -i "$guest_key" \
            -o BatchMode=yes -o IdentitiesOnly=yes \
            -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
            -o ConnectTimeout=15 "$guest_user"@127.0.0.1 "$@"
}
capture_guest() {
    capture_name=$1
    capture_file=$2
    shift 2
    set +e
    guest_ssh "$@" >"$capture_file" 2>"$prefix.$capture_name.stderr"
    capture_status=$?
    set -e
    record_status "$capture_name" "$capture_status"
}

capture_guest ANALYZE_TIME "$time_output" \
    'LC_ALL=C systemd-analyze time --no-pager'
capture_guest ANALYZE_BLAME "$blame_output" \
    'LC_ALL=C systemd-analyze blame --no-pager'
capture_guest CRITICAL_CHAIN "$critical_output" \
    'LC_ALL=C systemd-analyze critical-chain multi-user.target --no-pager'
capture_guest PLOT "$plot_output" \
    'LC_ALL=C systemd-analyze plot'

set +e
guest_ssh 'LC_ALL=C sh -s' >"$unit_output" \
    2>"$prefix.UNIT_TIMES.stderr" <<'GUEST_UNITS'
set -u
blame=$(systemd-analyze blame --no-pager) || exit $?
tmp=/tmp/lkl-boot-profile.$$
trap 'rm -f "$tmp"' EXIT HUP INT TERM
printf '%s\n' "$blame" | sed -n '1,10p' >"$tmp" || exit $?
printf 'rank\tunit\tblame_wall\tblame_seconds\tcpu_nsec\tcpu_seconds\tcpu_wall_percent\tactive_enter_usec\texec_wall_usec\tresult\n'
rank=0
status=0
while IFS= read -r line; do
    [ -n "$line" ] || continue
    rank=$((rank + 1))
    unit=${line##* }
    wall=${line%" $unit"}
    wall=$(printf '%s\n' "$wall" | awk '{$1=$1; print}')
    wall_seconds=$(awk -v value="$wall" '
        BEGIN {
            total = 0
            valid = 1
            count = split(value, fields, / +/)
            for (index = 1; index <= count; index++) {
                field = fields[index]
                if (field ~ /min$/) {
                    sub(/min$/, "", field)
                    total += field * 60
                } else if (field ~ /ms$/) {
                    sub(/ms$/, "", field)
                    total += field / 1000
                } else if (field ~ /us$/) {
                    sub(/us$/, "", field)
                    total += field / 1000000
                } else if (field ~ /h$/) {
                    sub(/h$/, "", field)
                    total += field * 3600
                } else if (field ~ /s$/) {
                    sub(/s$/, "", field)
                    total += field
                } else {
                    valid = 0
                }
            }
            if (valid) printf "%.6f", total
            else printf "na"
        }')
    properties=$(systemctl show "$unit" \
        -p CPUUsageNSec -p ActiveEnterTimestampMonotonic \
        -p ExecMainStartTimestampMonotonic \
        -p ExecMainExitTimestampMonotonic -p Result) || {
        status=1
        continue
    }
    cpu=$(printf '%s\n' "$properties" | awk -F= '$1 == "CPUUsageNSec" { print $2 }')
    active=$(printf '%s\n' "$properties" | awk -F= '$1 == "ActiveEnterTimestampMonotonic" { print $2 }')
    exec_start=$(printf '%s\n' "$properties" | awk -F= '$1 == "ExecMainStartTimestampMonotonic" { print $2 }')
    exec_exit=$(printf '%s\n' "$properties" | awk -F= '$1 == "ExecMainExitTimestampMonotonic" { print $2 }')
    result=$(printf '%s\n' "$properties" | awk -F= '$1 == "Result" { print $2 }')
    case $cpu in ''|'[not set]'|*[!0-9]*) cpu=na; cpu_seconds=na ;;
        *) cpu_seconds=$(awk -v value="$cpu" 'BEGIN { printf "%.6f", value / 1000000000 }') ;;
    esac
    case $cpu_seconds:$wall_seconds in
        na:*|*:na) cpu_wall_percent=na ;;
        *) cpu_wall_percent=$(awk -v cpu="$cpu_seconds" -v wall="$wall_seconds" \
            'BEGIN { if (wall > 0) printf "%.2f", cpu * 100 / wall; else printf "na" }') ;;
    esac
    case $active in ''|*[!0-9]*) active=na ;; esac
    case $exec_start:$exec_exit in
        *[!0-9:]*|:*|*:) exec_wall=na ;;
        *)
            if [ "$exec_exit" -ge "$exec_start" ]; then
                exec_wall=$((exec_exit - exec_start))
            else
                exec_wall=na
            fi
            ;;
    esac
    [ -n "$result" ] || result=na
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
        "$rank" "$unit" "$wall" "$wall_seconds" "$cpu" "$cpu_seconds" \
        "$cpu_wall_percent" "$active" "$exec_wall" "$result"
done <"$tmp"
exit "$status"
GUEST_UNITS
unit_status=$?
set -e
record_status UNIT_TIMES "$unit_status"

set +e
multi_user_usec=$(guest_ssh \
    'systemctl show multi-user.target -p ActiveEnterTimestampMonotonic --value' \
    2>"$prefix.MULTI_USER_TIME.stderr")
multi_user_status=$?
set -e
case $multi_user_usec in
    ''|*[!0-9]*) multi_user_status=1 ;;
    0) multi_user_status=1 ;;
esac
record_status MULTI_USER_TIME "$multi_user_status"
if [ "$multi_user_status" -eq 0 ]; then
    multi_user_seconds=$(awk -v value="$multi_user_usec" \
        'BEGIN { printf "%.6f", value / 1000000 }')
    printf 'MULTI_USER_TARGET_USEC=%s\nMULTI_USER_TARGET_SECONDS=%s\n' \
        "$multi_user_usec" "$multi_user_seconds" >>"$status_record"
else
    multi_user_seconds=unavailable
fi

set +e
if [ "$runtime_source" = local ]; then
    cat "$runtime_log" >"$runtime_raw"
    runtime_source_status=$?
else
    timeout -k 5 "$command_timeout" \
        ssh -T -J "$jump" -p "$runtime_port" -i "$runtime_key" \
            -o BatchMode=yes -o IdentitiesOnly=yes \
            -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
            -o ConnectTimeout=15 "$runtime_user"@127.0.0.1 \
            "cat -- '$runtime_log'" >"$runtime_raw" \
        2>"$prefix.RUNTIME_SOURCE.stderr"
    runtime_source_status=$?
fi
set -e
record_status RUNTIME_SOURCE "$runtime_source_status"

if [ "$runtime_source_status" -eq 0 ]; then
    set +e
    python3 - "$runtime_raw" "$timeline_output" "$process_output" \
        "$runtime_profile_output" <<'PY'
import json
from pathlib import Path
import sys

source = Path(sys.argv[1])
destination = Path(sys.argv[2])
process_destination = Path(sys.argv[3])
profile_destination = Path(sys.argv[4])
selected = []
profile_records = []
processes = {}
exact = {
    "linux_exec_commit",
    "linux_process_fork",
    "linux_process_exec",
    "linux_process_exit",
    "linux_process_reap",
    "linux_process_resources_reclaimed",
}
profile_exact = {
    "call_attribution_begin",
    "call_attribution_end",
    "call_attribution_syscall",
    "call_attribution_worker",
    "generator_critical_path",
    "lkl_disk_read_attribution",
    "transport_phase_attribution",
    "ubuntu_runtime_configuration",
    "worker_cpu_profile",
}

def process(pid):
    return processes.setdefault(pid, {
        "pid": pid,
        "parent": "",
        "native": "",
        "path": "",
        "fork_ms": "",
        "exec_ms": "",
        "exit_ms": "",
        "reap_ms": "",
        "live": "",
        "stage": "",
        "clock": "host_monotonic",
    })

def milliseconds(record, milliseconds_key, nanoseconds_key):
    if nanoseconds_key in record:
        return record[nanoseconds_key] / 1_000_000
    return record.get(milliseconds_key, "")

def path_from_hex(value):
    try:
        decoded = bytes.fromhex(value).decode(errors="backslashreplace")
    except (ValueError, TypeError):
        return ""
    return decoded.replace("\t", "\\t").replace("\r", "\\r").replace("\n", "\\n")

for raw in source.read_text(errors="replace").splitlines():
    if not raw.startswith("{"):
        continue
    try:
        record = json.loads(raw)
    except json.JSONDecodeError:
        continue
    event = record.get("event", "")
    if event.startswith("process_timeline") or event in exact:
        selected.append(json.dumps(record, separators=(",", ":")))
    if event.startswith("supervisor_profile_") or event in profile_exact:
        profile_records.append(json.dumps(record, separators=(",", ":")))
    if event == "process_timeline":
        item = process(record["pid"])
        item.update(
            parent=record.get("parent_pid", ""),
            native=record.get("native_worker", ""),
            path=path_from_hex(record.get("path_hex", "")),
            fork_ms=milliseconds(record, "", "fork_ns"),
            exec_ms=milliseconds(record, "", "exec_ns"),
            exit_ms=milliseconds(record, "", "exit_ns"),
            reap_ms=milliseconds(record, "", "reap_ns"),
            live=record.get("live", ""),
            stage=record.get("stage", ""),
            clock="runtime_relative",
        )
    elif event == "linux_process_fork":
        item = process(record["child"])
        item["parent"] = record.get("parent", "")
        item["native"] = record.get("native_child", "")
        item["fork_ms"] = record.get("observed_ms", "")
    elif event == "linux_exec_commit":
        item = process(record["pid"])
        item["native"] = record.get("native_worker", item["native"])
        item["path"] = path_from_hex(record.get("path_hex", ""))
        item["exec_ms"] = record.get("observed_ms", "")
    elif event == "linux_process_exec":
        item = process(record["pid"])
        item["native"] = record.get("native_worker", item["native"])
        if item["exec_ms"] == "":
            item["exec_ms"] = record.get("observed_ms", "")
    elif event == "linux_process_exit":
        item = process(record["pid"])
        item["exit_ms"] = record.get("observed_ms", "")
        item["live"] = False
    elif event == "linux_process_reap":
        item = process(record["pid"])
        item["reap_ms"] = milliseconds(record, "", "observed_ns")
    elif event == "linux_process_resources_reclaimed":
        item = process(record["pid"])
        item["native"] = record.get("native_worker", item["native"])

destination.write_text("".join(line + "\n" for line in selected))
profile_destination.write_text(
    "".join(line + "\n" for line in profile_records)
)
with process_destination.open("w") as output:
    output.write(
        "pid\tparent_pid\tnative_worker\tpath\tfork_ms\texec_ms\t"
        "exit_ms\treap_ms\trun_wall_ms\tlive\tstage\tclock\n"
    )
    for pid in sorted(processes):
        item = processes[pid]
        run_wall = ""
        start = item["exec_ms"]
        if not isinstance(start, (int, float)) or start <= 0:
            start = item["fork_ms"]
        if (
            isinstance(start, (int, float))
            and isinstance(item["exit_ms"], (int, float))
            and item["exit_ms"] > 0
            and item["exit_ms"] >= start
        ):
            run_wall = item["exit_ms"] - start
        values = [
            item["pid"], item["parent"], item["native"], item["path"],
            item["fork_ms"], item["exec_ms"], item["exit_ms"],
            item["reap_ms"], run_wall, item["live"], item["stage"],
            item["clock"],
        ]
        output.write("\t".join(str(value) for value in values) + "\n")
raise SystemExit(0 if selected and processes else 1)
PY
    timeline_status=$?
    set -e
else
    : >"$timeline_output"
    printf 'pid\tparent_pid\tnative_worker\tpath\tfork_ms\texec_ms\texit_ms\treap_ms\trun_wall_ms\tlive\tstage\tclock\n' >"$process_output"
    : >"$runtime_profile_output"
    timeline_status=1
fi
rm -f "$runtime_raw"
record_status PROCESS_TIMELINE "$timeline_status"

plot_validation_status=0
if [ ! -s "$plot_output" ] || ! grep -a -q '<svg' "$plot_output"; then
    plot_validation_status=1
fi
record_status PLOT_VALIDATION "$plot_validation_status"

{
    printf '# Ubuntu boot profile\n\n'
    printf -- '- `multi-user.target`: **%s seconds** after kernel start\n' \
        "$multi_user_seconds"
    printf -- '- Runtime process records: **%s**\n\n' \
        "$(wc -l <"$timeline_output" | tr -d ' ')"
    printf '## Top 10 units: activation wall vs CPU\n\n'
    printf '| Rank | Unit | Activation wall | CPU seconds | CPU/wall | Exec wall µs | Result |\n'
    printf '|---:|---|---:|---:|---:|---:|---|\n'
    awk -F '\t' 'NR > 1 { ratio = $7 == "na" ? "na" : $7 "%"; printf "| %s | `%s` | %s | %s | %s | %s | %s |\n", $1, $2, $3, $6, ratio, $9, $10 }' \
        "$unit_output"
    printf '\n`CPUUsageNSec` is cumulative at capture time; for services still running it may include post-activation CPU.\n'
    printf '\n## Captures\n\n'
    printf -- '- `systemd-analyze time`: `%s`\n' "$time_output"
    printf -- '- `systemd-analyze blame`: `%s`\n' "$blame_output"
    printf -- '- `systemd-analyze critical-chain multi-user.target`: `%s`\n' \
        "$critical_output"
    printf -- '- `systemd-analyze plot`: `%s`\n' "$plot_output"
    printf -- '- Runtime process timeline: `%s`\n' "$timeline_output"
    printf -- '- Runtime process wall table: `%s`\n' "$process_output"
    printf -- '- Runtime CPU/I/O attribution: `%s`\n' "$runtime_profile_output"
} >"$summary_output"

printf 'BOOT_PROFILE_STATUS=%s\n' "$profile_status" >>"$status_record"
cat "$status_record"
cat "$summary_output"
exit "$profile_status"
