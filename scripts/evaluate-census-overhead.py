#!/usr/bin/env python3
"""Evaluate native mapped-view overhead from a PS5 collector log.

An invalid census is never included in the acceptance maximum. Legacy logs
lack worker membership and touch evidence: --guest-ram-bytes provides the
known mem= view, but missing metadata still invalidates those censuses.

runtime_stop marks the measurement window's end, not successful Ubuntu boot;
the console run must establish boot completion independently. A periodic
legacy census with a full dump at a new live worker-count peak is reported as
runner_highwater, but invalid historical snapshots remain invalid.
"""
import argparse
import json
import sys
from pathlib import Path


def incomplete_census(sequence, reason):
    return {"sequence": sequence, "reason": reason,
            "bytes": None, "overhead_bytes": None, "valid": False}


def evaluate(path, guest_ram_bytes=None):
    censuses = []
    records = []
    current_sequence = None
    previous_sequence = 0
    highest_worker_count = 0
    for line in Path(path).open(errors="replace"):
        begin = line.find('{"event":"')
        if begin < 0:
            continue
        try:
            record = json.loads(line[begin:])
        except json.JSONDecodeError:
            continue
        event = record.get("event")
        if not isinstance(event, str) or not (
                event.startswith("native_memory_") or
                event == "foreign_in_private" or
                ("sequence" in record and "record" in record)):
            continue
        sequence = record.get("sequence")
        if sequence is not None and (type(sequence) is not int or sequence < 1):
            censuses.append(incomplete_census(None, "bad_sequence"))
            continue
        if sequence is not None and sequence != current_sequence:
            if current_sequence is not None:
                censuses.append(incomplete_census(current_sequence,
                                                  "missing_total"))
                previous_sequence = current_sequence
                records = []
            for missing in range(previous_sequence + 1, sequence):
                censuses.append(incomplete_census(missing, "missing_census"))
            if sequence <= previous_sequence:
                censuses.append(incomplete_census(sequence, "out_of_order"))
            current_sequence = sequence
        if event == "native_memory_census_total":
            census = evaluate_records(records, record, guest_ram_bytes)
            workers = record.get("expected_workers", 0)
            if (record.get("reason") == "periodic" and
                    record.get("expected_entries", 0) > 0 and
                    workers > highest_worker_count):
                census["reason"] = "runner_highwater"
            highest_worker_count = max(highest_worker_count, workers)
            censuses.append(census)
            records = []
            if sequence is not None:
                previous_sequence = sequence
                current_sequence = None
        else:
            records.append(record)
    if current_sequence is not None:
        censuses.append(incomplete_census(current_sequence, "missing_total"))
    return censuses


def projection_consistent(detail, attribution):
    actual = attribution.get("guest_projection", 0)
    published = detail.get("projection_mapped_bytes", actual)
    touched = detail.get("projection_touched_bytes", 0)
    untouched = actual - touched
    if touched > actual or detail.get("projection_untouched_bytes",
                                     untouched) != untouched:
        return False
    causes = sum(detail.get("projection_untouched_" + cause + "_bytes", 0)
                 for cause in ("eager", "prefetch", "lkl_initiated", "ghost"))
    if "projection_in_flight_bytes" not in detail:
        return published == actual and (
            "projection_untouched_eager_bytes" not in detail or
            causes == untouched)
    # A runner publishes one projection batch while vmmap is sampled. Keep
    # the vmmap total authoritative and bound both independently observed gaps.
    batch_bytes = 128 * 16384
    return (detail["projection_in_flight_bytes"] == actual - published and
            abs(actual - published) <= batch_bytes and
            abs(untouched - causes) <= batch_bytes and
            0 <= detail.get("projection_fingerprint_bytes", 0) <= actual)


