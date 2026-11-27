#!/bin/sh
# Exercise an LKL SSH server from the developer workstation through kvmhost.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

jump=${LKL_SSH_JUMP_HOST:-kvmhost}
host_port=${LKL_HOST_SOCKET_SSH_PORT:-2223}
guest_user=${LKL_SSH_USER:-ubuntu}
key=${LKL_SSH_PROBE_KEY:-build/lkl-ssh-diagnostic}
server_mode=${LKL_SSH_SERVER_MODE:-standalone}
ssh_ready_only=${LKL_PID1_SSH_READY_ONLY:-0}
command_transcript=${LKL_SSH_TWO_HOP_COMMAND_TRANSCRIPT:-artifacts/ubuntu-sshd-two-hop-command.log}
interactive_transcript=${LKL_SSH_TWO_HOP_INTERACTIVE_TRANSCRIPT:-artifacts/ubuntu-sshd-two-hop-interactive.log}
status_record=${LKL_SSH_TWO_HOP_STATUS_RECORD:-artifacts/ubuntu-sshd-two-hop-status.txt}

case $host_port in
    ''|*[!0-9]*)
        echo "LKL_HOST_SOCKET_SSH_PORT must be a numeric TCP port" >&2
        exit 2
        ;;
esac
if [ "$host_port" -lt 1 ] || [ "$host_port" -gt 65535 ]; then
    echo "LKL_HOST_SOCKET_SSH_PORT must be between 1 and 65535" >&2
    exit 2
fi
case $server_mode in
    standalone|pid1) ;;
    *)
        echo "LKL_SSH_SERVER_MODE must be standalone or pid1" >&2
        exit 2
        ;;
esac
case $ssh_ready_only in
    0|1) ;;
    *)
        echo "LKL_PID1_SSH_READY_ONLY must be 0 or 1" >&2
        exit 2
        ;;
esac
[ -f "$key" ] || {
    echo "probe-provisioned SSH key not found: $key" >&2
    exit 2
}
command -v expect >/dev/null 2>&1 || {
    echo "expect is required for the interactive two-hop probe" >&2
    exit 2
}
chmod 0600 "$key"
mkdir -p "$(dirname -- "$command_transcript")" \
    "$(dirname -- "$interactive_transcript")" \
    "$(dirname -- "$status_record")"
: > "$command_transcript"
: > "$interactive_transcript"
: > "$status_record"


if [ "$server_mode" = pid1 ]; then
    remote_command='
set -u
ssh_ready_only='"$ssh_ready_only"'
echo TWO_HOP_BOOT_GATE_BEGIN
# In focused mode the first authenticated command is the authority.  Avoid
# slow boot diagnostics until after that proof; they can block behind units
# that are irrelevant to SSH readiness.
id
if [ "$ssh_ready_only" = 1 ]; then
    sudo -n /bin/sh -c '"'"'nohup /bin/sh -c "sleep 2; /usr/bin/systemctl poweroff --no-block" </dev/null >/dev/null 2>&1 &'"'"'
    echo TWO_HOP_POWEROFF_ARMED
    echo TWO_HOP_BOOT_GATE_END TWO_HOP_COMMAND_SESSION TWO_HOP_OK
    exit 0
