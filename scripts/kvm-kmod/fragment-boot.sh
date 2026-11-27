#!/bin/sh
# Guest-only measurement. No VM lifecycle actions and NO fragmenter unload.
# status.tsv is append-only: BEGIN without END means a step never returned.
set -u
PATH=/sbin:/bin:/usr/sbin:/usr/bin
LC_ALL=C
export PATH LC_ALL

usage()
{
    echo 'usage: fragment-boot.sh --ctl PATH --module PATH --blob PATH [--ram-mib 512] [--output-dir DIR] [--boot-timeout 300] [--step-timeout 120] -- BOOT_FLAGS' >&2
    exit 2
}
ctl=
module=
blob=
ram_mib=512
output=
boot_timeout=300
step_timeout=120
separator=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --) separator=1; shift; break ;;
        --ctl|--module|--blob|--ram-mib|--output-dir|--boot-timeout|--step-timeout)
            [ "$#" -ge 2 ] || usage
            case "$1" in
                --ctl) ctl=$2 ;;
                --module) module=$2 ;;
                --blob) blob=$2 ;;
                --ram-mib) ram_mib=$2 ;;
                --output-dir) output=$2 ;;
                --boot-timeout) boot_timeout=$2 ;;
                --step-timeout) step_timeout=$2 ;;
            esac
            shift 2 ;;
        *) usage ;;
    esac
done
[ "$separator" -eq 1 ] && [ -n "$ctl" ] && [ -n "$module" ] && [ -n "$blob" ] || usage
for value in "$ram_mib" "$boot_timeout" "$step_timeout"; do
    case "$value" in ''|*[!0-9]*) usage ;; esac
    [ "$value" -gt 0 ] || usage
