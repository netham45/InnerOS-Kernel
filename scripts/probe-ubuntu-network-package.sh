#!/bin/sh
# Run networking and package-manager acceptance in an already booted PID1 guest.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

jump=${LKL_SSH_JUMP_HOST:-kvmhost}
host_port=${LKL_HOST_SOCKET_SSH_PORT:-2253}
guest_user=${LKL_SSH_USER:-ubuntu}
key=${LKL_SSH_PROBE_KEY:-build/lkl-ssh-pid1}
transcript=${LKL_NETWORK_PACKAGE_TRANSCRIPT:-artifacts/ubuntu-network-package.log}
status_record=${LKL_NETWORK_PACKAGE_STATUS_RECORD:-artifacts/ubuntu-network-package-status.txt}
ready_timeout=${LKL_NETWORK_READY_TIMEOUT_SECONDS:-600}
crash_capture=${LKL_CORE_CAPTURE_DIR:-}

case $host_port in
    ''|*[!0-9]*) echo "LKL_HOST_SOCKET_SSH_PORT must be numeric" >&2; exit 2 ;;
esac
[ "$host_port" -ge 1 ] && [ "$host_port" -le 65535 ] || exit 2
case $ready_timeout in
    ''|*[!0-9]*) echo "LKL_NETWORK_READY_TIMEOUT_SECONDS must be numeric" >&2; exit 2 ;;
esac
[ "$ready_timeout" -ge 1 ] && [ "$ready_timeout" -le 600 ] || exit 2
[ -f "$key" ] || { echo "missing SSH key: $key" >&2; exit 2; }
chmod 0600 "$key"
mkdir -p "$(dirname -- "$transcript")" "$(dirname -- "$status_record")"
: >"$transcript"
: >"$status_record"

remote_command='
set -u
ulimit -c unlimited || exit 1
run() {
    name=$1
    shift
    printf "NETWORK_PACKAGE_BEGIN %s\n" "$name"
    set +e
    # The guest network is judged, not the upstream path: a lossy NAT/uplink (kvmhost itself loses ~35% of direct UDP DNS queries to 1.1.1.1) is retried per operation
    # (`attempts`, default 1); one success passes.  Every attempt is in the transcript.
    try=1
    while :; do
        "$@"
        status=$?
        [ "$status" -eq 0 ] && break
        [ "$try" -lt "${attempts:-1}" ] || break
        printf "NETWORK_PACKAGE_RETRY %s attempt %s status %s\n" "$name" "$try" "$status"
        try=$((try + 1))
    done
    set -e
    # Delimit protocol records even when a command leaves a partial output line.
    printf "\nNETWORK_PACKAGE_STATUS %s %s\n" "$name" "$status"
    return "$status"
}
overall=0
attempts=3; run getent timeout -k 5 30 getent ahostsv4 google.com || overall=1; attempts=1
attempts=3; run resolvectl timeout -k 5 30 resolvectl query google.com || overall=1; attempts=1
attempts=5; run dns_udp_1_1_1_1 python3 -c "import socket; q=bytes.fromhex(\"4c4b0100000100000000000006676f6f676c6503636f6d0000010001\"); s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.settimeout(5); s.sendto(q,(\"1.1.1.1\",53)); d,p=s.recvfrom(4096); assert p[0]==\"1.1.1.1\" and len(d)>=12 and d[:2]==q[:2] and d[3]&15==0; print(\"DNS_UDP_REPLY\",p[0],len(d))" || overall=1; attempts=1
attempts=3; run dig timeout -k 5 30 dig +time=5 +tries=1 google.com A || overall=1; attempts=1
if [ "$(readlink -f /etc/resolv.conf)" = /run/systemd/resolve/stub-resolv.conf ]; then
    attempts=3; run resolved_stub timeout -k 5 25 python3 -c "$(cat <<\PY
import socket
import struct

query = bytes.fromhex("4c4b0100000100000000000006676f6f676c6503636f6d0000010001")
for address in ("127.0.0.53", "127.0.0.54"):
    for kind in (socket.SOCK_DGRAM, socket.SOCK_STREAM):
        with socket.socket(socket.AF_INET, kind) as sock:
            sock.settimeout(5)
            sock.connect((address, 53))
            if kind == socket.SOCK_STREAM:
                sock.sendall(struct.pack("!H", len(query)) + query)
                with sock.makefile("rb") as stream:
                    prefix = stream.read(2)
                    assert len(prefix) == 2, (address, "short DNS/TCP response prefix", prefix)
                    size, = struct.unpack("!H", prefix)
                    reply = stream.read(size)
                    assert len(reply) == size, (address, kind, len(reply), size)
            else:
                sock.sendall(query)
                reply = sock.recv(4096)
            ident, flags, _, answers, _, _ = struct.unpack_from("!6H", reply)
            assert ident == 0x4c4b and flags & 0x820f == 0x8000 and answers, (address, kind, reply)
            print("RESOLVED_STUB_REPLY", address, kind.name, answers)
