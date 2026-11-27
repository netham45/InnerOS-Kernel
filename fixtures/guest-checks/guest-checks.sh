#!/bin/sh
# In-guest acceptance checks of the Linux guest on the core (HostOps).  Runs as the guest's ubuntu user over ssh stdin (scripts/core-guest-checks.sh).
# Covers: the kernel options the shipped guests need (config/required-kernel-options.txt: squashfs gzip/lzo/lz4/xz/zstd mounts, EROFS, BPF, KEYS, AUDIT,
# mqueue, binfmt_misc, autofs, PSI, AF_ALG, /proc/config.gz), IPv6 fast failure (the guest has no IPv6 route: connects fail at once with ENETUNREACH and
# dual-stack clients go straight to IPv4), and dual-stack AF_INET6 sockets (v4-mapped connect/sendto, [::] listeners with and without V6ONLY).
# Output grammar (tests/guest_checks_host.py): every check prints exactly one line   GUESTCHK <name> PASS|FAIL [detail]   and the run ends with
#   GUESTCHK_DONE total=<n> fail=<m>.   Anything else is commentary.
set -u
total=0; fails=0
chk() { # name rc detail
    total=$((total + 1))
    if [ "$2" -eq 0 ]; then echo "GUESTCHK $1 PASS ${3:-}"; else fails=$((fails + 1)); echo "GUESTCHK $1 FAIL ${3:-}"; fi
}
tmp=/tmp/guestchk-$$
mkdir -p "$tmp"
uname -r

# A namespace clone must not expose BOOT's former /root mount prefix.  Do not
# exec after unshare: that would replace exe_file and hide the regression.
sudo -n python3 - <<'ROOTNS' >"$tmp/rootns.out" 2>&1
import ctypes, json, os
before = os.readlink("/proc/self/exe")
libc = ctypes.CDLL(None, use_errno=True)
libc.unshare.argtypes = [ctypes.c_int]
libc.unshare.restype = ctypes.c_int
rc = libc.unshare(0x20000)  # CLONE_NEWNS, only this helper process
error = ctypes.get_errno()
after = os.readlink("/proc/self/exe")
with open("/proc/self/mountinfo") as stream:
    roots = [line.split() for line in stream if len(line.split()) > 5 and line.split()[4] == "/"]
ok = (rc == 0 and before.startswith("/usr/bin/") and after == before
      and len(roots) == 1 and roots[0][3] == "/")
print(json.dumps({"before": before, "after": after, "unshare_rc": rc,
                  "errno": error, "root_mounts": roots, "ok": ok}))
raise SystemExit(0 if ok else 1)
ROOTNS
rootns_status=$?
cat "$tmp/rootns.out"
chk root_mount_namespace "$rootns_status"

# ---- kernel options reachable through /proc/config.gz
if [ -r /proc/config.gz ]; then
    chk config_gz 0
    for o in SQUASHFS_LZO SQUASHFS_LZ4 SQUASHFS_ZSTD SQUASHFS_XZ EROFS_FS BPF_SYSCALL CGROUP_BPF KEYS AUDIT POSIX_MQUEUE BINFMT_MISC AUTOFS_FS PSI AIO IKCONFIG_PROC; do
        zcat /proc/config.gz | grep -q "^CONFIG_$o=y"; chk "config_$o" $?
    done
else
    chk config_gz 1 "/proc/config.gz missing"
fi

