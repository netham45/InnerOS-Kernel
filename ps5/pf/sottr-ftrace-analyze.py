#!/usr/bin/env python3
"""Analyze capture.sh's filtered sched trace; no perf tooling required.

Usage: python3 sottr-ftrace-analyze.py CAPTURE_DIR [--start MONOTONIC_S]
       [--end MONOTONIC_S] [--frames BENCHMARK_FRAME_COUNT]

Only pass --frames when --start/--end crop to the exact benchmark window.
LKL external endpoints can wake without paired guest sched_switch events;
for SOTTR/vkd3d this reports raw events only, never fabricated off-CPU ms.
"""
import argparse
import collections
import os
import re

p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument("capture")
p.add_argument("--start", type=float, help="trace-clock monotonic benchmark start")
p.add_argument("--end", type=float, help="trace-clock monotonic benchmark end")
p.add_argument("--frames", type=int, help="scored frames wholly inside --start/--end")
p.add_argument("--threads", help="1-Hz guest threads-cpu.tsv (default capture/ or parent/threads-cpu.tsv)")
a = p.parse_args()
if a.frames is not None and (a.start is None or a.end is None):
    p.error("--frames requires exact benchmark --start and --end")
tids = {}
with open(os.path.join(a.capture, "tids.tsv")) as f:
    for line in f:
        tid, name = line.strip().split("\t", 1)
        tids[int(tid)] = name

header = re.compile(r"^\s*.+?-(?P<caller>\d+)\s+\[\d+\].*?\s(?P<time>\d+\.\d+):\s+(?P<event>[\w]+):\s*(?P<fields>.*)$")
pid_re = re.compile(r"(?:^|\s)(\w+)=([^\s]+)")
stack_re = re.compile(r"^\s*(?:=>|<stack trace>|<stack>|\|)\s*(.*)$")
dynamic_path = os.path.join(a.capture, "dynamic-filter.txt")
if os.path.isfile(dynamic_path):
    # Thread IDs appear after early attachment. Discover them from event
    # payloads rather than equating the process leader with the render TID.
    tracked_comm = {"SOTTR.exe", "vkd3d_queue"}
    with open(os.path.join(a.capture, "trace.txt"), errors="replace") as trace:
        for line in trace:
            match = header.match(line)
            if match is None:
                continue
            fields = dict(pid_re.findall(match["fields"]))
            if match["event"] == "sched_switch":
                for side in ("prev", "next"):
                    comm = fields.get(side + "_comm")
                    if comm in tracked_comm and fields.get(side + "_pid", "").isdigit():
                        tids[int(fields[side + "_pid"])] = comm
            elif match["event"].startswith("sched_wakeup"):
                comm = fields.get("comm")
                if comm in tracked_comm and fields.get("pid", "").isdigit():
                    tids[int(fields["pid"])] = comm
    print("Early-attach trace: discovered", len(tids), "game/queue TIDs by COMM; identify render TID from per-thread CPU deltas, not the process leader.")

class Span:
    __slots__ = ("start", "state", "reason", "stack", "wake", "waker")
    def __init__(self, start, state, reason):
        self.start = start
        self.state = state
        self.reason = reason
        self.stack = []
        self.wake = None
        self.waker = None

pending = {}
active_syscall = {}
last_stack = None
sum_block = collections.Counter()
sum_run = collections.Counter()
reason_time = collections.Counter()
waker_time = collections.Counter()
observed_wakers = collections.Counter()
reason_count = collections.Counter()
counts = collections.Counter()
longest = collections.defaultdict(list)
first = last = None

def cropped_interval(left, right):
    if a.start is not None: left = max(left, a.start)
    if a.end is not None: right = min(right, a.end)
    return max(0.0, right - left)

