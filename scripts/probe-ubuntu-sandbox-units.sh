#!/bin/sh
# Audit stock Ubuntu sandbox directives and prove active units run with the
# kernel's real seccomp and namespace state through the developer SSH path.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

jump=${LKL_SSH_JUMP_HOST:-kvmhost}
host_port=${LKL_HOST_SOCKET_SSH_PORT:-2223}
guest_user=${LKL_SSH_USER:-ubuntu}
key=${LKL_SSH_PROBE_KEY:-build/lkl-ssh-diagnostic}
transcript=${LKL_SANDBOX_TRANSCRIPT:-artifacts/ubuntu-sandbox-units.log}
status_record=${LKL_SANDBOX_STATUS_RECORD:-artifacts/ubuntu-sandbox-units.status}

case $host_port in
    ''|*[!0-9]*) echo "LKL_HOST_SOCKET_SSH_PORT must be numeric" >&2; exit 2 ;;
esac
[ "$host_port" -ge 1 ] && [ "$host_port" -le 65535 ] || exit 2
[ -f "$key" ] || { echo "probe SSH key not found: $key" >&2; exit 2; }
chmod 0600 "$key"
mkdir -p "$(dirname -- "$transcript")" "$(dirname -- "$status_record")"
: >"$transcript"
: >"$status_record"

set +e
ssh -T -J "$jump" -p "$host_port" -i "$key" \
    -o BatchMode=yes -o IdentitiesOnly=yes \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o ConnectTimeout=30 "$guest_user"@127.0.0.1 /bin/sh -s \
    >"$transcript" 2>&1 <<'REMOTE'
set -eu

properties='SystemCallFilter|ProtectSystem|PrivateTmp|ProtectHome|RestrictNamespaces|DynamicUser|NoNewPrivileges'
echo SANDBOX_UNIT_AUDIT_BEGIN
audit_file=/tmp/lkl-sandbox-unit-audit.$$
sshd_hold_pid=
cleanup()
{
    rm -f "$audit_file" "/tmp/lkl-sshd-sandbox-hold.$$"
    if [ -n "$sshd_hold_pid" ]; then
        kill "$sshd_hold_pid" 2>/dev/null || :
        wait "$sshd_hold_pid" 2>/dev/null || :
    fi
}
trap cleanup EXIT HUP INT TERM
find /etc/systemd/system /run/systemd/system /usr/lib/systemd/system \
    -type f \( -name '*.service' -o -name '*.socket' -o -name '*.mount' \) \
    -exec grep -HnE "^[[:space:]]*($properties)=" {} + 2>/dev/null |
    LC_ALL=C sort -u >"$audit_file"
cat "$audit_file"
audit_count=$(wc -l <"$audit_file" | tr -d ' ')
printf 'SANDBOX_UNIT_AUDIT_COUNT=%s\n' "$audit_count"
[ "$audit_count" -gt 0 ]
for property in SystemCallFilter ProtectSystem PrivateTmp ProtectHome \
    RestrictNamespaces DynamicUser NoNewPrivileges; do
    count=$(awk -F: -v key="$property" '$3 ~ "^[[:space:]]*" key "=" {n++} END {print n+0}' "$audit_file")
    printf 'SANDBOX_DIRECTIVE_COUNT=%s:%s\n' "$property" "$count"
done
echo SANDBOX_UNIT_AUDIT_END

echo SANDBOX_CONSUMER_AUDIT_BEGIN
for package in snapd flatpak bubblewrap chromium-browser firefox; do
    version=$(dpkg-query -W -f='${Version}' "$package" 2>/dev/null || printf absent)
    printf 'SANDBOX_CONSUMER package=%s version=%s\n' "$package" "$version"
done
for namespace in mnt uts ipc pid net user; do
    [ -e "/proc/self/ns/$namespace" ]
    printf 'SANDBOX_NAMESPACE_AVAILABLE=%s:%s\n' "$namespace" \
        "$(readlink "/proc/self/ns/$namespace")"
done
[ -r /sys/fs/cgroup/cgroup.controllers ]
controllers=$(cat /sys/fs/cgroup/cgroup.controllers)
printf 'SANDBOX_CGROUP_CONTROLLERS=%s\n' "$controllers"
for controller in cpu io memory pids; do
    case " $controllers " in
        *" $controller "*) ;;
        *) exit 1 ;;
    esac
done
if command -v snap >/dev/null 2>&1; then
    snap version || exit $?
    # This inventories AppArmor and squashfs/loop dependencies too; this slice
    # requires only the seccomp, namespace, and cgroup features it owns.
    snap debug sandbox-features || exit $?
