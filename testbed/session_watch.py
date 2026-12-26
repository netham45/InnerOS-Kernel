#!/usr/bin/env python3
"""Reads every console session from the collector's logs as it runs and reports its faults.

  session_watch.py follow RUN OUT               the service: follow RUN's logs from where it left off
  session_watch.py replay RUN OUT LOG START [END]
                                               read bytes START..END of logs-9530.log or manager-ws.log
  session_watch.py replay RUN OUT status [FROM [TO]]
                                               read the collector's status rows of Unix times FROM..TO

OUT/events.log gets one line per event (time, build, console uptime, fault). OUT/sessions/ holds one summary per session.
"""
import heapq
import json
import lzma
import os
import re
import sys
import time

CONSOLE = "logs-9530.log"
MANAGER = "manager-ws.log"
# The collector's own rows, one every 5 s: bytes of the console log taken, and status datagrams (UDP) taken.
LOG_STATUS = "status-9530.jsonl"
GASP_STATUS = "status-9535.jsonl"
PART = 256 << 20          # uncompressed size of each rotated FILE.partNNNNN.xz
CHUNK = 4 << 20

HELD_MS = 30_000          # a free, or a queue entry, this old is a fault
NO_FRAME_MS = 120_000     # an idle desktop still redraws its clock every minute
SILENT_S = 60             # no log for this long while the datagrams arrive
DATAGRAM_GAP_S = 15       # a longer pause and the datagrams have not been arriving all along
UNCLEAN = (b"recovery complete", b"orphan inode", b"uncleanly shut down")
REFUSED_TEXT = (b"res create REFUSED", b"context lost via", b"host memory allocation has failed",
                b"EGL client context create failed", b"Framebuffer incomplete", b"eglSwapBuffers failed",
                b"egl gbm swapchain")
CREATE_CMDS = {0x101: "2D", 0x10c: "blob", 0x204: "3D", 0xf02: "texture/buffer", 0xf03: "pool chunk"}

UPTIME = re.compile(rb"^\[(\d+) ms\] ")
IDENTITY = re.compile(rb"launcher=v[\d.]+-(pf\d+) frontend=v[\d.]+-(pf\d+) \S+ kernel=v[\d.]+-(pf\d+)")
SOFT = re.compile(rb"guest-soft-render pid=(\d+) comm=(.+?) llvmpipe=(\d+)")
OOM = re.compile(rb"Out of memory: Killed process (\d+) \(([^)]*)\)(?:.*?anon-rss:(\d+)kB)?")
SWAP = re.compile(rb"SwapTotal=(\d+)k SwapFree=(\d+)k")
HELD = re.compile(rb"retire proof still waiting kind=(\d+) res=(\d+) waited_ms=(\d+)")
CTRLQ = re.compile(rb"gpu ctrlq outstanding=(\d+) \(avail=\d+ last_avail=\d+ used=(\d+)\)")
WORKER = re.compile(rb"vtest worker stalled fd=\d+ ctx=(\d+) cmd=(\d+) phase=\d+ phase_started_ms=(\d+) age_ms=(\d+)")
ERRWIN = re.compile(rb"gpu err window ms=\d+ cmd=0x([0-9a-f]+) count=(\d+)")
POLL = re.compile(rb"guest-gpu: poll=\d+ .*? ctx_lost_live=(\d+) .*? fences_submitted=(\d+) .*? frames=(\d+) ")
STEP = re.compile(r"Loader step (\d+) returned status (-?\d+)")
STATUS = re.compile(r"\(status (-?\d+)\)")


def bucket(value, steps):
    """The largest step reached, so that an event is written again only when it gets much worse."""
    return max((s for s in steps if value >= s), default=0)


class Session:
    def __init__(self, out, clock, build="?"):
        self.out, self.clock, self.build = out, clock, build
        self.started = clock()
        self.first = self.last = 0
        self.marked = False           # saw the compositor's start line
        self.counts, self.seen, self.worst = {}, {}, {}
        self.held = 0
        self.ctrlq = None             # (used, uptime it was first seen)
        self.drained = 0              # times the queue was seen empty
        self.frames = None            # (frames, uptime it was first seen)
        self.path = None
        self.dirty = False

    def event(self, kind, key, detail, up, count=1):
        self.counts[kind] = self.counts.get(kind, 0) + count
        self.dirty = True
        if (kind, key) in self.seen:
            return
        line = f"{self.clock()} {self.build} up={up}ms {kind}: {detail}"
        self.seen[kind, key] = line
        with open(os.path.join(self.out, "events.log"), "a") as f:
            f.write(line + "\n")

    def peak(self, name, value):
        if value > self.worst.get(name, 0):
            self.worst[name] = value
            self.dirty = True

    def summary(self):
        if not self.dirty:
            return
        if self.path is None:
            os.makedirs(os.path.join(self.out, "sessions"), exist_ok=True)
            self.path = os.path.join(self.out, "sessions",
                                     f"{self.started.replace(':', '') or 'replay'}-{self.build.split('/')[0]}-{self.first}.txt")
        with open(self.path, "w") as f:
            f.write(f"build {self.build}, first seen {self.started}, uptime {self.first}..{self.last} ms\n")
            f.write("result: " + ("FAULTS: " + ", ".join(f"{k} x{n}" for k, n in sorted(self.counts.items()))
                                  if self.counts else "no fault seen") + "\n")
            for name, value in sorted(self.worst.items()):
                f.write(f"worst {name}: {value}\n")
            f.writelines(line + "\n" for line in self.seen.values())
        self.dirty = False