def finish(tid, span, t):
    if span is None or t < span.start:
        counts[(tid, "missing_switch_out")] += 1
        return
    reason = span.reason
    if span.stack:
        # Keep the observed kernel stack verbatim, rather than guess the user's call site.
        reason += " / stack:" + ";".join(span.stack[:4])
    blocked = 0.0
    if span.state.startswith("R"):
        run = cropped_interval(span.start, t)
        reason = "preempted/runnable"
    elif span.wake is not None:
        blocked = cropped_interval(span.start, span.wake)
        run = cropped_interval(span.wake, t)
    else:
        blocked = cropped_interval(span.start, t)
        run = 0.0
        reason += " / NO_WAKE_EVENT"
        counts[(tid, "missing_wakeup")] += 1
    sum_block[tid] += blocked
    sum_run[tid] += run
    reason_time[(tid, reason)] += blocked
    waker_time[(tid, str(span.waker) if span.waker is not None else "unknown")] += blocked
    reason_count[(tid, reason)] += 1
    counts[(tid, "spans")] += 1
    if blocked:
        longest[tid].append((blocked, span.start, reason, span.waker))

with open(os.path.join(a.capture, "trace.txt"), errors="replace") as trace:
    for line in trace:
        match = header.match(line)
        if not match:
            if last_stack is not None:
                st = stack_re.match(line)
                if st and st.group(1):
                    last_stack.stack.append(st.group(1))
                elif line.strip() and not line.startswith("#"):
                    last_stack = None
            continue
        event = match["event"]
        t = float(match["time"])
        first = t if first is None else first
        last = t
        fields = dict(pid_re.findall(match["fields"]))
        caller = int(match["caller"])
        last_stack = None
        if event.startswith("sys_enter_") and caller in tids:
            syscall = event[10:]
            if syscall.startswith("futex") and "op" in fields:
                try:
                    syscall += "/op" + str(int(fields["op"], 0) & 127)
                except ValueError:
                    pass
            active_syscall[caller] = syscall
        elif event.startswith("sys_exit_") and caller in tids:
            active_syscall.pop(caller, None)
        elif event == "sched_switch":
            prev = int(fields.get("prev_pid", -1)); next_tid = int(fields.get("next_pid", -1))
            if next_tid in tids:
                finish(next_tid, pending.pop(next_tid, None), t)
            if prev in tids:
                state = fields.get("prev_state", "unknown")
                reason = state + " / " + active_syscall.get(prev, "syscall_or_userspace_unknown")
                pending[prev] = Span(t, state, reason)
                last_stack = pending[prev]
        elif event.startswith("sched_wakeup"):
            target = int(fields.get("pid", -1))
            if target in tids:
                counts[(target, "observed_wake_events")] += 1
                observed_wakers[(target, caller)] += 1
            if target in pending:
                span = pending[target]
                if span.wake is None:
                    span.wake = t
                    span.waker = caller
                    counts[(target, "wake_events")] += 1
# Discard the boundary-censored trailing open span instead of inventing its end.
for tid in pending:
    counts[(tid, "trailing_span_censored")] += 1
print("Trace window", first, last, "duration", round((last or 0) - (first or 0), 6), "sec")
if a.start is not None or a.end is not None:
    print("Cropped benchmark bounds", a.start, a.end, "frames", a.frames)
print("Clock/identity anchors:")
for filename in ("start.utc", "trace-start.utc", "trace-end.utc", "trace-start.uptime", "trace-end.uptime", "identity.txt", "unsupported.txt", "trace-cpu0-stats.txt"):
    path = os.path.join(a.capture, filename)
    if os.path.isfile(path):
        with open(path, errors="replace") as f:
            print(" ", filename, f.read().strip()[:350])

# Rank CPU-charged guest threads using the *scored* interval, not the menu or
# earliest trace tick. Endpoint comm in the Core is inherited from the process;
# this independent Linux /proc census is also the Lo-worker identity join.
thread_path = a.threads
if thread_path is None:
    for candidate in (os.path.join(a.capture, "threads-cpu.tsv"),
                      os.path.join(os.path.dirname(a.capture), "threads-cpu.tsv")):
        if os.path.isfile(candidate):
            thread_path = candidate
            break
