#!/usr/bin/env python3
"""Run the FreeBSD-native equivalents of the external-user microbenchmarks."""

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

CASES = (
    "getppid", "pipe_read_write", "futex_thread_pingpong",
    "futex_process_pingpong", "anon_first_touch", "file_first_touch",
    "mmap_munmap_4k", "mmap_munmap_1m", "fork_exit_wait",
    "fork_exec_static", "fork_exec_dynamic", "thread_create_join",
    "clock_gettime", "poll_ready", "unix_socket_roundtrip",
    "ext4_open_close_stat", "sequential_read_100mb",
    "sequential_write_100mb", "compute_loop",
)


def percentile(values, value):
    ordered = sorted(values)
    rank = max(1, (len(ordered) * value + 99) // 100)
    return ordered[rank - 1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--static-binary", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    report = {"schema": 1, "kind": "freebsd_native_perf_suite",
              "iterations": 100, "results": {}}
    failed = False
    for case in CASES:
        binary = args.static_binary if case == "fork_exec_static" else args.binary
        result = subprocess.run([str(binary.resolve()), case, "warm"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            timeout=9000, check=False)
        samples = []
        for line in result.stdout.splitlines():
            try:
                record = json.loads(line)
            except json.JSONDecodeError:
                continue
            if record.get("event") == "perf_sample" and record.get("case") == case:
                samples.append(record)
        values = [sample["ns_per_operation"] for sample in samples]
        valid = result.returncode == 0 and len(values) == 100
        failed |= not valid
        report["results"][case] = {
            "status": result.returncode, "passed": valid,
            "samples": len(values),
            "mean_ns": statistics.fmean(values) if values else None,
            "p50_ns": statistics.median(values) if values else None,
            "p99_ns": percentile(values, 99) if values else None,
        }
        print(json.dumps({"case": case, **report["results"][case]},
                         sort_keys=True), flush=True)
        args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    report["passed"] = not failed
    args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