class Console:
    """Parses logs-9530.log lines, in order, into sessions."""

    def __init__(self, out, clock):
        self.out, self.clock = out, clock
        self.session = Session(out, clock)
        self.rules = [
            (b"ps5wl identity: launcher=", self.identity),
            (b"gpud stall-sample enabled", self.start),
            (b"guest-soft-render pid=", self.soft),
            (b"Out of memory: Killed process", self.oom),
            (b"SwapFree=", self.swap),
            (b"retire proof still waiting", self.retire),
            (b"gpu ctrlq outstanding=", self.queue),
            (b"vtest worker stalled", self.worker),
            (b"gpu err window", self.errors),
            (b"SET_SCANOUT rejected", self.scanout),
            (b"Illegal resource", self.illegal),
            (b"guest-gpu: poll=", self.poll),
            (b"DEVICE_LOST", self.lost),
        ]
        self.rules += [(key, self.refused) for key in REFUSED_TEXT]
        self.rules += [(key, self.unclean) for key in UNCLEAN]

    def new_session(self, build="?"):
        self.session.dirty |= bool(self.session.first)
        self.session.summary()
        self.session = Session(self.out, self.clock, build)

    def feed(self, data):
        """data holds whole lines only. Literal searches keep the common, uninteresting line free."""
        hits = []
        for key, rule in self.rules:
            at = data.find(key)
            while at >= 0:
                start = data.rfind(b"\n", 0, at) + 1
                end = data.find(b"\n", at)
                end = len(data) if end < 0 else end
                hits.append((start, at, end, rule))
                at = data.find(key, end)
        for start, at, end, rule in sorted(hits, key=lambda h: h[:2]):
            line = data[start:min(end, start + 4096)]
            m = UPTIME.match(line)
            up = int(m[1]) if m else self.session.last
            if m:
                if up + 60_000 < self.session.last:       # the clock restarted: the console was restarted
                    self.new_session()
                if not self.session.first:
                    self.session.first, self.session.dirty = up, True
                self.session.last = max(self.session.last, up)
            rule(line, up)

    def identity(self, line, up):
        if not (m := IDENTITY.search(line)):
            return
        build = f"{m[1].decode()}/fe-{m[2].decode()}/k-{m[3].decode()}"
        if self.session.build not in ("?", build):
            self.new_session(build)
        self.session.build = build

    def start(self, line, up):
        if self.session.marked:
            self.new_session(self.session.build)
            self.session.first = self.session.last = up
        self.session.marked = True

    def soft(self, line, up):
        if (m := SOFT.search(line)) and int(m[3]):
            comm = m[2].decode(errors="replace")
            self.session.event("llvmpipe", m[1], f"{comm} pid {int(m[1])} draws on the CPU ({int(m[3])} llvmpipe threads)", up)

    def oom(self, line, up):
        if m := OOM.search(line):
            if ("oom", m[1]) not in self.session.seen:
                rss = f", {int(m[3]) >> 10} MiB resident" if m[3] else ""
                self.session.event("oom", m[1], f"killed {m[2].decode(errors='replace')} pid {int(m[1])}{rss}", up)

    def swap(self, line, up):
        if not (m := SWAP.search(line)) or not (total := int(m[1])):
            return
        free = int(m[2])
        self.session.peak("swap used MiB", (total - free) >> 10)
        if free * 10 < total:
            self.session.event("swap-full", free * 100 < total,
                               f"{free >> 10} of {total >> 10} MiB swap free", up)

    def retire(self, line, up):
        if not (m := HELD.search(line)):
            return
        waited = int(m[3])
        self.session.peak("free held ms", waited)
        if waited >= HELD_MS:
            step = bucket(waited, (HELD_MS, 120_000, 600_000, 3_600_000))
            self.session.event("free-held", step, f"res {int(m[2])} kind {int(m[1])} still held after {waited // 1000} s", up)

    def queue(self, line, up):
        if not (m := CTRLQ.search(line)):
            return
        outstanding, used = int(m[1]), int(m[2])
        s = self.session
        if not outstanding:
            s.ctrlq = None
            s.drained += 1
        elif not s.ctrlq or s.ctrlq[0] != used:
            s.ctrlq = (used, up)
        elif up - s.ctrlq[1] >= HELD_MS:
            # A jammed queue may still move by one now and then: one line until it has been empty again.
            s.event("queue-stuck", s.drained, f"GPU queue at used={used} for {(up - s.ctrlq[1]) // 1000} s, {outstanding} outstanding", up)

    def worker(self, line, up):
        m = WORKER.search(line)
        # cmd 294 is the server's fence wait, which sleeps for as long as nothing is drawn.
        if m and int(m[2]) != 294 and int(m[4]) >= HELD_MS:
            self.session.event("queue-stuck", (b"worker", m[3]),
                               f"GPU server worker on ctx {int(m[1])} cmd {int(m[2])} for {int(m[4]) // 1000} s", up)

    def errors(self, line, up):
        # Lines can run into each other, so one line may hold the report without owning its start.
        for m in ERRWIN.finditer(line):
            cmd, count = int(m[1], 16), int(m[2])
            what = CREATE_CMDS.get(cmd)
            kind = "create-refused" if what else "gpu-errors"
            self.session.event(kind, cmd, f"cmd 0x{cmd:x}{f' ({what} create)' if what else ''} failed {count} times in one window", up, count)

    def refused(self, line, up):
        for text in REFUSED_TEXT:
            if text in line:
                self.session.event("create-refused", text, f"'{text.decode()}'", up)
                return

    def scanout(self, line, up):
        self.session.event("picture-stopped", "scanout", "screen buffer rejected (SET_SCANOUT)", up)

    def illegal(self, line, up):
        self.session.event("illegal-resource", 0, line[line.find(b"Illegal resource"):][:80].decode(errors="replace"), up)

    def poll(self, line, up):
        if not (m := POLL.search(line)):
            return
        live, fences, frames = int(m[1]), int(m[2]), int(m[3])
        s = self.session
        if live:
            s.event("gpu-lost", "live", f"{live} running programs lost their GPU context", up)
        if not s.frames or s.frames[0] != frames:
            s.frames = (frames, up)
        elif frames and up - s.frames[1] >= NO_FRAME_MS:
            s.peak("ms without a frame", up - s.frames[1])
            s.event("picture-stopped", s.frames[1], f"no new frame since {s.frames[1]} ms ({frames} frames, {fences} fences)", up)

    def lost(self, line, up):
        self.session.event("gpu-lost", "device", "a program got VK_ERROR_DEVICE_LOST", up)

    def unclean(self, line, up):
        self.session.event("unclean-disk", 0, "the guest disk or its journal was not shut down cleanly", up)


