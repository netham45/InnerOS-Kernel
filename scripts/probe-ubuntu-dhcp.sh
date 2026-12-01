#!/bin/sh
# Run as root inside the disposable Ubuntu/K6 guest, with --netdev.
# This replaces the image's static networkd configuration for this boot.
set -eu
export LC_ALL=C
iface=eth0
profile=lkl-dhcp-qualification

if ! command -v nmcli >/dev/null; then
    apt-get -o APT::Update::Error-Mode=any update
    DEBIAN_FRONTEND=noninteractive apt-get -y --no-install-recommends install network-manager
fi

on_exit() {
    rc=$?
    trap - EXIT
    if [ "$rc" -ne 0 ]; then
        ip -4 address show dev "$iface" >&2 || :
        ip -4 route show dev "$iface" >&2 || :
        resolvectl status "$iface" >&2 || :
        journalctl -b -u NetworkManager --no-pager -n 100 >&2 || :
    fi
    exit "$rc"
}
trap on_exit EXIT

systemctl stop NetworkManager.service
# Exercise client and server ports in both families before NM starts DHCP.
# Register epoll before bind to check the FD's readiness survives the switch
# to the guest UDP stack.
python3 - <<'PY'
import ctypes
import errno
import select
import socket

class SockFilter(ctypes.Structure):
    _fields_ = [("code", ctypes.c_ushort), ("jt", ctypes.c_ubyte),
                ("jf", ctypes.c_ubyte), ("k", ctypes.c_uint)]


class SockFprog(ctypes.Structure):
    _fields_ = [("len", ctypes.c_ushort), ("filter", ctypes.POINTER(SockFilter))]


# Drop all packets using the same pre-bind SO_ATTACH_FILTER as n-dhcp4.
# The hosted transport does not run this guest cBPF filter on packets.
libc = ctypes.CDLL(None, use_errno=True)
drop = SockFilter(0x06, 0, 0, 0)  # BPF_RET | BPF_K
fprog = SockFprog(1, ctypes.pointer(drop))

for family, address, sender_port, receiver_port in (
    (socket.AF_INET, "127.0.0.1", 67, 68),
    (socket.AF_INET6, "::1", 547, 546),
):
    with socket.socket(family, socket.SOCK_DGRAM) as sender, \
         socket.socket(family, socket.SOCK_DGRAM) as receiver, \
         socket.socket(family, socket.SOCK_DGRAM) as duplicate, \
         select.epoll() as epoll:
        epoll.register(receiver, select.EPOLLIN)
        if libc.setsockopt(receiver.fileno(), socket.SOL_SOCKET, 26,
                           ctypes.byref(fprog), ctypes.sizeof(fprog)):
            cause = ctypes.get_errno()
            raise OSError(cause, "SO_ATTACH_FILTER")
        receiver.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"lo\0")
        receiver.bind((address, receiver_port))
        assert receiver.getsockname()[1] == receiver_port
        assert receiver.getsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, 16) == b"lo\0"
        try:
            duplicate.bind((address, receiver_port))
        except OSError as exc:
            assert exc.errno == errno.EADDRINUSE, exc
        else:
            raise AssertionError("a duplicate DHCP receive port was accepted")
        sender.bind((address, sender_port))
        sender.sendto(b"drop-this", receiver.getsockname())
        assert not epoll.poll(0.1), "the guest UDP filter was not retained"
        receiver.setsockopt(socket.SOL_SOCKET, 27, 0)  # SO_DETACH_FILTER
        sender.sendto(b"guest-dhcp", receiver.getsockname())
        assert epoll.poll(3) == [(receiver.fileno(), select.EPOLLIN)]
        packet, source = receiver.recvfrom(128, socket.MSG_DONTWAIT)
        assert packet == b"guest-dhcp" and source[1] == sender_port, (packet, source)
        print("DHCP_GUEST_PORTS", address, sender_port, receiver_port)

# Send a unicast DHCPREQUEST through the virtio NIC to its DHCP server.
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
    client.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"eth0\0")
    client.bind(("10.0.2.15", 68))
    client.connect(("10.0.2.2", 67))
    with open("/sys/class/net/eth0/address") as address:
        mac = bytes.fromhex(address.read().strip().replace(":", ""))
    bootp = bytearray(236)
    bootp[:8] = b"\x01\x01\x06\x00LKL4"
    bootp[12:16] = socket.inet_aton("10.0.2.15")  # ciaddr for renewal
    bootp[28:34] = mac
    client.settimeout(3)
    client.send(bootp + b"\x63\x82\x53\x63\x35\x01\x03\xff")
    reply = client.recv(1024)
    assert reply[0] == 2 and reply[4:8] == b"LKL4", reply
    assert reply[16:20] == bootp[12:16] and reply[236:243] == b"\x63\x82\x53\x63\x35\x01\x05", reply
    print("DHCP_GUEST_RENEWAL", client.getsockname(), client.getpeername())
PY
systemctl stop systemd-networkd.socket systemd-networkd.service

# The cloud image's NetworkManager defaults can mark Ethernet devices
# strictly unmanaged. Override that test-image policy only for this boot.
mkdir -p /run/NetworkManager/conf.d
cat >/run/NetworkManager/conf.d/99-lkl-dhcp-probe.conf <<'CONF'
[main]
dhcp=internal
no-auto-default=eth0
[keyfile]
unmanaged-devices=*,except:interface-name:eth0
[device-lkl-dhcp-probe]
match-device=interface-name:eth0
managed=1
CONF

systemctl start NetworkManager.service
nmcli device set "$iface" managed yes
nmcli device disconnect "$iface" || :
ip -4 address flush dev "$iface" scope global
ip -4 route flush dev "$iface"
nmcli connection add type ethernet ifname "$iface" con-name "$profile" \
    ipv4.method auto ipv4.may-fail no ipv6.method disabled connection.autoconnect no
nmcli --wait 30 connection up "$profile"

# Inspect again after the packet-socket to UDP transition, which used to
# make NM remove its just-acquired address and routes.
sleep 2
nmcli -g GENERAL.STATE device show "$iface" | grep -x '100 (connected)'
nmcli -g DHCP4.OPTION device show "$iface" | grep -F 'dhcp_server_identifier = 10.0.2.2'
ip -4 -o address show dev "$iface" scope global | grep -F 'inet 10.0.2.15/24 '
ip -4 route show default dev "$iface" proto dhcp | grep -E '^default via 10\.0\.2\.2([[:space:]]|$)'
resolvectl dns "$iface" | grep -E '1\.1\.1\.1[[:space:]]+8\.8\.8\.8([[:space:]]|$)'
# Give resolved time to switch upstreams before the libc stub gives up.
RES_OPTIONS='timeout:30 attempts:1' getent ahostsv4 archive.ubuntu.com
printf 'NETWORKMANAGER_DHCP_OK %s\n' "$iface"