done
[ "$(uname -s)" = FreeBSD ] && [ "$(id -u)" = 0 ] || {
    echo 'FreeBSD guest root is required' >&2
    exit 1
}
# Resolve inputs before any side effects; caller owns bundle compatibility.
case "$ctl" in /*) ;; *) ctl="$(pwd)/$ctl" ;; esac
case "$module" in /*) ;; *) module="$(pwd)/$module" ;; esac
case "$blob" in /*) ;; *) blob="$(pwd)/$blob" ;; esac
[ -x "$ctl" ] && [ -s "$module" ] && [ -s "$blob" ] || {
    echo 'executable ctl and nonempty module/blob inputs are required' >&2
    exit 1
}
if [ -z "$output" ]; then
    output=$(mktemp -d /var/tmp/klkl-fragment-boot.XXXXXX) || exit 1
else
    # Refuse an existing directory so no prior receipt can become stale evidence.
    case "$output" in /*) ;; *) output="$(pwd)/$output" ;; esac
    (umask 077; mkdir "$output") || exit 1
fi
status_file=$output/status.tsv
: > "$status_file"
printf 'KLKL_BOOT_OUTPUT %s\n' "$output"
failed=0
owned_loader=0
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

cleanup()
{
    incoming_status=$?
    trap - EXIT HUP INT TERM
    if [ "$owned_loader" -eq 1 ]; then
        # RESET returns the core to BOOTING; HALT it once more before unload.
        # Try every cleanup operation even if a previous one fails.
        ctl_step state_before_cleanup state
        for kind in build core lease perf census tasks; do
            ctl_step "snapshot_$kind" snapshot "$kind"
        done
        ctl_step logs_before_cleanup logs
        ctl_step halt halt
        ctl_step state_after_halt state
        ctl_step logs_after_halt logs
        ctl_step reset reset
        ctl_step halt_after_reset halt
        ctl_step state_after_reset_halt state
        required unload timeout -k 10 -s TERM "$step_timeout" kldunload lkl_loader
        capture loader_after kldstat -q -n lkl_loader
        loader_after=$?
        case "$loader_after" in
            1) ;;
            *) failed=1 ;;
        esac
    else
        for label in halt reset halt_after_reset unload; do
            skip "$label" not_owned
        done
    fi
    required fragment_after kldstat -q -n klkl_fragment
    required fragment_status_after sysctl -n debug.klkl_fragment.status
    if [ -f "$output/fragment_status_before.stdout" ]; then
        required identical_pins cmp -s "$output/fragment_status_before.stdout" "$output/fragment_status_after.stdout"
    else
        skip identical_pins no_before_snapshot
        failed=1
    fi
    required free_after sysctl -n vm.stats.vm.v_free_count
    required buddy_after sysctl -n vm.phys_free
    required dmesg_after dmesg
    required malloc_after vmstat -m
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

required fragment_before kldstat -q -n klkl_fragment || exit 1
required fragment_status_entry sysctl -n debug.klkl_fragment.status || exit 1
capture loader_before kldstat -q -n lkl_loader
loader_before=$?
case "$loader_before" in
    1) ;;
    0) echo 'Refusing stale loaded lkl_loader; it was not unloaded' >&2; exit 1 ;;
    *) echo 'Cannot establish whether lkl_loader is loaded' >&2; exit 1 ;;
esac
required ctl_sha256 sha256 -q "$ctl" || exit 1
required module_sha256 sha256 -q "$module" || exit 1
required blob_sha256 sha256 -q "$blob" || exit 1
required dmesg_before dmesg || exit 1
required malloc_before vmstat -m || exit 1
required install_blob install -m 0644 "$blob" /boot/modules/lkl-core.bin || exit 1
required installed_blob_sha256 sha256 -q /boot/modules/lkl-core.bin || exit 1
# From here this invocation owns any loader made visible by its kldload.
owned_loader=1
required load timeout -k 10 -s TERM "$step_timeout" kldload "$module" || exit 1
ctl_step init init
init_status=$?
[ "$init_status" -eq 0 ] || exit 1
required fragment_status_before_sweep sysctl -n debug.klkl_fragment.status || exit 1
# Keep every old pin. This one post-INIT sweep may add pins; bank the complete
# native address receipt even if the sweep reports failure. Never sweep BOOT.
required fragment_sweep sysctl debug.klkl_fragment.sweep=1
sweep_status=$?
required fragment_last_sweep_pins sysctl -n debug.klkl_fragment.last_sweep_pins
sweep_pins_status=$?
required fragment_status_before sysctl -n debug.klkl_fragment.status
pin_status=$?
[ "$sweep_status" -eq 0 ] && [ "$sweep_pins_status" -eq 0 ] && [ "$pin_status" -eq 0 ] || exit 1
required free_before sysctl -n vm.stats.vm.v_free_count || exit 1
required buddy_before sysctl -n vm.phys_free || exit 1
required page_size_before sysctl -n hw.pagesize || exit 1
# The guest has no Python requirement. Validate the complete native 11/14
# table grammar here; every pool, list and domain contributes to this gate.
# Neither a missing table nor an unknown/truncated line means zero free runs.
required buddy_gate awk -v page_size="$(cat "$output/page_size_before.stdout")" '
    function invalid(reason) {
        print "KLKL_BOOT_BUDDY_PARSE_ERROR line=" NR " " reason
        bad = 1
        exit 2
    }
    function complete_table() {
        if (have_table && (state != "rows" || next_order != -1))
            invalid("incomplete table")
        if (have_table)
            tables++
    }
    function trimmed(value) {
        sub(/^[ \t]+/, "", value)
        sub(/[ \t]+$/, "", value)
        return value
    }
    BEGIN {
        if (page_size !~ /^[0-9]+$/ || page_size < 1024)
            invalid("invalid native page size")
    }
    {
        line = trimmed($0)
        if (line == "")
            next
        if (line ~ /^DOMAIN [0-9]+:$/) {
            complete_table()
            if (have_domain && domain_lists == 0)
                invalid("domain without free lists")
            domain = line
            sub(/^DOMAIN /, "", domain)
            sub(/:$/, "", domain)
            if (domain in domains)
                invalid("duplicate domain")
            domains[domain] = 1
            have_domain = 1
            have_table = 0
            domain_lists = 0
            state = "list"
            next
        }
        if (line ~ /^FREE LIST [0-9]+:$/) {
            complete_table()
            if (!have_domain)
                invalid("free list without domain")
            list = line
            sub(/^FREE LIST /, "", list)
            sub(/:$/, "", list)
            key = domain SUBSEP list
            if (key in lists)
                invalid("duplicate free list")
            lists[key] = 1
            domain_lists++
            have_table = 1
            state = "header"
            next_order = -2
            next
        }
        if (state == "header" && line ~ /^ORDER[ \t]+\(SIZE\)[ \t]*[|][ \t]*NUMBER$/) {
            state = "pools"
            next
        }
        if (state == "pools") {
            n = split(line, columns, /[|]/)
            if (trimmed(columns[1]) != "" || n < 2)
                invalid("missing pool columns")
            for (i = 2; i <= n; i++) {
                value = trimmed(columns[i])
                if (value !~ /^POOL[ \t]+[0-9]+$/)
                    invalid("unknown pool column")
                sub(/^POOL[ \t]+/, "", value)
                if (value + 0 != i - 2)
                    invalid("noncontiguous pool columns")
            }
            pools = n - 1
            state = "separator"
            next
        }
        if (state == "separator" && line ~ /^[- \t]+$/ && line ~ /-/) {
            state = "rows"
            next
        }
        if (state != "rows" || line !~ /^[0-9]+[ \t]+\([ \t]*[0-9]+K\)[ \t]*[|]/)
            invalid("unrecognized buddy line")
        n = split(line, columns, /[|]/)
        if (n != pools + 1)
            invalid("pool column count changed")
        geometry = trimmed(columns[1])
        gsub(/[()K]/, " ", geometry)
        if (split(trimmed(geometry), dimensions, /[ \t]+/) != 2)
            invalid("unknown order geometry")
        order = dimensions[1] + 0
        size_kib = dimensions[2] + 0
        if (next_order == -2) {
            if (order < 2 || order > 30)
                invalid("invalid highest order")
            if (tables == 0)
                max_order = order
            if (order != max_order)
                invalid("inconsistent highest order")
            next_order = order
        }
        if (order != next_order || size_kib * 1024 != page_size * 2 ^ order)
            invalid("missing or inconsistent buddy order")
        next_order--
        for (i = 2; i <= n; i++) {
            value = trimmed(columns[i])
            if (value !~ /^[0-9]+$/)
                invalid("unknown free-run count")
            counts[order] += value
            free_pages += value * 2 ^ order
            if (order >= 2)
                high_runs += value
            if (order >= 3)
                order3_plus += value
        }
    }
    END {
        if (bad)
            exit 2
        complete_table()
        if (tables == 0 || !have_domain || domain_lists == 0)
            invalid("missing buddy tables")
        printf "KLKL_BOOT_BUDDY_RUNS order0=%.0f order1=%.0f order2=%.0f order3_plus=%.0f free_pages_from_runs=%.0f\n", counts[0], counts[1], counts[2], order3_plus, free_pages
        if (high_runs != 0)
            exit 1
    }
' "$output/buddy_before.stdout" || exit 1
# INIT, preparation and all snapshots are OUTSIDE this clock. time's real
# value measures only the BOOT ctl process, never SSH or harness recovery.
required boot timeout -k 10 -s TERM "$boot_timeout" /usr/bin/time -p -o "$output/boot.time" \
    "$ctl" boot --ram-mib "$ram_mib" "$@"
boot_status=$?
if [ -s "$output/boot.time" ]; then
    printf 'KLKL_BOOT_TIME_BEGIN\n'
    cat "$output/boot.time"
    printf '\nKLKL_BOOT_TIME_END\n'
    # Keep an absent/invalid real field unknown, not an invented zero latency.
    boot_seconds=$(awk '$1 == "real" && $2 ~ /^[0-9]+([.][0-9]+)?$/ && NF == 2 { n++; value=$2 } END { if (n == 1) print value; else exit 1 }' "$output/boot.time")
    time_status=$?
    printf 'KLKL_BOOT_STATUS time_parse %s\n' "$time_status"
    printf 'END\ttime_parse\t%s\n' "$time_status" >> "$status_file"
    if [ "$time_status" -eq 0 ]; then
        printf 'KLKL_BOOT_WALL_SECONDS %s\n' "$boot_seconds"
        printf 'BOOT_WALL_SECONDS\t%s\n' "$boot_seconds" >> "$status_file"
    else
        failed=1
    fi
else
    skip time_parse unavailable
    failed=1
fi
exit "$boot_status"