if thread_path and os.path.isfile(thread_path):
    cpu_rows = collections.defaultdict(list)
    with open(thread_path, errors="replace") as f:
        for line in f:
            fields = line.rstrip("\n").split("\t")
            if len(fields) < 5:
                continue
            try:
                ns = int(fields[0])
                tid = int(fields[1])
                ticks = int(fields[3]) + int(fields[4])
            except ValueError:
                continue
            if (a.start is not None and ns < a.start * 1e9) or (a.end is not None and ns > a.end * 1e9):
                continue
            cpu_rows[tid].append((ns, ticks, fields[2]))
    ranked = []
    for tid, rows in cpu_rows.items():
        if len(rows) < 2 or rows[-1][0] <= rows[0][0]:
            continue
        ranked.append((rows[-1][1] - rows[0][1], tid, rows[-1][2],
                       (rows[-1][0] - rows[0][0]) / 1e9))
    print("Guest on-CPU tick deltas within scored bounds (rank, not function/critical-path attribution):")
    for ticks, tid, comm, seconds in sorted(ranked, reverse=True)[:30]:
        print(" ", tid, comm, ticks, "CPU ticks over", round(seconds, 3), "sampled seconds")
    game_named = [(ticks, tid) for ticks, tid, comm, _ in ranked if comm == "SOTTR.exe"]
    if game_named:
        print("[INFERENCE] Hottest game-named render TID candidate:", max(game_named)[1],
              "; confirm from sample context before claiming it is the render thread")
wchan_samples = collections.defaultdict(collections.Counter)
wchan_path = os.path.join(a.capture, "wchan.tsv")
if os.path.isfile(wchan_path):
    with open(wchan_path, errors="replace") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t", 3)
            if len(parts) < 3:
                continue
            try:
                tid = int(parts[1])
            except ValueError:
                continue
            if tid in tids:
                wchan_samples[tid][parts[2]] += 1
    print("wchan.tsv: 20Hz samples are independently sampled wait sites, NOT per-episode durations or causally joined to the ftrace clock.")
for tid, name in tids.items():
    if name in ("SOTTR.exe", "vkd3d_queue"):
        print("\nTID", tid, name, "observed_sched_wakeups", counts[(tid, "observed_wake_events")],
              "(entire captured trace, NOT benchmark-window off-CPU time)")
        print(" WARNING: LKL external native endpoints can block/wake without paired Linux sched_switch;",
              "blocked/runnable milliseconds and per-frame wait causes are unavailable from this trace.")
        if tid in wchan_samples:
            print(" independently sampled wait channels (counts only):", wchan_samples[tid].most_common(20))
        print(" observed wake-event sources (counts only, not causal duration):")
        for (thread, waker), count in observed_wakers.most_common():
            if thread == tid:
                print(" ", count, "waker_tid", waker)
        continue
    print("\nTID", tid, name, "spans", counts[(tid, "spans")], "wake_events", counts[(tid, "wake_events")], "missing_switch_out", counts[(tid, "missing_switch_out")], "missing_wakeup", counts[(tid, "missing_wakeup")], "trailing_span_censored", counts[(tid, "trailing_span_censored")])
    print(" blocked_ms", round(sum_block[tid] * 1000, 3), "runnable_delay_ms", round(sum_run[tid] * 1000, 3))
    if tid in wchan_samples:
        print(" wait-channel sample counts (no duration claim):", wchan_samples[tid].most_common(20))
    if a.frames:
        print(" blocked_ms_per_frame", round(sum_block[tid] * 1000 / a.frames, 4), "runnable_ms_per_frame", round(sum_run[tid] * 1000 / a.frames, 4))
    print(" blocked reason totals (ms; events):")
    for (thread, reason), duration in reason_time.most_common():
        if thread == tid:
            print(" ", round(duration * 1000, 3), reason_count[(tid, reason)], reason)
    print(" waker credited blocked ms (waker is NOT proved causal for full sleep):")
    for (thread, waker), duration in waker_time.most_common():
        if thread == tid: print(" ", round(duration * 1000, 3), "waker_tid", waker)
    print(" ten longest blocked episodes (ms, trace second, reason, waker):")
    for duration, start, reason, waker in sorted(longest[tid], reverse=True)[:10]:
        print(" ", round(duration * 1000, 3), round(start, 6), reason, waker)
print("\nCAUTION: switch-out kernel stacks do not identify the blocked userspace call unless syscall trace is active; missing wakeups or trace buffer overruns invalidate the affected reason/waker counts.")