fi
tty
if [ "$ssh_ready_only" != 1 ]; then
    cloud_target_state=$(systemctl is-active cloud-init.target || :)
    printf "PID1_CLOUD_INIT_TARGET %s\n" "$cloud_target_state"
    set +e
    cloud_output=$(cloud-init status 2>&1)
    cloud_status=$?
    set -e
    printf "PID1_CLOUD_INIT_WAIT_STATUS %s\n%s\n" "$cloud_status" "$cloud_output"
    set +e
    system_state=$(systemctl is-system-running 2>&1)
    system_status=$?
    set -e
    printf "PID1_SYSTEM_RUNNING_WAIT_STATUS %s state=%s\n" "$system_status" "$system_state"
    printf "%s\n" PID1_FAILED_UNITS_BEGIN
    systemctl list-units --failed --no-legend --no-pager || :
    printf "%s\n" PID1_FAILED_UNITS_END
    cloud_final_state=$(systemctl is-active cloud-final.service || :)
    printf "PID1_CLOUD_FINAL %s\n" "$cloud_final_state"
    cloud_final_substate=$(systemctl show cloud-final.service --property=SubState --value)
    cloud_final_result=$(systemctl show cloud-final.service --property=Result --value)
    printf "PID1_CLOUD_FINAL_SUBSTATE %s\n" "$cloud_final_substate"
    printf "PID1_CLOUD_FINAL_RESULT %s\n" "$cloud_final_result"
    multi_user_state=$(systemctl is-active multi-user.target || :)
    if [ "$multi_user_state" != active ]; then
        printf "PID1_MULTI_USER_PENDING state=%s\n" "$multi_user_state"
        systemctl list-jobs --no-pager || :
        exit 1
    fi
    printf "%s\n" PID1_UNIT_TIMING_BEGIN
    set +e
    systemd-analyze blame --no-pager
    unit_timing_status=$?
    set -e
    printf "PID1_UNIT_TIMING_STATUS %s\n" "$unit_timing_status"
    printf "%s\n" PID1_UNIT_TIMING_END
    test "$unit_timing_status" -eq 0
fi
echo TWO_HOP_BOOT_GATE_END TWO_HOP_COMMAND_SESSION
units="systemd-networkd.service systemd-networkd-wait-online.service network-online.target ssh.service"
[ "$ssh_ready_only" = 1 ] || units="$units multi-user.target"
printf "%s\n" PID1_ACTIVE_QUERY_BEGIN
set +e
states=$(systemctl is-active $units)
states_status=$?
set -e
printf "PID1_ACTIVE_QUERY_STATUS %s\n" "$states_status"
set -- $states
for unit in $units; do
    state=$1
    shift
    printf "PID1_UNIT %s %s\n" "$unit" "$state"
    test "$state" = active
done
ssh_active_usec=$(systemctl show ssh.service \
    --property=ActiveEnterTimestampMonotonic --value)
case $ssh_active_usec in
    ""|*[!0-9]*|0) exit 1 ;;
esac
printf "PID1_SSH_SERVICE_ACTIVE_USEC=%s\n" "$ssh_active_usec"
true_iterations=100
true_iteration=0
true_started_ns=$(date +%s%N)
while test "$true_iteration" -lt "$true_iterations"; do
    /bin/true
    true_iteration=$((true_iteration + 1))
done
true_finished_ns=$(date +%s%N)
true_total_ns=$((true_finished_ns - true_started_ns))
test "$true_total_ns" -gt 0
true_mean_ns=$((true_total_ns / true_iterations))
printf "PID1_TRUE_ITERATIONS=%s PID1_TRUE_TOTAL_NS=%s PID1_TRUE_MEAN_NS=%s\n" \
    "$true_iterations" "$true_total_ns" "$true_mean_ns"
ipv4=$(ip -4 -o address show dev eth0)
printf "PID1_STATIC_IPV4 %s\n" "$ipv4"
case $ipv4 in
    *" 10.0.2.15/24 "*) ;;
    *) exit 1 ;;
esac
default_route=$(ip -4 route show default)
printf "PID1_STATIC_DEFAULT_ROUTE %s\n" "$default_route"
case $default_route in
    "default via 10.0.2.2 dev eth0 "*) ;;
    *) exit 1 ;;
esac
dns=$(resolvectl dns eth0)
printf "PID1_STATIC_DNS %s\n" "$dns"
case $dns in
    *"1.1.1.1"*) ;;
    *) exit 1 ;;
