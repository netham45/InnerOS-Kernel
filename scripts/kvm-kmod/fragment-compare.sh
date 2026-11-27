#!/bin/sh
# Run both selected bundles in ONE guest session. Never release fragment pins.
set -u
PATH=/sbin:/bin:/usr/sbin:/usr/bin
LC_ALL=C
export PATH LC_ALL

usage()
{
    echo 'usage: fragment-compare.sh --before-ctl PATH --before-module PATH --before-blob PATH --after-ctl PATH --after-module PATH --after-blob PATH [--prepare] [--mib 3584] [--free-every 4] [--coverage 0|1] [--ram-mib 512] [--output-dir DIR] [--boot-timeout 300] [--step-timeout 120] -- BOOT_FLAGS' >&2
    exit 2
}
before_ctl=
before_module=
before_blob=
after_ctl=
after_module=
after_blob=
prepare=0
mib=3584
free_every=4
coverage=1
ram_mib=512
output=
boot_timeout=300
step_timeout=120
separator=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --) separator=1; shift; break ;;
        --prepare) prepare=1; shift ;;
        --before-ctl|--before-module|--before-blob|--after-ctl|--after-module|--after-blob|--mib|--free-every|--coverage|--ram-mib|--output-dir|--boot-timeout|--step-timeout)
            [ "$#" -ge 2 ] || usage
            case "$1" in
                --before-ctl) before_ctl=$2 ;;
                --before-module) before_module=$2 ;;
                --before-blob) before_blob=$2 ;;
                --after-ctl) after_ctl=$2 ;;
                --after-module) after_module=$2 ;;
                --after-blob) after_blob=$2 ;;
                --mib) mib=$2 ;;
                --free-every) free_every=$2 ;;
                --coverage) coverage=$2 ;;
                --ram-mib) ram_mib=$2 ;;
                --output-dir) output=$2 ;;
                --boot-timeout) boot_timeout=$2 ;;
                --step-timeout) step_timeout=$2 ;;
            esac
            shift 2 ;;
        *) usage ;;
    esac
done
[ "$separator" -eq 1 ] || usage
for value in "$before_ctl" "$before_module" "$before_blob" "$after_ctl" "$after_module" "$after_blob"; do
    [ -n "$value" ] || usage
done
for value in "$mib" "$free_every" "$ram_mib" "$boot_timeout" "$step_timeout"; do
    case "$value" in ''|*[!0-9]*) usage ;; esac
    [ "$value" -gt 0 ] || usage
done
[ "$free_every" -ge 2 ] || usage
case "$coverage" in 0|1) ;; *) usage ;; esac
[ "$(uname -s)" = FreeBSD ] && [ "$(id -u)" = 0 ] || {
    echo 'FreeBSD guest root is required' >&2
    exit 1
}
directory=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || exit 1
[ -r "$directory/fragment-boot.sh" ] && [ -r "$directory/fragment-memory.sh" ] || exit 1
if [ -z "$output" ]; then
    output=$(mktemp -d /var/tmp/klkl-fragment-compare.XXXXXX) || exit 1
