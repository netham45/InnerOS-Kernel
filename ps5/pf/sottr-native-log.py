#!/usr/bin/env python3
"""Capture authenticated InnerOS logs, including unmodified per-frame records."""
import argparse
import base64
from collections import Counter, deque
from http.cookies import SimpleCookie
from contextlib import closing
import json
import os
from pathlib import Path
import re
import signal
import socket
import ssl
import time
from urllib.parse import urlsplit
from urllib.request import Request, urlopen
from urllib.error import HTTPError

SAMPLE = re.compile(r"\bps5: guestpc tsc=[0-9a-f]+ pid=([0-9]+) tid=[0-9]+ pc=[0-9a-f]+\b")
SECRET = re.compile(r"access code|login code|pairing code|authorization token", re.I)
DONATE = r"\b(?:ps5wl_)?donate:\s+(?:ps5wl_donate:\s+)?"
EXTENT = re.compile(DONATE + r"extent (\d+) phys=(0x[0-9a-f]+) len=(0x[0-9a-f]+)(?=\s|$)", re.I)
ALLOCATED = re.compile(DONATE + r"(\d+) extent\(s\), (\d+) MiB of direct memory allocated and mapped")
RELEASED = re.compile(DONATE + r"released \d+ extent\(s\)")
GIB = 1 << 30


class DonationEvidence:
    """Reduce one compositor allocation attempt, excluding released extents."""

    def __init__(self):
        self.extents = []

    def add(self, event):
        if event.get("source") != "compositor":
            return None
        text = event.get("text", "")
        if RELEASED.search(text):
            self.extents.clear()
        if match := EXTENT.search(text):
            index, phys, length = int(match[1]), int(match[2], 16), int(match[3], 16)
            self.extents.append((index, phys, length, event))
        if not (done := ALLOCATED.search(text)):
            return None
        rows = self.extents
        self.extents = []
        starts = sorted(row[1] for row in rows)
        if (int(done[1]), int(done[2])) != (3, 3072):
            reason = "allocation summary is not three extents totaling 3072 MiB"
        elif sorted(row[0] for row in rows) != [1, 2, 3]:
            reason = "expected one physical extent record each for indices 1, 2, and 3"
        elif any(length != GIB for _, _, length, _ in rows):
            reason = "an extent is not exactly 1 GiB"
        elif any(phys < 4 * GIB for _, phys, _, _ in rows):
            reason = "an extent begins below physical 4 GiB"
        elif any(a + GIB > b for a, b in zip(starts, starts[1:])):
            reason = "physical extents overlap"
        else:
            reason = None
        return {
            "ok": reason is None,
            "reason": reason,
            "extents": [
                {"index": index, "phys": hex(phys), "len": hex(length), "event": row}
                for index, phys, length, row in rows
            ],
            "completion": event,
        }


def publish(path, data):
    pending = path.with_suffix(".tmp")
    pending.write_text(json.dumps(data) + "\n")
    pending.replace(path)


def sample_pid(text):
    match = SAMPLE.search(text)
    return int(match[1]) if match else None


PF = re.compile(r"^pf (core|gpud|comp) ([^ ]+)(?= )")
PACKED = re.compile(r"^pfb (core|gpud|comp) w=(\d+) n=([1-9]\d*) ([A-Za-z0-9+/]+={0,2})$")
WIN_FIELD = re.compile(r"([a-z][a-z0-9_]*)=(\S*)")
WIN_REQUIRED = ("w", "t0", "t1", "recs", "dropped")
WIN_OPTIONAL_NUMERIC = ("base", "tsc0", "tsc1")
RECORD = re.compile(r"^w=(\d+) t=\d+ d=\d+ tid=\d+ a=\d+ b=\d+ c=\d+$")


def window_header(payload):
    fields = {}
    for token in payload.split():
        match = WIN_FIELD.fullmatch(token)
        if match is None or match[1] in fields:
            return None
        fields[match[1]] = match[2]
    if ("tsc0" in fields) != ("tsc1" in fields):
        return None
    numeric = (*WIN_REQUIRED, *(key for key in WIN_OPTIONAL_NUMERIC if key in fields))
    if any(not re.fullmatch(r"[0-9]+", fields.get(key, "")) for key in numeric):
        return None
    return int(fields["w"]), int(fields["recs"]), int(fields["dropped"])