# ---- squashfs: every compression mounts and reads back correctly
sudo -n apt-get install -y squashfs-tools >"$tmp/apt.log" 2>&1
mkdir -p "$tmp/src" && echo "hello squashfs" >"$tmp/src/f" && head -c 300000 /dev/urandom | od -An -tx1 >"$tmp/src/big"
for c in gzip lzo lz4 xz zstd; do
    sudo -n mkdir -p "/mnt/guestchk-$c"
    if ! mksquashfs "$tmp/src" "$tmp/$c.sqsh" -comp $c -noappend -quiet >"$tmp/mk-$c.log" 2>&1; then
        chk "squashfs_$c" 1 "mksquashfs failed: $(head -c 120 "$tmp/mk-$c.log")"; continue
    fi
    if sudo -n mount -t squashfs -o loop,ro "$tmp/$c.sqsh" "/mnt/guestchk-$c" 2>"$tmp/mnt-$c.log"; then
        a=$(cat "/mnt/guestchk-$c/f"); b=$(md5sum <"/mnt/guestchk-$c/big" | cut -d' ' -f1); e=$(md5sum <"$tmp/src/big" | cut -d' ' -f1)
        [ "$a" = "hello squashfs" ] && [ "$b" = "$e" ]; chk "squashfs_$c" $? "mount+read"
        sudo -n umount "/mnt/guestchk-$c"
    else
        chk "squashfs_$c" 1 "mount failed: $(head -c 120 "$tmp/mnt-$c.log")"
    fi
done
dmesg 2>/dev/null | grep -q 'compression. This is not supported'; [ $? -ne 0 ]; chk dmesg_no_unsupported_compression $?

# ---- other facilities the old runtime enabled
sudo -n sh -c "mount -t bpf bpf /sys/fs/bpf && ls /sys/fs/bpf >/dev/null && umount /sys/fs/bpf" >/dev/null 2>&1; chk bpffs $?
sudo -n sh -c "mkdir -p /mnt/guestchk-mq && mount -t mqueue none /mnt/guestchk-mq && umount /mnt/guestchk-mq" >/dev/null 2>&1; chk mqueue $?
cat /proc/pressure/cpu >/dev/null 2>&1; chk psi $?
ls /proc/keys >/dev/null 2>&1; chk proc_keys $?
grep -q binfmt_misc /proc/filesystems; chk binfmt_misc $?
grep -q autofs /proc/filesystems; chk autofs $?
python3 -c 'import socket; s=socket.socket(socket.AF_ALG,socket.SOCK_SEQPACKET,0); s.bind(("hash","sha256")); o,_=s.accept(); o.send(b"abc"); assert o.recv(32).hex()=="ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"' >/dev/null 2>&1; chk af_alg_sha256 $?
test -r /proc/self/io; chk taskstats_io $?

# ---- sockets: one python helper prints GUESTCHK lines itself (same grammar)
cat >"$tmp/net.py" <<'PY'
import errno, os, select, socket, time
LOOPBACK_ONLY = os.environ.get("GUESTCHK_NET_LOOPBACK_ONLY") == "1"       # tests/guest_checks_host.py runs the loopback checks on a real Linux host
total = fails = 0
def chk(name, ok, detail=""):
    global total, fails
    total += 1
    fails += 0 if ok else 1
    print("GUESTCHK %s %s %s" % (name, "PASS" if ok else "FAIL", detail))
def connect(fam, typ, addr, timeout=20):
    s = socket.socket(fam, typ); s.settimeout(timeout); t0 = time.time()
    try:
        s.connect(addr); err = None
    except OSError as e:
        err = e.errno if e.errno else -1
    dt = time.time() - t0; s.close()
    return err, dt
