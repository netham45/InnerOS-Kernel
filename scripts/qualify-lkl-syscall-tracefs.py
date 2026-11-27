#!/usr/bin/env python3
"""Validate raw syscall enter/exit events captured by LKL tracefs."""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

EVENT = re.compile(
    r"^\s*(?P<comm>.+)-(?P<pid>\d+)\s+\[[^]]+\].*?"
    r"raw_syscalls:sys_(?P<direction>enter|exit):\s+NR\s+(?P<nr>-?\d+)\b"
)
HEADER = re.compile(r"^# entries-in-buffer/entries-written:\s+(\d+)/(\d+)")


def canonical(value: object) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("trace", type=Path)
    parser.add_argument("--comm", required=True, help="exact trace comm (Linux truncates to 15 bytes)")
    parser.add_argument("--nr", required=True, type=int)
    parser.add_argument("--expected", required=True, type=int)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()

    counts: dict[int, dict[str, int]] = defaultdict(lambda: {"enter": 0, "exit": 0})
    malformed = 0
    entries_in_buffer = None
    entries_written = None
    for line in args.trace.read_text(encoding="utf-8", errors="replace").splitlines():
        if header := HEADER.search(line):
            entries_in_buffer = int(header.group(1))
            entries_written = int(header.group(2))
            continue
        if "raw_syscalls:sys_" not in line:
            continue
        match = EVENT.search(line)
        if match is None:
            malformed += 1
            continue
        if match.group("comm") != args.comm or int(match.group("nr")) != args.nr:
            continue
        counts[int(match.group("pid"))][match.group("direction")] += 1

    entered = sum(value["enter"] for value in counts.values())
    exited = sum(value["exit"] for value in counts.values())
    overwritten = (
        entries_written - entries_in_buffer
        if entries_in_buffer is not None and entries_written is not None
        else None
    )
    valid = (
        entered == args.expected
        and exited == args.expected
        and malformed == 0
        and overwritten == 0
    )
    result = {
        "schema": "lkl-kobs-tracefs-qualification/1",
        "valid": valid,
        "trace": str(args.trace.resolve()),
        "comm": args.comm,
        "syscall_nr": args.nr,
        "expected": args.expected,
        "entered": entered,
        "exited": exited,
        "pids": {str(pid): value for pid, value in sorted(counts.items())},
        "malformed_raw_syscall_lines": malformed,
        "entries_in_buffer": entries_in_buffer,
        "entries_written": entries_written,
        "overwritten": overwritten,
    }
    encoded = canonical(result) + "\n"
    if args.output:
        args.output.write_text(encoded, encoding="utf-8")
    sys.stdout.write(encoded)
    return 0 if valid else 1


if __name__ == "__main__":
    sys.exit(main())