class Delivery:
    def __init__(self):
        self.lines = Counter()
        self.records = Counter()
        self.headers = {}
        self.errors = Counter()
        self.size = 0

    def line(self, text):
        size = len(text.encode("utf-8"))
        self.size += size + 1
        if text.startswith("pf transport: "):
            self.errors[text.removeprefix("pf transport: ")] += 1
            return
        if text.startswith("pfb "):
            packed = PACKED.fullmatch(text)
            if not packed or size > 960 or len(packed[4]) % 4:
                self.errors["malformed packed batch"] += 1
                return
            layer, wid, count, _ = packed.groups()
            self.lines[layer] += 1
            self.records[layer, int(wid)] += int(count)
            return
        match = PF.match(text)
        if not match:
            self.errors["malformed profiling line"] += 1
            return
        layer, kind = match.groups()
        self.lines[layer] += 1
        payload = text[match.end():].lstrip()
        if kind == "win" and (header := window_header(payload)) is not None:
            wid, recs, dropped = header
            key = (layer, wid)
            if key in self.headers:
                self.errors["duplicate window header"] += 1
            self.headers[key] = (recs, dropped)
        elif kind not in ("win", "clock", "thr", "hthr", "path", "drop") and (record := RECORD.fullmatch(payload)):
            self.records[layer, int(record[1])] += 1
        elif kind not in ("clock", "thr", "hthr", "path", "drop"):
            self.errors["malformed record or header"] += 1

    def report(self):
        windows = []
        for layer, wid in sorted(self.headers.keys() | self.records.keys()):
            declared, dropped = self.headers.get((layer, wid), (None, None))
            received = self.records[layer, wid]
            windows.append(dict(layer=layer, window=wid, declared=declared,
                                received=received, dropped=dropped, complete=declared == received))
        return dict(lines=dict(self.lines), bytes=self.size, errors=dict(self.errors), windows=windows)


class AuthExpired(OSError):
    pass


def reauthenticate(manager, login, cookie_path):
    request = Request(f"{manager.scheme}://{manager.netloc}/api/login",
                      data=login.read_bytes(),
                      headers={"X-InnerOS": "1", "Content-Type": "application/json"})
    with urlopen(request, timeout=2) as response:
        cookies = SimpleCookie()
        for header in response.headers.get_all("Set-Cookie", []):
            cookies.load(header)
        if "inneros" not in cookies:
            raise OSError("manager login returned no session cookie")
        value = cookies["inneros"].value
    pending = cookie_path.with_suffix(".tmp")
    pending.write_text(f"inneros={value}\n")
    pending.replace(cookie_path)


