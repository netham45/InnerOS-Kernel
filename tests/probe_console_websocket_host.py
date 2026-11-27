#!/usr/bin/env python3
"""UNIT: the console WebSocket probe's single-frame reader.

The session-gates probe watches two sockets in one loop (the viewer it keeps and the slow viewer it expects the server to drop). Waiting
for the next data frame on the kept viewer swallowed the server's 15 s pings, each of which re-armed the socket timeout, so a loaded host
that delivered the slow viewer's EOF after the first ping hung the probe until the server's own 120 s lifetime ended. receive_one() must
return after any one frame.
"""
import importlib.util
import json
from pathlib import Path
import socket
import struct
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]


def load():
    spec = importlib.util.spec_from_file_location("probe_console_websocket", ROOT / "scripts/probe-console-websocket.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def frame(opcode, payload=b""):
    return bytes((0x80 | opcode, len(payload))) + payload


def slow_viewer_scenario(probe, read_kept, cap):
    """A kept viewer that gets a ping at 0.1 s and again every 0.2 s (a 15 s server ping, scaled) and a slow viewer the server closes at 0.6 s.

    Returns (slow viewer seen closed, seconds spent); the watch is abandoned at `cap` seconds by closing the kept socket from outside, like the server's lifetime."""
    kept_server, kept = socket.socketpair()
    slow_server, slow = socket.socketpair()
    kept.settimeout(1.0)                                         # the probe's per-recv timeout, scaled: every ping re-arms it
    slow.setblocking(False)
    done = threading.Event()

    def server():
        start = time.monotonic()
        time.sleep(0.1)
        closed = False
        while not done.is_set() and time.monotonic() - start < cap:
            try:
                kept_server.sendall(frame(9))
            except OSError:
                return
            if not closed and time.monotonic() - start >= 0.6:
                slow_server.close()
                closed = True
            time.sleep(0.2)

    thread = threading.Thread(target=server, daemon=True)
    thread.start()
    started = time.monotonic()
    result = {}

    def watch():
        try:
            result["closed"] = probe.watch_slow_viewer(kept, {}, slow, started, 5, read_kept)
        except OSError as error:
            result["error"] = repr(error)

    watcher = threading.Thread(target=watch, daemon=True)
    watcher.start()
    watcher.join(cap)
    elapsed = time.monotonic() - started
    hung = watcher.is_alive()
    done.set()
    kept_server.close()
    watcher.join(2)
    kept.close()
    slow.close()
    return result.get("closed", False), elapsed, hung


def main():
    probe = load()
    checks = {}
    server, client = socket.socketpair()
    client.settimeout(2)
    state = {}
    server.sendall(frame(9, b"hi") + frame(10) + frame(2, struct.pack("!Q", 0) + b"abc"))
    checks["ping_returns_none"] = probe.receive_one(client, state) is None and state.get("pings") == 1
    answered = server.recv(64)                                  # the masked pong the probe sent back
    checks["pong_sent"] = len(answered) > 0 and (answered[0] & 0x0F) == 10
    checks["pong_returns_none"] = probe.receive_one(client, state) is None
    checks["data_returned"] = probe.receive_one(client, state) == b"abc" and state["offset"] == 3
    # a lone ping with nothing after it: receive_one returns at once, receive_output would wait for the data frame
    server.sendall(frame(9))
    checks["lone_ping_returns"] = probe.receive_one(client, state) is None and state["pings"] == 2
    server.recv(64)
    client.settimeout(0.3)
    try:
        probe.receive_output(client, state)
        checks["receive_output_waits_for_data"] = False
    except socket.timeout:
        checks["receive_output_waits_for_data"] = True
    server.sendall(frame(8))
    client.settimeout(2)
    try:
        probe.receive_one(client, state)
        checks["close_raises_eof"] = False
    except EOFError:
        checks["close_raises_eof"] = True
    server.close()
    client.close()
    closed, elapsed, hung = slow_viewer_scenario(probe, probe.receive_one, 3.0)
    checks["new_loop_sees_slow_close_before_pings_end"] = closed and not hung and elapsed < 2.0
    closed, elapsed, hung = slow_viewer_scenario(probe, probe.receive_output, 3.0)
    checks["old_loop_hangs_on_pings"] = hung and not closed
    ok = all(checks.values())
    print(json.dumps(dict(test="probe_console_websocket_host", scope="unit", checks=checks, ok=ok)))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
