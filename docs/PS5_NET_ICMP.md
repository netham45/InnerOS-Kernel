# Guest ICMP echo through the NAT NIC (LKL_TARGET_NET_ICMP)

## Why

The guest's TCP and UDP sockets are host sockets (`kernel/net/socket.c` -> `core/net/net_sock.c`); its NIC is the NAT variant of `core/dev/dev_net.c` with a virtual router (`core/dev/dev_net_nic.c`)
that answers ARP, DHCP and an ICMP echo **to the gateway** only. Everything else a guest transmits on the NIC was dropped, so in the guest

* `ping 10.0.2.2` works, `ping 8.8.8.8` / `ping google.com` times out (the guest root's raw ICMP socket sends the echo through eth0 and the router has no answer for it),
* a normal user gets `ping: socktype: SOCK_RAW / socket: Operation not permitted` when the image lacks the `cap_net_raw` file capability. iputils first tries
  `socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)`; the host-socket layer maps it to `kern_socket(AF_INET, SOCK_DGRAM, 1)`, which FreeBSD answers `EPROTONOSUPPORT` (no such protosw), and ping then
  falls back to a raw socket (`af_inet.c`: `EPERM` without `CAP_NET_RAW`). With the capability a normal user reaches the same router drop as root.

The proxy removes the router drop. It does not change the guest's socket layer or its image.

## What it does (default OFF)

`-DLKL_TARGET_NET_ICMP=1` (`core/include/lkl_target.h`; the PS5 console build passes it in `PS5_EXTRA_CFLAGS`):

```
guest NIC TX --dev_net.c net_nat_tx--> lkl_nic_icmp_classify (dev_net_nic.c, pure)
                                          FORWARD --> lkl_net_icmp_echo (any thread, never blocks): 32-slot pending ring
                                          REFUSE_* -> lkl_net_icmp_refused (counter)
lkl-net thread (net_sock.c net_main -> icmp_pump, net_icmp.inc):
   ring --> outstanding table (64 entries: dst, id, seq, 10 s lifetime) --> kern_sendit on ONE raw ICMP socket
   host reply --> raw socket readiness upcall --> own irq source --> kick --> soreceive --> match (src, id, seq)
   --> sink registered by the NIC (net_icmp_sink in dev_net.c) --> lkl_nic_icmp_frame builds the Ethernet frame straight into the RX FIFO --> guest RX queue
```

* The raw socket is `kern_socket(td, AF_INET, SOCK_RAW|SOCK_NONBLOCK, IPPROTO_ICMP)`, created on the first echo on the lkl-net thread (its descriptor lives in that thread's process like every guest socket);
  its readiness upcall is counted in `upcalls_armed` (the unload gate) and closed at teardown / DEAD. No other host call is added.
* Forwarded: IPv4 echo requests (type 8, code 0), whole packets (no MF / offset), at most 1480 ICMP bytes, TTL >= 2, destination not the gateway, not in the guest's /24, not 0/8, 127/8, multicast, class E.
  TTL is not propagated (the host sends with its default TTL; the reply carries the host's remaining TTL).
* Not covered: ICMP errors (time exceeded, unreachable: `traceroute`, an unreachable host just times out), IPv6, fragmented pings (`ping -s 2000`), `SOCK_DGRAM` ICMP sockets of the guest (still `EPROTONOSUPPORT`, ping falls back).
* Memory is fixed: one 52 KiB block allocated by `lkl_net_init`, nothing per packet, nothing printed from these paths.

## Failing soft

If `kern_socket(SOCK_RAW, IPPROTO_ICMP)` fails (the PS5 may refuse it: `EPERM`), the proxy latches `FAILED`: `sock_fail` and `sock_errno` (the FreeBSD errno) record it, the pending echo and every later one are dropped
as `drop_nosock` at once on the producing thread (no queue, no `kern_socket`), and the next attempt is not before 30 s later. The guest sees the same timeout as without the knob. A request the NIC accepted but the
host could not send (`drop_send`, `send_errno`), a full ring (`drop_ring`), a full table (`drop_table`) and refusals of the classifier (`drop_dst/frag/ttl/size`) are counted the same way.

## Counters (read after a console run)

Written by the periodic `ps5: stats` line (every 15 s from the guest's tick programming; `core/target/ps5/ps5_ptpool.c` -> `lkl_net_icmp_line`) and by `lkl_net_dump` (`snapshot core --threads`), three ring lines,
silent until a counter moved:

```
ps5: stats: net-icmp req=<accepted> sent=<sent to host> rep=<replies given to guest> rep_drop=<sink refused> expired=<no reply in 10 s> unmatched=<host echo replies matching nothing> wake=<upcall wakes>
ps5: stats: net-icmp-sock state=<0 untried 1 open 2 failed> open=<sockets opened> fail=<kern_socket failures> errno=<last FreeBSD errno of kern_socket> send_errno=<last send errno>
ps5: stats: net-icmp-drop ring=.. table=.. nosock=.. send=.. down=.. dst=.. frag=.. ttl=.. size=..
```

Reading: `state=2 errno=1` = the PS5 refused the raw socket (EPERM), the proxy cannot work there. `req>0 sent>0 rep=0 expired>0 wake=0` = the host sent the echo and nothing came back through the socket
(routing / the PS5 stack). `rep>0` with the guest still timing out = the NIC side (`rep_drop`, RX buffers).

## Tests

* `python3 tests/core_net_nic_host.py` - classifier, frame builder, the device hand-off and sink (off and on, plain and ASAN+UBSAN).
* `python3 tests/core_net_host.py [--icmp 0|1] [--tsan]` - the lkl-net side against a mock FreeBSD socket layer: round trip, matching, expiry, table full, ring full, socket refused (no storm, recovery), send error,
  teardown with the socket open and under DEAD, sink withdrawal while running; `--icmp 0` asserts the knob-off build carries no proxy symbols.
* `python3 tests/core_net_icmp_mutants.py` - 32 failing mutants, each killed by a named check.
* `python3 scripts/core-icmp.py on|off --blob BLOB --slot N --tier 11|14` - FreeBSD slot VM (blob built with `LKL_TARGET_NET_NAT=1`, and `LKL_TARGET_NET_ICMP=1` for `on`): a Linux fixture
  (`fixtures/icmp_proxy_probe.c`) pings a lo0 alias of the VM through the proxy (`on`: 3 echoes + a 1472-byte one answered, counters `req=4 sent=4 rep=4 ttl=1`) and times out without it (`off`: gateway answered, target not).
  A host of the guest's own /24 never produces an echo frame (the router answers ARP for the gateway only), so `drop_dst` stays 0 there; it counts a guest that routes such an address to the gateway.
