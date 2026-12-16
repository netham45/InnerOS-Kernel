#!/usr/bin/env python3
"""Collect the console's last-gasp UDP datagrams (ps5_wayland common/ps5log/gasp.c) into one durable file.

The console sends nothing until it hears from the PC: this collector sends `gasp-hello` to UDP <host>:<port> about once a second from the socket it
also receives on, so the console learns the PC (and re-learns it after every console restart).  Every datagram is appended as

    <receive time, seconds since the epoch, 6 decimals> <datagram text, one line>

so the receive time (the PC clock) orders datagrams of different sources and shows the gaps; the console's own `up=` (CLOCK_MONOTONIC ms) and global `k=`
sequence are inside the text.  tools: ps5/pf/pfhb.py --gasp <file>.

usage: gasp_collector.py HOST OUTFILE [--port 9535]   (stops on SIGINT/SIGTERM)
"""
import argparse
import os
import signal
import socket
import threading
import time

PORT = 9535
HELLO = b"gasp-hello"


class GaspCollector:
    def __init__(self, host, path, port=PORT, hello_interval=1.0, stop=None, record=None, report_interval=5.0):
        self.host, self.path, self.port = host, path, port
        self.hello_interval = hello_interval
        self.report_interval = report_interval
        self.stop = stop or threading.Event()
        self.record = record or (lambda **fields: None)
        self.datagrams = 0
        self.bytes = 0

    def run(self):
        last_hello = 0.0
        last_report = time.monotonic()
        last_count = 0
        state = "waiting"
        with open(self.path, "ab", buffering=0) as dest, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind(("", 0))
            sock.settimeout(0.1)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
            while not self.stop.is_set():
                now = time.monotonic()
                if now - last_hello >= self.hello_interval:
                    try:
                        sock.sendto(HELLO, (self.host, self.port))
                    except OSError:
                        pass  # no route while the console is down: keep saying hello
                    last_hello = now
                try:
                    data, _ = sock.recvfrom(2048)
                except socket.timeout:
                    data = None
                except OSError:
                    data = None  # ECONNREFUSED from an ICMP port-unreachable of an earlier hello
                if data:
                    text = data.decode("utf-8", "replace").rstrip("\n").replace("\n", " ")
                    dest.write(f"{time.time():.6f} {text}\n".encode())
                    self.datagrams += 1
                    self.bytes += len(data)
                now = time.monotonic()
                if now - last_report >= self.report_interval:
                    state = "receiving" if self.datagrams > last_count else ("connected-idle" if last_count else "waiting")
                    self.record(state=state, data_bytes=os.path.getsize(self.path), datagrams=self.datagrams)
                    last_count = self.datagrams
                    last_report = now


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("host")
    parser.add_argument("outfile")
    parser.add_argument("--port", type=int, default=PORT)
    args = parser.parse_args()
    stop = threading.Event()
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    GaspCollector(args.host, args.outfile, args.port, stop=stop).run()


if __name__ == "__main__":
    main()