class Manager:
    """Failed launches, from the manager's own lines in its JSON log."""

    def __init__(self, console):
        self.console = console
        self.seen = 0            # ms of the newest line taken: a reconnect sends old lines again
        self.at_seen = set()     # the lines taken in that millisecond

    def feed(self, data):
        at = data.find(b'"source":"manager","level":"error"')
        while at >= 0:
            start = data.rfind(b"\n", 0, at) + 1
            end = data.find(b"\n", at)
            end = len(data) if end < 0 else end
            self.line(data[start:end])
            at = data.find(b'"source":"manager","level":"error"', end)

    def line(self, raw):
        try:
            row = json.loads(raw)
            ms, text = int(row["ms"]), str(row["text"])
        except (ValueError, KeyError, TypeError):
            return
        if ms < self.seen or (ms == self.seen and text in self.at_seen):
            return
        if ms > self.seen:
            self.at_seen.clear()
        self.seen = ms
        self.at_seen.add(text)
        if m := STEP.search(text):
            detail, key = f"loader step {m[1]} returned status {m[2]}", m[2]
        elif m := STATUS.search(text):
            detail, key = text[:160], m[1]
        elif text.startswith(("Linux failed to start", "Compositor launch failed", "Compositor did not write")):
            detail, key = text[:160], text[:20]
        else:
            return
        when = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ms / 1000))
        self.console.session.event("launch-failed", key, f"at {when}: {detail}", self.console.session.last)


class Silence:
    """A log that stops while the console still sends its status datagrams."""

    def __init__(self, console):
        self.console = console
        self.log_bytes = self.datagrams = None
        self.log_at = 0          # when the log last grew
        self.arriving = 0        # since when the datagrams arrive without a pause
        self.arrived = 0         # when they last did

    def feed(self, data):
        for raw in data.splitlines():
            try:
                row = json.loads(raw)
                at = float(row["utc"])
            except (ValueError, KeyError, TypeError):
                continue
            if row.get("port") == 9530:
                size = row.get("data_bytes")
                if size is not None and size != self.log_bytes:
                    self.log_bytes, self.log_at = size, at
                continue
            count = row.get("datagrams")
            if count is None:
                continue
            grew = self.datagrams is not None and count > self.datagrams
            self.datagrams = count
            if not grew:
                continue
            if at - self.arrived > DATAGRAM_GAP_S:
                self.arriving = at
            self.arrived = at
            if self.log_bytes is not None and at - max(self.log_at, self.arriving) >= SILENT_S:
                when = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(self.log_at))
                self.console.session.event("log-silent", self.log_bytes,
                                           f"no log since {when} while status datagrams still arrive",
                                           self.console.session.last)