PY
    )" || overall=1; attempts=1
fi
attempts=3; run wget wget -nv -4 -T 20 -O /tmp/lkl-debian-index http://deb.debian.org/ || overall=1; attempts=1
attempts=3; run curl_https curl -4 --fail --show-error --silent --connect-timeout 20 --max-time 30 -o /tmp/lkl-debian-curl https://deb.debian.org/ || overall=1; attempts=1
if [ "${package_apt:-1}" = 1 ]; then
    run apt_update timeout -k 5 180 sudo -n apt-get -o APT::Update::Error-Mode=any update || overall=1
    run apt_install_sl timeout -k 5 180 sudo -n apt-get install -y sl || overall=1
    run dpkg_sl dpkg-query -W "-f=\${Status}\\n" sl || overall=1
fi
rm -f /tmp/lkl-debian-index /tmp/lkl-debian-curl
printf "NETWORK_PACKAGE_REQUIRED_RESULT %s\n" "$overall"
if [ "$overall" -ne 0 ]; then
    exit "$overall"
fi
exit 0
'

# LKL_NETWORK_PACKAGE_APT=0 (the release smoke) skips the apt update/install/dpkg operations: they take minutes on a slow link and test the mirrors; the full probe is on demand.
remote_command="package_apt=${LKL_NETWORK_PACKAGE_APT:-1}; $remote_command"

ready_status=255
ready_attempts=0
ready_deadline=$(($(date +%s) + ready_timeout))
while :; do
    ready_remaining=$((ready_deadline - $(date +%s)))
    [ "$ready_remaining" -gt 0 ] || break
    connect_timeout=15
    [ "$ready_remaining" -ge "$connect_timeout" ] ||
        connect_timeout=$ready_remaining
    ready_attempts=$((ready_attempts + 1))
    set +e
    ssh -T -J "$jump" -p "$host_port" -i "$key" \
        -o BatchMode=yes -o IdentitiesOnly=yes \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout="$connect_timeout" "$guest_user"@127.0.0.1 true \
        >/dev/null 2>&1
    ready_status=$?
    set -e
    [ "$ready_status" -eq 0 ] && break
    ready_remaining=$((ready_deadline - $(date +%s)))
    [ "$ready_remaining" -gt 0 ] || break
    sleep_seconds=5
    [ "$ready_remaining" -ge "$sleep_seconds" ] ||
        sleep_seconds=$ready_remaining
    sleep "$sleep_seconds"
done
setup_status=0
if [ "$ready_status" -eq 0 ] && [ -n "$crash_capture" ]; then
    mkdir -p "$crash_capture"
    set +e
    python3 "$root/scripts/kvm-kmod/guest_crash.py" configure \
        --host "$jump" --port "$host_port" --key "$key" --directory "$crash_capture"
    setup_status=$?
    set -e
fi
status=$ready_status
if [ "$ready_status" -eq 0 ]; then
    set +e
    ssh -T -J "$jump" -p "$host_port" -i "$key" \
        -o BatchMode=yes -o IdentitiesOnly=yes \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout=30 "$guest_user"@127.0.0.1 "$remote_command" \
        >"$transcript" 2>&1
    status=$?
    set -e
fi
capture_status=0
if [ "$ready_status" -eq 0 ] && [ -n "$crash_capture" ]; then
    set +e
    python3 "$root/scripts/kvm-kmod/guest_crash.py" capture \
        --host "$jump" --port "$host_port" --key "$key" --directory "$crash_capture/network"
    capture_status=$?
    set -e
fi
final_status=$status
if [ "$final_status" -eq 0 ] && { [ "$setup_status" -ne 0 ] || [ "$capture_status" -ne 0 ]; }; then
    final_status=1
fi
printf 'NETWORK_PACKAGE_READY_STATUS=%s attempts=%s\n' \
    "$ready_status" "$ready_attempts" >"$status_record"
printf 'NETWORK_PACKAGE_SSH_STATUS=%s port=%s jump=%s\n' \
    "$status" "$host_port" "$jump" >>"$status_record"
printf 'NETWORK_PACKAGE_FINAL_STATUS=%s\n' "$final_status" >>"$status_record"
printf 'NETWORK_PACKAGE_CORE_SETUP_STATUS=%s CORE_CAPTURE_STATUS=%s\n' \
    "$setup_status" "$capture_status" >>"$status_record"
cat "$transcript"
cat "$status_record"
exit "$final_status"