esac
printf "%s\n" "PID1_STATIC_NETWORK address=10.0.2.15/24 gateway=10.0.2.2 dns=1.1.1.1 transport=host_socket_passthrough"
printf "%s\n" PID1_ACTIVE_QUERY_END TWO_HOP_OK
'
else
    remote_command='tty; echo TWO_HOP_OK'
fi
if [ "$server_mode" = pid1 ]; then
    max_attempts=60
    connect_timeout=90
else
    max_attempts=3
    connect_timeout=90
fi
tty_option=-tt
if [ "$server_mode" = pid1 ] && [ "$ssh_ready_only" = 1 ]; then
    tty_option=-T
fi
printf 'TWO_HOP_COMMAND mode=%s ssh %s -J %s -p %s -i %s %s@127.0.0.1\n' \
    "$server_mode" "$tty_option" "$jump" "$host_port" "$key" "$guest_user" |
    tee -a "$command_transcript"
command_status=255
attempt=0
while [ "$attempt" -lt "$max_attempts" ]; do
    set +e
    ssh "$tty_option" -J "$jump" -p "$host_port" -i "$key" \
        -o BatchMode=yes -o IdentitiesOnly=yes \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout="$connect_timeout" "$guest_user"@127.0.0.1 \
        "$remote_command" >>"$command_transcript" 2>&1
    command_status=$?
    set -e
    [ "$command_status" -eq 0 ] && break
    if [ "$server_mode" = pid1 ] && [ "$ssh_ready_only" = 1 ] &&
            grep -a -q 'TWO_HOP_POWEROFF_ARMED' "$command_transcript"; then
        command_status=0
        break
    fi
    attempt=$((attempt + 1))
    sleep 5
done
printf 'TWO_HOP_COMMAND_STATUS=%s attempts=%s\n' \
    "$command_status" "$attempt" | tee -a "$command_transcript" "$status_record"
cat "$command_transcript"
[ "$command_status" -eq 0 ]
grep -a -q 'TWO_HOP_OK' "$command_transcript"
grep -a -q 'uid=.*ubuntu' "$command_transcript"
if [ "$server_mode" = pid1 ] && [ "$ssh_ready_only" = 1 ]; then
    grep -a -q 'TWO_HOP_POWEROFF_ARMED' "$command_transcript"
else
    grep -a -q '/dev/pts/' "$command_transcript"
fi

if [ "$server_mode" = pid1 ] && [ "$ssh_ready_only" != 1 ]; then
    units="systemd-networkd.service systemd-networkd-wait-online.service network-online.target ssh.service"
    [ "$ssh_ready_only" = 1 ] || units="$units multi-user.target"
    for unit in $units; do
        grep -a -q "PID1_UNIT $unit active" "$command_transcript"
    done
    grep -a -q 'PID1_ACTIVE_QUERY_BEGIN' "$command_transcript"
    grep -a -q 'PID1_ACTIVE_QUERY_END' "$command_transcript"
    grep -a -q 'TWO_HOP_BOOT_GATE_BEGIN' "$command_transcript"
    grep -a -q 'TWO_HOP_BOOT_GATE_END' "$command_transcript"
    if [ "$ssh_ready_only" != 1 ]; then
        grep -a -q 'PID1_CLOUD_INIT_WAIT_STATUS' "$command_transcript"
        grep -a -q 'PID1_SYSTEM_RUNNING_WAIT_STATUS' "$command_transcript"
        grep -a -q 'PID1_FAILED_UNITS_BEGIN' "$command_transcript"
        grep -a -q 'PID1_FAILED_UNITS_END' "$command_transcript"
        grep -a -q 'PID1_STATIC_NETWORK address=10.0.2.15/24 gateway=10.0.2.2 dns=1.1.1.1 transport=host_socket_passthrough' "$command_transcript"
        grep -a -q 'PID1_UNIT_TIMING_BEGIN' "$command_transcript"
        grep -a -q 'PID1_UNIT_TIMING_STATUS 0' "$command_transcript"
        grep -a -q 'PID1_UNIT_TIMING_END' "$command_transcript"
    fi
    grep -a -q 'PID1_SSH_SERVICE_ACTIVE_USEC=[1-9][0-9]*' \
        "$command_transcript"
    grep -a -q 'PID1_TRUE_ITERATIONS=100 PID1_TRUE_TOTAL_NS=[1-9][0-9]* PID1_TRUE_MEAN_NS=[1-9][0-9]*' \
        "$command_transcript"
    grep -a 'PID1_SSH_SERVICE_ACTIVE_USEC=' "$command_transcript" |
        tail -n 1 | tr -d '\r' | tee -a "$status_record"
    grep -a 'PID1_TRUE_ITERATIONS=' "$command_transcript" |
        tail -n 1 | tr -d '\r' | tee -a "$status_record"
    printf '%s\n' 'PID1_NETWORK_STATUS=0' | tee -a "$status_record"