def data_start(path):
    """First byte still in the file; rotation punches older data out into the .xz parts."""
    fd = os.open(path, os.O_RDONLY)
    try:
        return os.lseek(fd, 0, os.SEEK_DATA)
    except OSError:
        return os.fstat(fd).st_size
    finally:
        os.close(fd)


def chunks(path, start, end):
    """(data, offset after it) for [start, end), ending each piece on a line boundary; a partial last line is left."""
    carry = b""
    at = start
    part, opened = None, None    # the part being read stays open: seeking in it again would unpack it from the start
    while at < end:
        if at < data_start(path):
            index, skip = divmod(at, PART)
            if opened != index:
                part, opened = lzma.open(f"{path}.part{index:05d}.xz"), index
            part.seek(skip)
            data = part.read(min(CHUNK, PART - skip, end - at))
        else:
            with open(path, "rb") as f:
                f.seek(at)
                data = f.read(min(CHUNK, end - at))
        if not data:
            break
        if data[0] == 0 and at < data_start(path):
            continue             # rotated between the two looks: take it from the part
        at += len(data)
        data = carry + data
        cut = data.rfind(b"\n") + 1
        if not cut and len(data) < CHUNK:
            carry = data
            continue
        cut = cut or len(data)
        carry = data[cut:]
        yield data[:cut], at - len(carry)


def now():
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def replay_status(run, silence, first=0, last=float("inf")):
    def rows(name):
        with open(os.path.join(run, name), "rb") as f:
            for raw in f:
                try:
                    at = json.loads(raw)["utc"]
                except (ValueError, KeyError, TypeError):
                    continue
                if first <= at <= last:
                    yield at, raw

    for _, raw in heapq.merge(rows(LOG_STATUS), rows(GASP_STATUS)):
        silence.feed(raw)


def replay(run, out, log, start=None, end=None):
    console = Console(out, lambda: "-")
    if log == "status":
        replay_status(run, Silence(console), *(float(t) for t in (start, end) if t is not None))
    else:
        path = os.path.join(run, log)
        feed = Manager(console).feed if log == MANAGER else console.feed
        for data, _ in chunks(path, int(start), os.path.getsize(path) if end is None else int(end)):
            feed(data)
    console.session.summary()


def follow(run, out):
    state_path = os.path.join(out, "state.json")
    console = Console(out, now)
    manager = Manager(console)
    silence = Silence(console)
    feeds = {CONSOLE: console.feed, MANAGER: manager.feed, LOG_STATUS: silence.feed, GASP_STATUS: silence.feed}
    try:
        with open(state_path) as f:
            state = json.load(f)
    except FileNotFoundError:
        state = {name: os.path.getsize(os.path.join(run, name)) for name in feeds}
        state["build"], state["manager_ms"] = "?", int(time.time() * 1000)
        # The session already running: find its build in the newest data.
        path = os.path.join(run, CONSOLE)
        for data, _ in chunks(path, max(data_start(path), state[CONSOLE] - (64 << 20)), state[CONSOLE]):
            for m in IDENTITY.finditer(data):
                state["build"] = f"{m[1].decode()}/fe-{m[2].decode()}/k-{m[3].decode()}"
    console.session.build, manager.seen = state["build"], state["manager_ms"]
    for name in feeds:           # a log that was not yet followed: from its end
        if name not in state:
            state[name] = os.path.getsize(os.path.join(run, name))
    while True:
        behind = False
        for name, feed in feeds.items():
            path = os.path.join(run, name)
            size = os.path.getsize(path)
            if size < state[name]:       # a new collector run started the file over
                state[name] = 0
            end = min(size, state[name] + 16 * CHUNK)
            for data, at in chunks(path, state[name], end):
                feed(data)
                state[name] = at
            behind |= end < size
        console.session.summary()
        state["build"], state["manager_ms"] = console.session.build, manager.seen
        with open(state_path + ".new", "w") as f:
            json.dump(state, f)
        os.replace(state_path + ".new", state_path)
        if not behind:
            time.sleep(2)


if __name__ == "__main__":
    mode, args = sys.argv[1], sys.argv[2:]
    os.makedirs(args[1], exist_ok=True)
    if mode == "follow":
        follow(*args)
    elif mode == "replay":
        replay(*args)
    else:
        sys.exit(__doc__)