if not LOOPBACK_ONLY:
    GLOBAL6 = ("2607:f8b0:4004:c07::65", 443)
    # IPv6 fast failure: the guest has no IPv6 route, so connects fail at once with Linux's errno (the host bridge used to sit in SYN retransmission)
    for name, fam, typ, addr in (("v6_tcp_global", socket.AF_INET6, socket.SOCK_STREAM, GLOBAL6), ("v6_udp_global", socket.AF_INET6, socket.SOCK_DGRAM, ("2607:f8b0:4004:c07::65", 53)),
                                 ("v6_tcp_ula", socket.AF_INET6, socket.SOCK_STREAM, ("fd00::1", 443))):
        err, dt = connect(fam, typ, addr)
        chk(name + "_enetunreach_fast", err == errno.ENETUNREACH and dt < 1.0, "%s %.3fs" % (errno.errorcode.get(err, err), dt))
    err, dt = connect(socket.AF_INET6, socket.SOCK_STREAM, ("::1", 9))
    chk("v6_loopback_reaches_host", err in (None, errno.ECONNREFUSED), "%s %.3fs" % (errno.errorcode.get(err, err), dt))
    # Name resolution is timed apart from the connects (a cold resolver can take seconds and is not what these checks are about), and the IPv4
    # target comes from the resolver instead of a hard-coded address that an upstream may stop routing.
    try:
        infos = socket.getaddrinfo("google.com", 443, socket.AF_INET, socket.SOCK_STREAM); target = infos[0][4]
        chk("dns_google_v4", True, target[0])
    except OSError as e:
        infos = None; chk("dns_google_v4", False, str(e))
    if infos:
        err, dt = connect(socket.AF_INET, socket.SOCK_STREAM, target)
        chk("v4_external_connect", err is None, "%s %.3fs" % (errno.errorcode.get(err, err), dt))
        t0 = time.time()
        try:
            s = socket.create_connection(target, timeout=20); peer = s.getpeername()[0]; s.close()
            chk("create_connection_v4_target_fast", ":" not in peer and time.time() - t0 < 5, "%s %.3fs" % (peer, time.time() - t0))
        except OSError as e:
            chk("create_connection_v4_target_fast", False, str(e))
    else:
        chk("v4_external_connect", False, "no address (dns_google_v4 failed)")
    # The dual-stack path: name -> every address family; must reach an IPv4 peer without sitting in the dead IPv6 attempts.
    t0 = time.time()
    try:
        s = socket.create_connection(("google.com", 443), timeout=20); peer = s.getpeername()[0]; s.close()
        chk("create_connection_dualstack_goes_v4", ":" not in peer and time.time() - t0 < 12, "%s %.3fs (incl. DNS)" % (peer, time.time() - t0))
    except OSError as e:
        chk("create_connection_dualstack_goes_v4", False, str(e))
# dual-stack AF_INET6 sockets (Linux net.ipv6.bindv6only = 0)
srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM); srv.bind(("127.0.0.1", 0)); srv.listen(4); port = srv.getsockname()[1]
c = socket.socket(socket.AF_INET6, socket.SOCK_STREAM); c.settimeout(10)
try:
    c.connect(("::ffff:127.0.0.1", port)); a, peer = srv.accept(); c.sendall(b"x"); chk("dual_v4mapped_tcp_connect", a.recv(1) == b"x"); a.close()
except OSError as e: chk("dual_v4mapped_tcp_connect", False, errno.errorcode.get(e.errno, str(e)))
c.close(); srv.close()
u4 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u4.bind(("127.0.0.1", 0)); u4.settimeout(10); up = u4.getsockname()[1]
u6 = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
try:
    u6.sendto(b"u", ("::ffff:127.0.0.1", up)); d, _ = u4.recvfrom(8); chk("dual_v4mapped_udp_sendto", d == b"u")
except OSError as e: chk("dual_v4mapped_udp_sendto", False, errno.errorcode.get(e.errno, str(e)))
u4.close(); u6.close()
l = socket.socket(socket.AF_INET6, socket.SOCK_STREAM); l.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0); l.bind(("::", 0)); l.listen(4); l.settimeout(10); lp = l.getsockname()[1]
c4 = socket.socket(socket.AF_INET, socket.SOCK_STREAM); c4.settimeout(10)
try:
    c4.connect(("127.0.0.1", lp)); a, peer = l.accept(); a.close()
    chk("dual_listener_v6only0_accepts_v4", True); chk("dual_peer_reported_v4mapped", str(peer[0]).startswith("::ffff:"), str(peer[0]))
except OSError as e:
    chk("dual_listener_v6only0_accepts_v4", False, errno.errorcode.get(e.errno, str(e))); chk("dual_peer_reported_v4mapped", False, "no connection")