class Capture:
    def __init__(self, ready):
        self.ready = ready
        self.connection = None
        self.stopping = False

    def stop(self, *_):
        self.stopping = True
        if self.connection is not None:
            try:
                # Interrupt an idle read. The reader still consumes any
                # complete frames already in its Python receive buffer.
                self.connection.shutdown(socket.SHUT_RD)
            except OSError:
                pass

    def pull(self, manager, cookie, start):
        host, port = manager.hostname, manager.port
        key = base64.b64encode(os.urandom(16)).decode()
        with socket.create_connection((host, port), timeout=1) as raw:
            conn = ssl.create_default_context().wrap_socket(raw, server_hostname=host) if manager.scheme == "https" else raw
            self.connection = conn
            try:
                if self.stopping:
                    return
                with conn, conn.makefile("rb", buffering=65536) as stream:
                    origin = f"{manager.scheme}://{manager.netloc}"
                    conn.sendall((f"GET /ws/logs?from={start} HTTP/1.1\r\nHost: {manager.netloc}\r\n"
                                  "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                                  f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
                                  f"Origin: {origin}\r\nCookie: inneros={cookie}\r\n\r\n").encode())
                    status = stream.readline().split(b" ", 2)
                    if len(status) >= 2 and status[1] in (b"401", b"403"):
                        raise AuthExpired("manager session expired")
                    if len(status) < 2 or status[1] != b"101":
                        raise OSError("native log WebSocket upgrade denied")
                    while (header := stream.readline()) != b"\r\n":
                        if not header:
                            return
                    conn.settimeout(20)  # manager pings every 15 s, including when there is no data
                    yield None  # handshake completed before boot/game start
                    while len(pair := stream.read(2)) == 2:
                        final, opcode, size = pair[0] & 128, pair[0] & 15, pair[1] & 127
                        if size >= 126:
                            width = 2 if size == 126 else 8
                            field = stream.read(width)
                            if len(field) != width:
                                return
                            size = int.from_bytes(field, "big")
                        if size > 1 << 20 or not final or pair[1] & 128:
                            raise ValueError("invalid native log frame")
                        data = stream.read(size)
                        if len(data) != size or opcode == 8:
                            return
                        if opcode == 9 and not self.stopping:
                            if size > 125:
                                raise ValueError("invalid WebSocket ping")
                            mask = os.urandom(4)
                            conn.sendall(bytes((0x8A, 0x80 | size)) + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))
                        if opcode == 1:
                            yield json.loads(data)
            finally:
                self.connection = None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manager", type=urlsplit)
    parser.add_argument("cookie", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("login", type=Path, nargs="?", help="manager login JSON for automatic re-authentication")
    args = parser.parse_args()
    os.umask(0o077)
    seq = 0
    seen = set()
    recent = []
    # A restarted collector may replay the manager's ring. Keep the tail of
    # the existing log so reconnects do not duplicate PF windows.
    previous = args.output / "manager-ws.log"
    if previous.exists():
        with previous.open("rb") as stream:
            stream.seek(max(0, stream.seek(0, os.SEEK_END) - (1 << 20)))
            if stream.tell():
                stream.readline()
            for raw in stream:
                try:
                    row = json.loads(raw)
                    if "seq" in row:
                        recent.append((row["seq"], row["ms"]))
                except (ValueError, KeyError):
                    continue
    recent = deque(recent[-16384:])
    seen.update(recent)
    delivery = Delivery()
    capture = Capture(args.output / "native-ready.json")
    signal.signal(signal.SIGTERM, capture.stop)
    signal.signal(signal.SIGINT, capture.stop)
    donation = DonationEvidence()
    samples = args.output / "guestpc"
    samples.mkdir(exist_ok=True)
    pf_path = args.output / "pf.log"
    try:
        # Each completed WebSocket event reaches the PC page cache before its
        # sequence is acknowledged. A console crash never waits for 256 KiB
        # of future events or for a graceful collector shutdown.
        with (args.output / "manager-ws.log").open("a", encoding="utf-8", buffering=1) as out, \
                pf_path.open("a", encoding="utf-8", buffering=1) as pf:
            while not capture.stopping:
                cookies = args.cookie.read_text() if args.cookie.exists() else ""
                cookie = re.search(r"\binneros\s+(\S+)", cookies) or re.search(r"\binneros=([^;\s]+)", cookies)
                if not cookie:
                    if args.login is None:
                        raise ValueError("manager cookie not found and no login JSON provided")
                    try:
                        reauthenticate(args.manager, args.login, args.cookie)
                    except (OSError, HTTPError, ValueError) as error:
                        print(f"manager login unavailable ({type(error).__name__}); retrying", flush=True)
                        time.sleep(1)
                    continue
                # A new manager process starts its sequence over; asking from
                # zero also recovers the entire still-buffered ring on reconnect.
                with closing(capture.pull(args.manager, cookie[1], 0)) as events:
                    while True:
                        try:
                            event = next(events)
                        except StopIteration:
                            break
                        except AuthExpired:
                            if args.login is not None:
                                try:
                                    reauthenticate(args.manager, args.login, args.cookie)
                                    print("manager session renewed", flush=True)
                                except (OSError, HTTPError, ValueError):
                                    print("manager re-authentication failed", flush=True)
                            else:
                                print("manager session expired; no login JSON provided", flush=True)
                            break
                        except (OSError, ValueError) as error:
                            # Do not print cookie bytes or response bodies.
                            print(type(error).__name__, flush=True)
                            break
                        if event is None:
                            publish(capture.ready, {"connected": True, "utc": time.time()})
                            continue
                        if event.get("gap"):
                            delivery.errors["manager replay gap"] += 1
                            out.write(json.dumps(event) + "\n")
                            seq = event["from"]
                            continue
                        number = event["seq"]
                        identity = (number, event["ms"])
                        if identity in seen:
                            continue
                        if seq and number > seq:
                            delivery.errors["manager sequence discontinuity"] += 1
                        seen.add(identity)
                        recent.append(identity)
                        if len(recent) > 16384:
                            seen.discard(recent.popleft())
                        text = event["text"]
                        profiling = text.startswith(("pf core ", "pf comp ", "pf gpud ",
                                                     "pfb ", "pf transport: "))
                        if profiling:
                            pf.write(text + "\n")
                            delivery.line(text)
                        if profiling or not SECRET.search(text):
                            out.write(json.dumps(event, separators=(",", ":")) + "\n")
                        # Line-buffered writes are visible to the PC collector
                        # immediately, including the last event before a reset.
                        seq = number + 1
                        if profiling:
                            continue
                        evidence = donation.add(event)
                        if (evidence is not None or "ps5: ram direct:" in text or
                                "session: donor range selected=" in text):
                            # The prelaunch gate consults the live event log.
                            # Publish the evidence before the ready sidecar.
                            out.flush()
                        if evidence is not None:
                            publish(args.output / "donation.json", evidence)
                        if event.get("source") == "manager" and text in ("guest_failed", "Linux powered off"):
                            out.flush()
                            pf.flush()
                            publish(args.output / "native-terminal.json", event)
                        if (pid := sample_pid(text)) is not None:
                            proof = samples / f"{pid}.json"
                            if not proof.exists():
                                publish(proof, event)
                                print(f"GUESTPC_SAMPLE pid={pid} seq={event.get('seq')}", flush=True)
                capture.ready.unlink(missing_ok=True)
                if not capture.stopping:
                    time.sleep(0.25)
            for dest in (out, pf):
                dest.flush()
                os.fsync(dest.fileno())
    except (OSError, ValueError, KeyError):
        delivery.errors["collector failed"] += 1
        raise
    finally:
        capture.ready.unlink(missing_ok=True)
        publish(args.output / "pf-delivery.json", delivery.report())


if __name__ == "__main__":
    main()