fi
if [ "$server_mode" = pid1 ] && [ "$ssh_ready_only" = 1 ]; then
    interactive_status=0
    printf 'TWO_HOP_INTERACTIVE_STATUS=0\n' | tee -a "$status_record"
else
export TWO_HOP_JUMP=$jump TWO_HOP_PORT=$host_port TWO_HOP_USER=$guest_user
export TWO_HOP_KEY=$key TWO_HOP_INTERACTIVE_TRANSCRIPT=$interactive_transcript
printf 'TWO_HOP_INTERACTIVE ssh -tt -J %s -p %s -i %s %s@127.0.0.1 /bin/bash -i\n' \
    "$jump" "$host_port" "$key" "$guest_user" | tee -a "$status_record"
interactive_attempts=1
if [ "$server_mode" = pid1 ]; then
    interactive_attempts=6
fi
interactive_attempt=0
interactive_status=125
while [ "$interactive_attempt" -lt "$interactive_attempts" ]; do
set +e
expect <<'EXPECT'
set timeout 180
log_user 1
log_file -noappend $env(TWO_HOP_INTERACTIVE_TRANSCRIPT)
spawn ssh -tt -J $env(TWO_HOP_JUMP) -p $env(TWO_HOP_PORT) \
    -i $env(TWO_HOP_KEY) -o BatchMode=yes -o IdentitiesOnly=yes \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o ConnectTimeout=90 $env(TWO_HOP_USER)@127.0.0.1 /bin/bash -i
exec stty --file=$spawn_out(slave,name) rows 24 columns 80
expect {
    -re {[$#] $} {}
    timeout { exit 124 }
    eof { exit 125 }
}
send -- "echo TWO_HOP_INTERACTIVE_BEGIN; stty size\r"
expect {
    -re {(^|\r\n)24 80\r\n} {}
    timeout { exit 126 }
    eof { exit 127 }
}
send -- "set -m; sleep 1 & fg %1; job_status=\$?; set +m; printf 'TWO_HOP_JOB_CONTROL_STATUS %s\\n' \"\$job_status\"\r"
set timeout 30
expect {
    -re {TWO_HOP_JOB_CONTROL_STATUS 0\r\n} {}
    timeout { exit 128 }
    eof { exit 129 }
}
send -- "set +m; winch_seen=0; trap 'winch_seen=1; echo TWO_HOP_WINCH_SIGNAL; stty size' WINCH; while test \"\$winch_seen\" -eq 0; do sleep 1; done\r"
after 1000
exec stty --file=$spawn_out(slave,name) rows 24 columns 100
exec kill -WINCH [exp_pid]
after 1000
exec kill -WINCH [exp_pid]
set timeout 30
expect {
    -re {TWO_HOP_WINCH_SIGNAL\r\n24 100\r\n} {}
    timeout { exit 130 }
    eof { exit 131 }
}
send -- "printf 'TWO_HOP_WINCH_SEEN %s\\n' \"\$winch_seen\"; printf 'TWO_HOP_RESIZED_SIZE '; stty size\r"
expect {
    -re {TWO_HOP_WINCH_SEEN 1\r\nTWO_HOP_RESIZED_SIZE 24 100\r\n} {}
    timeout { exit 132 }
    eof { exit 133 }
}
send -- "echo TWO_HOP_TOP_BEGIN; top -bn1 | head -3; echo TWO_HOP_TOP_END; vim -es +q; printf 'TWO_HOP_VIM_STATUS %s\\n' \"\$?\"\r"
expect {
    -re {TWO_HOP_VIM_STATUS 0\r\n} {}
    timeout { exit 134 }
    eof { exit 135 }
}
send -- "exit\r"
expect {
    eof {}
    timeout { exit 136 }
}
set wait_result [wait]
exit [lindex $wait_result 3]
EXPECT
interactive_status=$?
set -e
[ "$interactive_status" -eq 0 ] && break
case $interactive_status in
    125|127|130)
        interactive_attempt=$((interactive_attempt + 1))
        sleep 5
        ;;
    *)
        break
        ;;