c4.close(); l.close()
# A non-blocking connect to a closed loopback port: the failure must come back through poll + getsockopt(SO_ERROR) (python's settimeout() connect, curl,
# java and every event loop use that path; SOL_SOCKET options never reach the host driver, so the driver has to park the host's error in sk_err).
cs = socket.socket(); cs.bind(("127.0.0.1", 0)); closed_port = cs.getsockname()[1]; cs.close()
nb = socket.socket(socket.AF_INET, socket.SOCK_STREAM); nb.setblocking(False)
first = nb.connect_ex(("127.0.0.1", closed_port)); ready = select.select([], [nb], [], 10)[1]; soerr = nb.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR); nb.close()
chk("nonblocking_connect_refused_reports_econnrefused", first in (errno.EINPROGRESS, errno.ECONNREFUSED) and (soerr == errno.ECONNREFUSED or first == errno.ECONNREFUSED),
    "connect_ex=%s writable=%s SO_ERROR=%s" % (errno.errorcode.get(first, first), bool(ready), errno.errorcode.get(soerr, soerr)))
err, dt = connect(socket.AF_INET, socket.SOCK_STREAM, ("127.0.0.1", closed_port), 10)
chk("timeout_connect_refused_is_econnrefused", err == errno.ECONNREFUSED, "%s %.3fs" % (errno.errorcode.get(err, err), dt))
l = socket.socket(socket.AF_INET6, socket.SOCK_STREAM); l.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1); l.bind(("::", 0)); l.listen(4); lp = l.getsockname()[1]
err, dt = connect(socket.AF_INET, socket.SOCK_STREAM, ("127.0.0.1", lp), 10)
chk("dual_listener_v6only1_refuses_v4", err == errno.ECONNREFUSED, str(errno.errorcode.get(err, err)))
l.close()
s = socket.socket(socket.AF_INET6, socket.SOCK_STREAM); s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1); s.settimeout(10)
try: s.connect(("::ffff:127.0.0.1", 9)); chk("dual_v6only1_v4mapped_enetunreach", False, "connected")
except OSError as e: chk("dual_v6only1_v4mapped_enetunreach", e.errno == errno.ENETUNREACH, errno.errorcode.get(e.errno, str(e)))
s.close()
print("GUESTCHK_NET total=%d fail=%d" % (total, fails))
PY
python3 "$tmp/net.py" | tee "$tmp/net.out"
n_total=$(sed -n 's/^GUESTCHK_NET total=\([0-9]*\) fail=\([0-9]*\)$/\1/p' "$tmp/net.out"); n_fail=$(sed -n 's/^GUESTCHK_NET total=\([0-9]*\) fail=\([0-9]*\)$/\2/p' "$tmp/net.out")
total=$((total + ${n_total:-0})); fails=$((fails + ${n_fail:-1}))

# ---- curl: dual-stack goes straight to IPv4, -6 fails at once
out=$(curl -s -m 20 -o /dev/null -w "%{remote_ip} %{http_code} %{time_total}" https://www.google.com 2>&1); rc=$?
set -- $out; case "${1:-}" in *:*) ip6=1 ;; *) ip6=0 ;; esac
[ $rc -eq 0 ] && [ "${2:-}" = 200 ] && [ $ip6 -eq 0 ]; chk curl_dualstack_ipv4 $? "$out"
out=$(curl -6 -s -m 20 -o /dev/null -w "%{time_total}" https://www.google.com 2>&1); rc=$?
[ $rc -ne 0 ] && [ "$(echo "$out < 3" | bc -l 2>/dev/null || echo 0)" = 1 ]; chk curl_6_fails_fast $? "rc=$rc ${out}s"

sudo -n rm -rf /mnt/guestchk-* "$tmp" 2>/dev/null
echo "GUESTCHK_DONE total=$total fail=$fails"