fi
echo SANDBOX_CONSUMER_AUDIT_END

# These stock units collectively exercise SystemCallFilter, NoNewPrivileges,
# ProtectSystem/Home, PrivateTmp and RestrictNamespaces. resolved and ssh are
# explicitly restarted; networkd is not disrupted under the probe's own SSH
# transport, and journald's boot instance is inspected in place.
for unit in systemd-resolved.service ssh.service; do
    sudo -n systemctl restart "$unit"
done
for unit in systemd-journald.service systemd-networkd.service \
    systemd-resolved.service ssh.service; do
    state=$(systemctl is-active "$unit")
    printf 'SANDBOX_UNIT_ACTIVE=%s:%s\n' "$unit" "$state"
    [ "$state" = active ]
done

for unit in systemd-journald.service systemd-networkd.service \
    systemd-resolved.service ssh.service; do
    systemctl show "$unit" --no-pager \
        -p FragmentPath -p MainPID -p User -p DynamicUser \
        -p NoNewPrivileges -p PrivateTmp -p ProtectHome -p ProtectSystem \
        -p RestrictNamespaces -p SystemCallFilter
    systemd-analyze security "$unit" --no-pager || exit $?
done

check_filtered_unit()
{
    unit=$1
    pid=$(systemctl show "$unit" -p MainPID --value)
    [ "$pid" -gt 1 ]
    seccomp=$(awk '/^Seccomp:/{print $2}' "/proc/$pid/status")
    nnp=$(awk '/^NoNewPrivs:/{print $2}' "/proc/$pid/status")
    printf 'SANDBOX_TASK unit=%s pid=%s seccomp=%s no_new_privs=%s mnt=%s\n' \
        "$unit" "$pid" "$seccomp" "$nnp" "$(readlink "/proc/$pid/ns/mnt")"
    [ "$seccomp" -eq 2 ]
    [ "$nnp" -eq 1 ]
}
check_filtered_unit systemd-journald.service
check_filtered_unit systemd-networkd.service
check_filtered_unit systemd-resolved.service

pid1_mnt=$(readlink /proc/1/ns/mnt)
resolved_pid=$(systemctl show systemd-resolved.service -p MainPID --value)
resolved_mnt=$(readlink "/proc/$resolved_pid/ns/mnt")
printf 'SANDBOX_MOUNT_NAMESPACE pid1=%s resolved=%s\n' "$pid1_mnt" "$resolved_mnt"
[ "$pid1_mnt" != "$resolved_mnt" ]

# OpenSSH installs its own filter in an unprivileged pre-auth child.  Hold a
# real protocol connection before KEX so that process remains observable;
# authenticated session children are intentionally not the sandboxed phase.
command -v python3 >/dev/null
python3 -c 'import socket,time
s=socket.create_connection(("127.0.0.1",22),5)
s.recv(512)
s.sendall(b"SSH-2.0-lkl-sandbox-audit\r\n")
time.sleep(30)' >/tmp/lkl-sshd-sandbox-hold.$$ 2>&1 &
sshd_hold_pid=$!
sleep 2
kill -0 "$sshd_hold_pid"
# At least one task from that live pre-auth connection must report mode 2.
sshd_filtered=0
for status in /proc/[0-9]*/status; do
    [ -r "$status" ] || continue
    name=$(awk '/^Name:/{print $2}' "$status")
    [ "$name" = sshd ] || continue
    mode=$(awk '/^Seccomp:/{print $2}' "$status")
    pid=${status#/proc/}; pid=${pid%/status}
    printf 'SSHD_SECCOMP pid=%s mode=%s\n' "$pid" "$mode"
    [ "$mode" -eq 2 ] && sshd_filtered=1
done
[ "$sshd_filtered" -eq 1 ]
kill "$sshd_hold_pid"
wait "$sshd_hold_pid" 2>/dev/null || :
sshd_hold_pid=

# A kernel or bridge that merely pretends the settings worked emits these
# stock systemd diagnostics; none is admissible in the current boot.
if sudo -n journalctl -b --no-pager -o cat | grep -E \
    'SECCOMP features not detected|Failed to apply seccomp|Failed at step (NAMESPACE|SECCOMP)|Failed to set up mount namespacing'; then
    exit 1
fi

echo UBUNTU_SANDBOX_UNITS_OK
REMOTE
ssh_status=$?
set -e
printf 'sandbox_ssh_status=%s\n' "$ssh_status" >"$status_record"
cat "$transcript"
cat "$status_record"
[ "$ssh_status" -eq 0 ]
grep -q '^UBUNTU_SANDBOX_UNITS_OK$' "$transcript"
