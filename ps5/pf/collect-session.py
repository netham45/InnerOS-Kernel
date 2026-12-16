#!/usr/bin/env python3
"""Collect PS5 boot/session streams into separate durable files from before launch.

Usage: collect-session.py HOST RUN_DIR COOKIE_FILE LOGIN_JSON
Only one collector may own loader TCP 9634. Stop any previous 9634 collector
before starting this process; the other ps5log ports permit multiple clients.
"""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from loader_ack_collector import AckCollector  # noqa: E402
from gasp_collector import GaspCollector, PORT as GASP_PORT  # noqa: E402

if len(sys.argv) == 3 and sys.argv[1] == "--status":
    root = Path(sys.argv[2])
    for port, name in ((9634, "loader-ack-9634.log"), (9640, "manager-ws.log"),
                       (9645, "logs-9645.log"), (9530, "logs-9530.log"), (9535, "gasp-9535.log")):
        status = root / f"status-{port}.jsonl"
        row = {}
        if status.exists():
            with status.open("rb") as source:
                source.seek(max(0, source.seek(0, os.SEEK_END) - 8192))
                if source.tell():
                    source.readline()
                for raw in source:
                    row = json.loads(raw)
        data = root / name
        row["current_data_bytes"] = data.stat().st_size if data.exists() else 0
        row["status_age_seconds"] = round(time.time() - row["utc"], 1) if "utc" in row else None
        print(json.dumps(row, sort_keys=True))
    sys.exit(0)


HOST, RUN, COOKIE, LOGIN = sys.argv[1:]
RUN = Path(RUN)
SCRIPT = Path(__file__).with_name("sottr-native-log.py")
stop = threading.Event()
child = None


def record(name, **fields):
    # Status is distinct from raw stream data: a refused attempt can never
    # overwrite or be mistaken for proof that the stream was empty.
    row = dict(utc=time.time(), port=name, **fields)
    with (RUN / f"status-{name}.jsonl").open("a", encoding="utf-8", buffering=1) as dest:
        dest.write(json.dumps(row, separators=(",", ":")) + "\n")


def stream(port):
    path = RUN / f"logs-{port}.log"
    attempts = 0
    with path.open("ab", buffering=0) as dest:
        while not stop.is_set():
            attempts += 1
            try:
                with socket.create_connection((HOST, port), timeout=1) as conn:
                    record(port, state="connected", attempt=attempts, data_bytes=path.stat().st_size)
                    conn.settimeout(1)
                    # A console reboot leaves this side half-open with no FIN;
                    # keepalive detects the dead peer so the next session reconnects.
                    conn.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE, 5)
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPINTVL, 2)
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT, 5)
                    last_data = 0
                    last_report = time.monotonic()
                    while not stop.is_set():
                        try:
                            data = conn.recv(65536)
                        except socket.timeout:
                            data = None
                        if data == b"":
                            break
                        if data:
                            dest.write(data)
                            last_data = time.monotonic()
                        now = time.monotonic()
                        if now - last_report >= 5:
                            record(port, state="receiving" if last_data > last_report else "connected-idle",
                                   data_bytes=path.stat().st_size)
                            last_report = now
                    record(port, state="disconnected", data_bytes=path.stat().st_size)
            except OSError as error:
                if attempts == 1 or attempts % 30 == 0:
                    record(port, state="retrying", attempt=attempts,
                           error=f"{type(error).__name__}: {error}", data_bytes=path.stat().st_size)
            stop.wait(1)


def gasp():
    """Last-gasp UDP datagrams (console UDP 9535): written beside the TCP streams as gasp-9535.log, which survives a stream that ends behind a window dump."""
    GaspCollector(HOST, RUN / f"gasp-{GASP_PORT}.log", GASP_PORT, stop=stop,
                  record=lambda **fields: record(GASP_PORT, **fields)).run()


def loader():
    path = RUN / "loader-ack-9634.log"
    attempts = 0
    while not stop.is_set():
        attempts += 1
        collector = AckCollector(HOST, path, connect_window=1, connect_interval=1,
                                 connect_timeout=1, silence=120, follow=True)
        collector.start()
        connected = False
        last_size = 0
        last_report = time.monotonic()
        while collector.is_alive() and not stop.wait(1):
            size = path.stat().st_size if path.exists() else 0
            if collector.connected and not connected:
                connected = True
                record(9634, state="connected", attempt=attempts, data_bytes=size)
            if connected and time.monotonic() - last_report >= 5:
                record(9634, state="receiving" if size > last_size else "connected-idle",
                       data_bytes=size)
                last_size = size
                last_report = time.monotonic()
        if collector.is_alive():
            collector.cancel()
        collector.join()
        summary = collector.summary()
        summary.update(attempt=attempts, data_bytes=path.stat().st_size if path.exists() else 0)
        record(9634, **summary)
        stop.wait(1)


def shutdown(*_):
    stop.set()
    if child is not None:
        child.terminate()


def main():
    global child
    os.umask(0o077)
    RUN.mkdir(parents=True, exist_ok=True)
    signal.signal(signal.SIGTERM, shutdown)
    signal.signal(signal.SIGINT, shutdown)
    for port in (9645, 9530):
        threading.Thread(target=stream, args=(port,), daemon=True).start()
    threading.Thread(target=loader, daemon=True).start()
    threading.Thread(target=gasp, daemon=True).start()
    while not stop.is_set():
        with (RUN / "native-status.log").open("ab", buffering=0) as out:
            child = subprocess.Popen([sys.executable, str(SCRIPT), f"http://{HOST}:9640",
                                      COOKIE, str(RUN), LOGIN], stdout=out, stderr=out)
            record(9640, state="starting", pid=child.pid,
                   data_bytes=(RUN / "manager-ws.log").stat().st_size if (RUN / "manager-ws.log").exists() else 0)
            connected = False
            last_size = 0
            attempts = 0
            while child.poll() is None and not stop.wait(1):
                ready = (RUN / "native-ready.json").exists()
                log = RUN / "manager-ws.log"
                size = log.stat().st_size if log.exists() else 0
                if ready != connected:
                    connected = ready
                    record(9640, state="connected" if ready else "retrying", data_bytes=size)
                attempts += 1
                if attempts % 5 == 0:
                    record(9640, state=("receiving" if size > last_size else "connected-idle") if ready else "retrying",
                           attempt=attempts, data_bytes=size)
                    last_size = size
            if child.poll() is None:
                child.terminate()
            result = child.wait()
            child = None
            record(9640, state="stopped", exit_code=result,
                   data_bytes=(RUN / "manager-ws.log").stat().st_size if (RUN / "manager-ws.log").exists() else 0)
        stop.wait(1)


if __name__ == "__main__":
    main()
