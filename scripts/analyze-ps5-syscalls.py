#!/usr/bin/env python3
"""Join guest syscall sweep/lmbench output with supervisor transport phases."""

import argparse
import json
from pathlib import Path
import re

SWEEP_RE = re.compile(
    r"sweep nr=(?P<nr>\d+) name=(?P<name>\S+) iters=(?P<iters>\d+) "
    r"ns_per_op=(?P<ns>\d+) min_ns=(?P<minimum>\d+) ret=(?P<ret>\d+)"
)
LMBENCH_RE = re.compile(r"lmbench (?P<tool>(?:lat|bw)_[A-Za-z0-9_]+) (?P<result>.+)")
METRICS = ("runner_owner", "owner_wait", "cpu_wait", "lkl_execution", "finish_reply")


def json_object(line):
    start = line.find("{")
    while start >= 0:
        try:
            value, _ = json.JSONDecoder().raw_decode(line[start:])
            return value
        except json.JSONDecodeError:
            start = line.find("{", start + 1)
    return None


def parse(path):
    sweeps = {}
    phases = {}
    lmbench = []
    point_priority = {"periodic": 1, "runtime_stop": 2}
    for sequence, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines()):
        match = SWEEP_RE.search(line)
        if match:
            row = {key: int(value) if key != "name" else value
                   for key, value in match.groupdict().items()}
            sweeps[row["nr"]] = row
        match = LMBENCH_RE.search(line)
        if match and not match.group("result").startswith(("begin ", "total ")):
            lmbench.append((match.group("tool"), match.group("result")))

        value = json_object(line)
        if not isinstance(value, dict) or value.get("event") != "transport_phase_row":
            continue
        if (value.get("kind") != "syscall"
                or not str(value.get("comm", "")).startswith("ps5-syscall-sw")):
            continue
        if not all(key + "_sum_ns" in value for key in METRICS):
            continue
        count = value.get("count")
        number = value.get("syscall_number")
        if not isinstance(count, int) or count <= 0 or not isinstance(number, int):
            continue
        candidate = (point_priority.get(value.get("point"), 0), sequence, value)
        if number not in phases or candidate[:2] > phases[number][:2]:
            phases[number] = candidate
    return sweeps, {number: item[2] for number, item in phases.items()}, lmbench


def number(value):
    return "-" if value is None else f"{value:.0f}"


def print_table(sweeps, phases):
    headings = ("nr", "name", "guest_ns", "min_ns", "iters", "errno", *METRICS, "supervisor_total")
    rows = []
    for sweep in sorted(sweeps.values(), key=lambda item: item["ns"], reverse=True):
        phase = phases.get(sweep["nr"])
        per_call = {}
        if phase:
            count = phase["count"]
            per_call = {metric: phase[metric + "_sum_ns"] / count for metric in METRICS}
        total = sum(per_call.values()) if per_call else None
        rows.append((
            str(sweep["nr"]), sweep["name"], str(sweep["ns"]),
            str(sweep["minimum"]), str(sweep["iters"]), str(sweep["ret"]),
            *(number(per_call.get(metric)) for metric in METRICS), number(total),
        ))
    widths = [len(heading) for heading in headings]
    for row in rows:
        widths = [max(width, len(cell)) for width, cell in zip(widths, row)]
    print("SYSCALL SWEEP (nanoseconds per call)")
    print("  ".join(heading.ljust(width) for heading, width in zip(headings, widths)))
    print("  ".join("-" * width for width in widths))
    for row in rows:
        print("  ".join(cell.ljust(width) for cell, width in zip(row, widths)))


def print_lmbench(rows):
    print("\nLMBENCH RESULTS")
    if not rows:
        print("(none)")
        return
    width = max(len("tool"), *(len(tool) for tool, _ in rows))
    print(f"{'tool'.ljust(width)}  result")
    print(f"{'-' * width}  ------")
    for tool, result in rows:
        print(f"{tool.ljust(width)}  {result}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("payload_log", type=Path)
    args = parser.parse_args()
    sweeps, phases, lmbench = parse(args.payload_log)
    print_table(sweeps, phases)
    print_lmbench(lmbench)


if __name__ == "__main__":
    main()
