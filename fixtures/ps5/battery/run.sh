#!/bin/sh
# BusyBox ash PID-1 child. BAT_ROOT/BAT_HOST are for the host's real-Linux sandbox.
set -u
root=${BAT_ROOT:-}
case_dir="$root/bat"
PATH="$case_dir/bin:$root/bin:/usr/bin"
export PATH
tmp=${BAT_TMP:-/tmp}
BAT_IO="$case_dir/io"
export BAT_IO
BAT_HELPER="$case_dir/bin/linux_cases"
export BAT_HELPER
kmsg=${BAT_KMSG:-/dev/kmsg}
pass=0 fail=0 skip=0 total=0
bat_emit() {
    printf '%s\n' "$*"
    if [ -w "$kmsg" ]; then printf '<6>%s\n' "$*" >> "$kmsg"; fi
}
bat_report() {
    id=$1 verdict=$2 detail=${3:-}
    total=$((total + 1))
    case "$verdict" in PASS) pass=$((pass + 1));; FAIL) fail=$((fail + 1));; SKIP) skip=$((skip + 1));; *) exit 2;; esac
    if [ -n "$detail" ]; then bat_emit "BAT: $id $verdict $detail"; else bat_emit "BAT: $id $verdict"; fi
}
bat_check_output() {
    test_id=$1 test_out=$2
    [ -f "$case_dir/manifest.checks" ] || return 0
    while IFS='|' read -r check_id kind key value; do
        [ "$check_id" = "$test_id" ] || continue
        if [ "$kind" = literal ]; then
            grep -Fq -- "$key" "$test_out" || return 1
        elif [ "$kind" = counter ]; then
            awk -v key="$key" -v expected="$value" '
              { if (match($0, "\"" key "\"[[:space:]]*:[[:space:]]*[0-9]+")) {
                  n=substr($0,RSTART,RLENGTH); sub(/^.*:/,"",n); gsub(/[[:space:]]/,"",n);
                  if (expected == ">0" ? n+0 > 0 : n+0 == expected+0) found=1
              }}
              END { exit !found }' "$test_out" || return 1
        fi
    done < "$case_dir/manifest.checks"
    return 0
}
bat_kmod_confinement_skip() {
    [ "$1" -eq 1 ] && [ "$2" -eq 0 ] || return 1
    grep -Fq '"check":"cross_cpu_available","skipped":true,"reason":"cpu confinement unavailable on this target"' "$3" || return 1
    grep -Fq '"check":"pthreads_cross_cpu_futex","ok":false' "$3" || return 1
    # Only an early pin failure may skip.  Once the cross-CPU exercise starts,
    # its failures are real failures even if another thread could not pin.
    if grep -Fq '"check":"cross_cpu_futex"' "$3"; then return 1; fi
    for check in arch_prctl pthread_cancel busy_sigalrm faults_and_avx; do
        grep -Fq "\"check\":\"$check\",\"ok\":true" "$3" || return 1
    done
}
# This process always consumes a child's exit status (not the pipeline's or tee's).
# A timeout exit 137 is always classified as timeout; other signals report exit status.
bat_run() {
    id=$1 class=$2 seconds=$3 expected=$4; shift 4
    out="$tmp/bat-output-$$"
    before_fail=$fail
    if [ "${BAT_HANG:-}" = "$id" ]; then set -- sleep 9999; seconds=1; fi
    case ",${BAT_MUTATE:-}," in *,"$id",*) expected=99;; esac
    if [ "$class" = ltp ]; then
        mkdir -p "$case_dir/work" || { bat_report "$id" FAIL 'cannot create ext4 LTP workdir'; return; }
        TMPDIR="$case_dir/work" timeout -s KILL "$seconds" "$@" > "$out" 2>&1
    else
        timeout -s KILL "$seconds" "$@" > "$out" 2>&1
    fi
    rc=$?
    if [ "$rc" -eq 137 ] || [ "$rc" -eq 124 ]; then
        bat_report "$id" FAIL timeout
    elif [ "$class" = ltp ]; then
        bad=$(grep -c 'TFAIL' "$out" || :)
        good=$(grep -c 'TPASS' "$out" || :)
        conf=$(grep -c 'TCONF' "$out" || :)
        broken=$(grep -c 'TBROK' "$out" || :)
        warn=$(grep -c 'TWARN' "$out" || :)
        known_warn=$(grep -Fc "TWARN: Can't adjust score, even with capabilities!?" "$out" || :)
        if [ "$bad" -gt 0 ] || [ "$broken" -gt 0 ]; then bat_report "$id" FAIL "TFAIL=$bad TBROK=$broken exit=$rc"
        elif [ "$rc" -eq "$expected" ] && [ "$good" -gt 0 ] && [ "$warn" -eq 0 ]; then
            bat_report "$id" PASS "TPASS=$good TCONF=$conf"
        elif [ -n "${BAT_HOST:-}" ] && [ "$rc" -eq 4 ] && [ "$good" -gt 0 ] &&
             [ "$warn" -eq "$known_warn" ] && [ "$warn" -gt 0 ]; then
            # This exact host-userns-only warning is /proc/oom_score_adj denying
            # CAP_SYS_RESOURCE despite namespace-local capability. Guest rc=4 is FAIL.
            bat_report "$id" PASS "TPASS=$good host-userns oom_score_adj warning"
        elif [ "$conf" -gt 0 ] && [ "$good" -eq 0 ] && { [ "$rc" -eq 0 ] || [ "$rc" -eq 32 ]; }; then
            bat_report "$id" SKIP "TCONF=$conf"
        else bat_report "$id" FAIL "exit=$rc TPASS=$good TCONF=$conf TWARN=$warn"; fi
    elif [ "$class" = p3_faults ]; then
        # CAP_SYS_BOOT was removed: the fixture's final reboot EPERM is expected.
        p3_errors=$(grep 'P3F: .* FAIL(' "$out" | grep -v 'P3F: reboot FAIL(' || :)
        if [ "$rc" -eq 0 ] && grep -q 'P3F: DONE' "$out" && [ -z "$p3_errors" ]; then
            if grep -q 'P3F: .* SKIP(' "$out"; then bat_report "$id" SKIP 'P3F subcase unavailable'
            else bat_report "$id" PASS 'P3F complete'; fi
        else bat_report "$id" FAIL "exit=$rc P3F"; fi
        grep 'P3F:' "$out" | while IFS= read -r line; do bat_emit "$line"; done
    elif [ "$id" = kmod_threads ] && bat_kmod_confinement_skip "$rc" "$expected" "$out"; then
        bat_report "$id" SKIP 'cpu confinement unavailable on this target; other checks passed'
        grep -F '"fixture":"kmod_threads","check":' "$out" | while IFS= read -r line; do bat_emit "BAT: $id out: $line"; done
    elif [ "$rc" -eq "$expected" ] && bat_check_output "$id" "$out"; then bat_report "$id" PASS
    else bat_report "$id" FAIL "exit=$rc expected=$expected or output-marker mismatch"; fi
    if [ "$id" = mxcsr_probe ] || [ "$fail" -gt "$before_fail" ]; then
        case "$id" in
            linux_signal_frame_diag|process_timer_abi_diag|kmod_threads_diag|mxcsr_probe)
                while IFS= read -r line || [ -n "$line" ]; do
                    bat_emit "BAT: $id out: $line"
                done < "$out";;
            *)
                head -n 4 "$out" | while IFS= read -r line; do bat_emit "BAT: $id out: $line"; done
                grep -m 2 -E 'TFAIL|TBROK|FAIL' "$out" | while IFS= read -r line; do bat_emit "BAT: $id out: $line"; done;;
        esac
    fi
    rm -f "$out"
}
bat_selected() {
    case ",${BAT_ONLY:-}," in *,"$1",*) return 0;; esac
    [ -z "${BAT_ONLY:-}" ]
}
bat_emit "BAT: BEGIN $(cat "$case_dir/manifest.sha256")"
(while :; do sleep 10; bat_emit 'BAT: tick'; done) & ticker=$!
trap 'kill "$ticker" 2>/dev/null || :' EXIT
for id in fork_exec_wait pipes signals threads_futex mmap_cow file_io file_io_ops proc_sys time misc; do
    bat_selected "$id" || continue
    case "$id" in
        fork_exec_wait) bat_run "$id" shell 120 0 sh "$case_dir/shell_tests.sh" "$id";;
        file_io|proc_sys|time) bat_run "$id" shell 45 0 sh "$case_dir/shell_tests.sh" "$id";;
        pipes|misc) bat_run "$id" fixture 30 0 "$case_dir/bin/linux_cases" "$id";;
        *) bat_run "$id" fixture 45 0 "$case_dir/bin/linux_cases" "$id";;
    esac
done
# p3_faults attempts reboot; the wrapper drops CAP_SYS_BOOT before exec.
bat_selected p3_faults && bat_run p3_faults p3_faults 45 0 "$case_dir/bin/fault_runner"
if [ -f "$case_dir/manifest.list" ]; then
    while IFS='|' read -r id class seconds expected cmd; do
        [ -n "$id" ] || continue
        bat_selected "$id" || continue
        # Builder quotes each argv component with shlex.quote; manifest is trusted image input.
        eval "set -- ${root}${cmd}"
        bat_run "$id" "$class" "$seconds" "$expected" "$@"
    done < "$case_dir/manifest.list"
fi
if bat_selected file_remount; then
    if [ -n "${BAT_HOST:-}" ]; then
        bat_report file_remount SKIP 'host root remount is unsafe'
    else
        bat_run file_remount shell 30 0 sh "$case_dir/shell_tests.sh" file_remount
    fi
fi
bat_emit "BAT: SUMMARY pass=$pass fail=$fail skip=$skip total=$total"
bat_emit 'BAT: DONE'
exit 0
