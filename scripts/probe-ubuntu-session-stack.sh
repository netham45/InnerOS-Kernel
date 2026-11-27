#!/bin/sh
# Audit a systemd-booted stock Ubuntu session through its real SSH/PAM path.
# Probe failures are inventory evidence; transport or missing records fail this harness.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

jump=${LKL_SSH_JUMP_HOST:-kvmhost}
host=${LKL_SESSION_HOST:-127.0.0.1}
port=${LKL_HOST_SOCKET_SSH_PORT:-2223}
user=${LKL_SSH_USER:-ubuntu}
key=${LKL_SSH_PROBE_KEY:-build/lkl-ssh-pid1}
remote_script=${LKL_SESSION_REMOTE_SCRIPT:-scripts/probe-ubuntu-session-stack-remote.sh}
transcript=${LKL_SESSION_TRANSCRIPT:-artifacts/ubuntu-session-stack.log}
status_record=${LKL_SESSION_STATUS_RECORD:-artifacts/ubuntu-session-stack-status.txt}
timeout_seconds=${LKL_SESSION_TIMEOUT_SECONDS:-900}

case $port in
    ''|*[!0-9]*)
        echo "LKL_HOST_SOCKET_SSH_PORT must be numeric" >&2
        exit 2
        ;;
esac
[ "$port" -ge 1 ] && [ "$port" -le 65535 ] || {
    echo "LKL_HOST_SOCKET_SSH_PORT must be between 1 and 65535" >&2
    exit 2
}
case $timeout_seconds in
    ''|*[!0-9]*)
        echo "LKL_SESSION_TIMEOUT_SECONDS must be numeric" >&2
        exit 2
        ;;
esac
[ "$timeout_seconds" -gt 0 ] || {
    echo "LKL_SESSION_TIMEOUT_SECONDS must be positive" >&2
    exit 2
}
[ -f "$key" ] || {
    echo "session SSH key not found: $key" >&2
    exit 2
}
[ -f "$remote_script" ] || {
    echo "remote session probe not found: $remote_script" >&2
    exit 2
}

chmod 0600 "$key"
mkdir -p "$(dirname -- "$transcript")" "$(dirname -- "$status_record")"
raw_transcript=$transcript.raw.$$
trap 'rm -f "$raw_transcript"' EXIT HUP INT TERM
: >"$status_record"
printf 'SESSION_STACK_BEGIN user=%s host=%s port=%s jump=%s\n' \
    "$user" "$host" "$port" "${jump:-none}" | tee -a "$status_record"

set +e
if [ -n "$jump" ]; then
    timeout --signal=TERM "$timeout_seconds" \
        ssh -tt -J "$jump" -p "$port" -i "$key" \
        -o BatchMode=yes -o IdentitiesOnly=yes \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout=30 "$user@$host" \
        'stty -echo; exec env TERM=dumb /bin/sh -s' \
        <"$remote_script" >"$raw_transcript" 2>&1
    transport_status=$?
else
    timeout --signal=TERM "$timeout_seconds" \
        ssh -tt -p "$port" -i "$key" \
        -o BatchMode=yes -o IdentitiesOnly=yes \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout=30 "$user@$host" \
        'stty -echo; exec env TERM=dumb /bin/sh -s' \
        <"$remote_script" >"$raw_transcript" 2>&1
    transport_status=$?
fi
set -e
tr -d '\r' <"$raw_transcript" >"$transcript"
printf 'SESSION_STACK_TRANSPORT_STATUS=%s\n' "$transport_status" | tee -a "$status_record"
cat "$transcript"

labels='identity xdg_runtime loginctl dbus_session systemd_user systemd_run_user systemd_user_timer journal_user polkit_actions polkit_pkexec accountsservice display_manager gnome_keyring_secret_service sudo_root sudo_target_user pam_graphical_audit locale font_cache update_alternatives dpkg_reconfigure'
missing=0
failed=0
for label in $labels; do
    records=$(grep -c "^SESSION_PROBE_STATUS label=$label status=" "$transcript" || :)
    if [ "$records" -ne 1 ]; then
        printf 'SESSION_STACK_RECORD label=%s count=%s expected=1\n' \
            "$label" "$records" | tee -a "$status_record"
        missing=$((missing + 1))
    else
        record=$(grep "^SESSION_PROBE_STATUS label=$label status=" "$transcript")
        printf '%s\n' "$record" | tee -a "$status_record"
        probe_status=${record##*status=}
        [ "$probe_status" -eq 0 ] 2>/dev/null || failed=$((failed + 1))
    fi
done

begin_count=$(grep -c '^SESSION_STACK_REMOTE_BEGIN ' "$transcript" || :)
end_count=$(grep -c '^SESSION_STACK_REMOTE_END ' "$transcript" || :)
printf 'SESSION_STACK_COMPLETENESS begin=%s end=%s missing_records=%s expected_records=20 failed_probes=%s\n' \
    "$begin_count" "$end_count" "$missing" "$failed" | tee -a "$status_record"
printf 'SESSION_STACK_RESULT transport_status=%s complete=%s capabilities_zero=%s\n' \
    "$transport_status" "$([ "$begin_count" -eq 1 ] && [ "$end_count" -eq 1 ] && [ "$missing" -eq 0 ] && echo true || echo false)" \
    "$([ "$failed" -eq 0 ] && echo true || echo false)" |
    tee -a "$status_record"

[ "$transport_status" -eq 0 ]
[ "$begin_count" -eq 1 ]
[ "$end_count" -eq 1 ]
[ "$missing" -eq 0 ]