esac
done
printf 'TWO_HOP_INTERACTIVE_STATUS=%s\n' "$interactive_status" | tee -a "$status_record"
cat "$interactive_transcript"
[ "$interactive_status" -eq 0 ]
grep -a -q 'TWO_HOP_INTERACTIVE_BEGIN' "$interactive_transcript"
grep -a -q '24 80' "$interactive_transcript"
grep -a -q 'TWO_HOP_JOB_CONTROL_STATUS 0' "$interactive_transcript"
grep -a -q 'TWO_HOP_WINCH_SIGNAL' "$interactive_transcript"
grep -a -q 'TWO_HOP_WINCH_SEEN 1' "$interactive_transcript"
grep -a -q 'TWO_HOP_RESIZED_SIZE 24 100' "$interactive_transcript"
grep -a -q 'TWO_HOP_TOP_BEGIN' "$interactive_transcript"
grep -a -q 'TWO_HOP_TOP_END' "$interactive_transcript"
grep -a -q 'TWO_HOP_VIM_STATUS 0' "$interactive_transcript"
fi

if [ "$server_mode" = pid1 ] && [ "$ssh_ready_only" = 1 ]; then
    stop_status=0
    printf 'TWO_HOP_STOP_STATUS=0\n' | tee -a "$status_record"
else
    if [ "$server_mode" = pid1 ]; then
        stop_user=$guest_user
        stop_command='sudo -n systemd-run --quiet --on-active=2s --unit=lkl-acceptance-poweroff.service /usr/bin/systemctl poweroff --no-block'
    else
        stop_user=root
        stop_command='IFS= read -r sshd_pid </run/sshd.pid; (sleep 1; /bin/kill "$sshd_pid") </dev/null >/dev/null 2>&1 &'
    fi
    printf 'TWO_HOP_STOP mode=%s ssh -T -J %s -p %s -i %s %s@127.0.0.1\n' \
        "$server_mode" "$jump" "$host_port" "$key" "$stop_user" |
        tee -a "$status_record"
    set +e
    ssh -T -J "$jump" -p "$host_port" -i "$key" \
        -o BatchMode=yes -o IdentitiesOnly=yes \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout=90 "$stop_user"@127.0.0.1 "$stop_command"
    stop_status=$?
    set -e
    printf 'TWO_HOP_STOP_STATUS=%s\n' "$stop_status" | tee -a "$status_record"
fi
printf 'TWO_HOP_RESULT mode=%s command_status=%s interactive_status=%s stop_status=%s port=%s jump=%s\n' \
    "$server_mode" "$command_status" "$interactive_status" "$stop_status" \
    "$host_port" "$jump" | tee -a "$status_record"
[ "$stop_status" -eq 0 ]