else
    case "$output" in /*) ;; *) output="$(pwd)/$output" ;; esac
    (umask 077; mkdir "$output") || exit 1
fi
status_file=$output/status.tsv
: > "$status_file"
printf 'KLKL_COMPARE_OUTPUT %s\n' "$output"
failed=0
prepare_status=not_run
before_status=not_run
after_status=not_run

finish()
{
    incoming_status=$?
    trap - EXIT HUP INT TERM
    final_status=$incoming_status
    if [ "$failed" -ne 0 ] && [ "$final_status" -eq 0 ]; then
        final_status=1
    fi
    # Incomplete or interrupted invocation is never a passing comparison.
    if [ "$before_status" != 0 ] || [ "$after_status" != 0 ]; then
        [ "$final_status" -ne 0 ] || final_status=1
    fi
    printf 'PREPARE\t%s\nBEFORE\t%s\nAFTER\t%s\nEXIT\t%s\n' \
        "$prepare_status" "$before_status" "$after_status" "$final_status" >> "$status_file"
    printf 'KLKL_COMPARE_PREPARE_STATUS %s\nKLKL_COMPARE_BEFORE_STATUS %s\nKLKL_COMPARE_AFTER_STATUS %s\nKLKL_COMPARE_RESULT %s\n' \
        "$prepare_status" "$before_status" "$after_status" "$final_status"
    exit "$final_status"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

replay()
{
    printf 'KLKL_COMPARE_STDOUT_BEGIN %s\n' "$1"
    cat "$output/$1.stdout"
    printf '\nKLKL_COMPARE_STDOUT_END %s\n' "$1"
    printf 'KLKL_COMPARE_STDERR_BEGIN %s\n' "$1"
    cat "$output/$1.stderr"
    printf '\nKLKL_COMPARE_STDERR_END %s\n' "$1"
}
measurement()
{
    side=$1
    selected_ctl=$2
    selected_module=$3
    selected_blob=$4
    shift 4
    printf 'BEGIN\t%s\n' "$side" >> "$status_file"
    printf 'KLKL_COMPARE_BEGIN %s\n' "$side"
    /bin/sh "$directory/fragment-boot.sh" --ctl "$selected_ctl" --module "$selected_module" \
        --blob "$selected_blob" --ram-mib "$ram_mib" --output-dir "$output/$side" \
        --boot-timeout "$boot_timeout" --step-timeout "$step_timeout" -- "$@" \
        > "$output/$side.stdout" 2> "$output/$side.stderr"
    child_status=$?
    case "$side" in
        before) before_status=$child_status ;;
        after) after_status=$child_status ;;
    esac
    printf 'END\t%s\t%s\n' "$side" "$child_status" >> "$status_file"
    replay "$side"
    printf 'KLKL_COMPARE_STATUS %s %s\n' "$side" "$child_status"
    [ "$child_status" -eq 0 ] || failed=1
    # A zero process exit alone cannot establish that INIT/BOOT actually ran.
    # Require the child complete-receipt protocol, with BOOT numeric zero.
    awk -F '\t' '
        $1 == "INIT" { init_n++; init_status = $2; if (NF != 2) malformed = 1 }
        $1 == "BOOT" { boot_n++; boot_status = $2; if (NF != 2) malformed = 1 }
        $1 == "EXIT" { exit_n++; exit_status = $2; if (NF != 2) malformed = 1 }
        END {
            if (malformed || init_n != 1 || boot_n != 1 || exit_n != 1 ||
                init_status != "0" || boot_status != "0" || exit_status != "0")
                exit 1
        }
    ' "$output/$side/status.tsv" > "$output/$side.receipt.stdout" 2> "$output/$side.receipt.stderr"
    receipt_status=$?
    printf 'END\t%s_receipt\t%s\n' "$side" "$receipt_status" >> "$status_file"
    printf 'KLKL_COMPARE_STATUS %s_receipt %s\n' "$side" "$receipt_status"
    cat "$output/$side.receipt.stderr" >&2
    [ "$receipt_status" -eq 0 ] || failed=1
    return 0
}

if [ "$prepare" -eq 1 ]; then
    printf 'BEGIN\tprepare\n' >> "$status_file"
    printf 'KLKL_COMPARE_BEGIN prepare\n'
    /bin/sh "$directory/fragment-memory.sh" prepare --mib "$mib" --free-every "$free_every" \
        --coverage "$coverage" > "$output/prepare.stdout" 2> "$output/prepare.stderr"
    prepare_status=$?
    printf 'END\tprepare\t%s\n' "$prepare_status" >> "$status_file"
    replay prepare
    printf 'KLKL_COMPARE_STATUS prepare %s\n' "$prepare_status"
    [ "$prepare_status" -eq 0 ] || failed=1
else
    printf 'SKIP\tprepare\tnot_requested\n' >> "$status_file"
    printf 'KLKL_COMPARE_STATUS prepare not_run\n'
fi
# Deliberately no short circuit: after is attempted even if before fails.
# Both children inherit this same guest, retain all old pins and share flags.
measurement before "$before_ctl" "$before_module" "$before_blob" "$@"
measurement after "$after_ctl" "$after_module" "$after_blob" "$@"
exit 0
