#!/usr/bin/env python3
"""Summarise `transport_event_latency` ledger records from a payload log.

Every ledger stamp is a real clock_gettime call, so each interval between two
consecutive stamps includes one stamp's own cost (about 1 us on the PS5; the
supervisor now reports it as `clock_stamp_cost_ns`).  This tool subtracts one
stamp cost from every inter-stamp interval so medians reflect the transport,
not the instrumentation.  Intervals that span several stamps (for example
publish_to_worker_unpark) are corrected by the number of ledger phases they
cover.

usage: analyze-transport-latency.py LOG [--stamp-cost-ns N] [--all]
"""
import argparse
import re
import sys

# Ordered ledger phases; the composite intervals below span the listed phases.
COARSE = [
    "publish_to_claim", "claim_to_driver_wake", "driver_wake_to_lkl_acquired",
    "lkl_acquired_to_syscall_enter", "syscall_body",
    "syscall_exit_to_completion", "completion_to_reply_publish",
    "reply_publish_to_resume_wake", "resume_wake_to_worker_unpark",
]
# syscall_exit_to_completion is a composite of the fine-grained phases that
# end in owner_claim_to_completion; it covers this many stamps.
STAMPS_IN = {"syscall_exit_to_completion": 9, "publish_to_worker_unpark": 14}
FIELD = re.compile(r'"([a-z_0-9]+)":(\[[^\]]*\]|-?\d+)')


def records(path):
    text = open(path, "r", errors="replace").read()
    for match in re.finditer(r'"event":"transport_event_latency"', text):
        # Records can be interleaved with other output; read to the next
        # record start or a bounded window and keep only scalar fields.
        end = text.find('"event":"transport_event_latency"',
                        match.end())
        chunk = text[match.start(): end if end != -1 else match.start() + 12000]
        fields = {}
        for key, value in FIELD.findall(chunk):
            if value.startswith("["):
                continue
            fields.setdefault(key, int(value))
        yield fields


def corrected(fields, name, stat, cost):
    raw = fields.get(f"{name}_{stat}_ns")
    if raw is None:
        return None
    stamps = STAMPS_IN.get(name, 1)
    return max(raw - stamps * cost, 0)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    parser.add_argument("--stamp-cost-ns", type=int, default=0,
                        help="override clock_stamp_cost_ns (default: record "
                        "value, else 1042)")
    parser.add_argument("--all", action="store_true",
                        help="print every record, not only the last")
    args = parser.parse_args()
    recs = list(records(args.log))
    if not recs:
        sys.exit("no transport_event_latency records")
    for index, fields in enumerate(recs):
        if not args.all and index != len(recs) - 1:
            continue
        cost = args.stamp_cost_ns or fields.get("clock_stamp_cost_ns", 1042)
        print(f"record {index + 1}/{len(recs)} syscall={fields.get('syscall_number')}"
              f" count={fields.get('count')} stamp_cost_ns={cost}")
        print(f"{'phase':36} {'mean_ns':>10} {'p50_ns':>10} {'p99_ns':>10}"
              f" {'p50_raw':>10}")
        total = 0
        for name in COARSE:
            row = [corrected(fields, name, stat, cost)
                   for stat in ("mean", "p50", "p99")]
            if row[1] is None:
                continue
            total += row[1]
            raw = fields.get(f"{name}_p50_ns", 0)
            print(f"{name:36} {row[0] or 0:>10} {row[1]:>10} {row[2] or 0:>10}"
                  f" {raw:>10}")
        whole = corrected(fields, "publish_to_worker_unpark", "p50", cost)
        print(f"{'sum of corrected p50 phases':36} {'':>10} {total:>10}")
        if whole is not None:
            print(f"{'publish_to_worker_unpark p50 (corrected)':36} {'':>10}"
                  f" {whole:>10}")


if __name__ == "__main__":
    main()