def evaluate_records(records, total, expected_guest_ram=None):
    by_pid = {r["pid"]: r for r in records
              if r["event"] == "native_memory_attribution"}
    process_bytes = {r["pid"]: r["bytes"] for r in records
                     if r["event"] == "native_memory_census"}
    supervisor = next((r for r in by_pid.values() if r.get("guest_ram", 0)), None)
    # Older logs labelled the supervisor's RAM guest_projection; distinguish
    # it by its unique, full mem= view rather than charging it as a runner.
    if supervisor is None and expected_guest_ram is not None:
        supervisor = next((r for r in by_pid.values()
                           if r.get("guest_projection") == expected_guest_ram), None)
    guest_ram = (supervisor.get("guest_ram", 0) or
                 supervisor.get("guest_projection", 0)) if supervisor else 0
    runner_details = {r["pid"]: r for r in records
                      if r["event"] == "native_memory_runner"}
    worker_pids = {r["pid"] for r in records
                   if r["event"] == "native_memory_worker_expected"}
    runner_records = [r for r in by_pid.values() if r is not supervisor
                      and (r["pid"] in runner_details or
                           r.get("guest_projection", 0))]
    # Legacy eager population has no native-touch evidence: U_r = 0.
    baseline = guest_ram + sum(min(
        runner_details.get(r["pid"], r).get("projection_touched_bytes", 0),
        r.get("guest_projection", 0)) for r in runner_records)
    overhead = total["bytes"] - baseline
    overhead_4k = overhead + sum(
        runner_details.get(r["pid"], r).get("projection_fill_bytes", 0)
        for r in runner_records)
    expected = total.get("expected_workers", total["processes"] - 2)
    missing = total.get("missing_workers",
                        max(0, expected + 2 - len(process_bytes)))
    projection_valid = all(
        projection_consistent(detail, by_pid[pid])
        for pid, detail in runner_details.items() if pid in by_pid)
    if "projection_fingerprint_bytes" in total:
        projection_valid = projection_valid and (
            total["projection_fingerprint_bytes"] ==
            sum(detail.get("projection_fingerprint_bytes", 0)
                for detail in runner_details.values()))
    valid = (not any(r["event"] in {"native_memory_census_failed",
                                    "foreign_in_private"} for r in records)
             and len(process_bytes) == total["processes"] == 2 + expected
             and set(process_bytes) == set(by_pid)
             and sum(process_bytes.values()) == total["bytes"]
             and total["bytes"] >= baseline
             and missing == 0
             and (not worker_pids or
                  len(worker_pids) == expected and worker_pids <=
                  set(process_bytes) and worker_pids <= set(runner_details))
             and all(r.get("metadata_complete") is True
                     for r in by_pid.values())
             and ("guest_ram_bytes" not in total or
                  len(runner_details) == expected == len(worker_pids))
             and expected_guest_ram is not None and guest_ram == expected_guest_ram)
    valid = valid and projection_valid
    entries = [r for r in records if r["event"] == "native_memory_entry"]
    delivery_complete = None
    if "sequence" in total:
        delivery_complete = (
            bool(records) and records[0]["event"] ==
            "native_memory_census_begin"
            and total.get("expected_records") == len(records) + 1
            and total.get("expected_entries") == len(entries)
            and all(r.get("sequence") == total["sequence"] and
                    r.get("record") == index
                    for index, r in enumerate(records, 1))
            and total.get("record") == len(records) + 1
            and (not entries or
                 sum(r["bytes"] for r in entries) == total["bytes"]))
        valid = valid and delivery_complete
    elif any("sequence" in r for r in records):
        valid = False
    if "guest_ram_bytes" in total:
        valid = valid and total["guest_ram_bytes"] == guest_ram
    if "valid" in total:
        valid = valid and total["valid"] is True
    if "baseline_bytes" in total:
        valid = valid and total["baseline_bytes"] == baseline
    if "overhead_bytes" in total:
        valid = valid and total["overhead_bytes"] == overhead
    if "overhead_4k_bytes" in total:
        valid = valid and total["overhead_4k_bytes"] == overhead_4k
    return {"sequence": total.get("sequence"), "reason": total.get("reason"),
            "processes": total["processes"],
            "bytes": total["bytes"], "guest_ram_bytes": guest_ram,
            "baseline_bytes": baseline, "overhead_bytes": overhead,
            "overhead_4k_bytes": overhead_4k,
            "expected_workers": expected, "missing_workers": missing,
            "records_seen": len(records) + 1,
            "expected_records": total.get("expected_records"),
            "entries_seen": len(entries),
            "expected_entries": total.get("expected_entries"),
            "delivery_complete": delivery_complete, "valid": valid}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--guest-ram-bytes", type=int, required=True,
                        help="PAGE_ALIGN(mem=), independent of the vmmap")
    args = parser.parse_args()
    censuses = evaluate(args.log, args.guest_ram_bytes)
    for number, census in enumerate(censuses):
        print(json.dumps({"census": number, **census}, separators=(",", ":")))
    if not censuses:
        sys.exit("No complete memory censuses")
    valid_censuses = [item for item in censuses if item["valid"]]
    valid = [item["overhead_bytes"] for item in valid_censuses]
    runtime_stop_seen = any(item["reason"] == "runtime_stop"
                            for item in valid_censuses)
    runner_highwater_seen = any(
        item["reason"] == "runner_highwater"
        and item["expected_workers"] > 0
        and item["expected_entries"] == item["entries_seen"] > 0
        and item["delivery_complete"] is True
        for item in valid_censuses)
    print(json.dumps({
        "summary": {"censuses": len(censuses), "valid": len(valid),
                    "invalid": len(censuses) - len(valid),
                    "maximum_valid_overhead_bytes": max(valid, default=None),
                    "runtime_stop_seen": runtime_stop_seen,
                    "runner_highwater_seen": runner_highwater_seen,
                    "all_valid_below_250mb": len(valid) >= 2 and
                    runtime_stop_seen and runner_highwater_seen and
                    len(valid) == len(censuses) and max(valid) < 250_000_000}
    }, separators=(",", ":")))


if __name__ == "__main__":
    main()
