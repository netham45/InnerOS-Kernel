#!/usr/bin/env python3
"""Compare two compatible, loss-free lkl-kobs run directories."""

from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path
from typing import Any

MANIFEST = "kernel-observability-manifest.json"
SUMMARY = "kernel-observability-summary.json"
LOSS = "kernel-observability-loss.json"
RECORDS = "kernel-observability.ndjson"
COMPATIBILITY_KEYS = (
    "schema_revision",
    "lkl.source_commit",
    "lkl.patch_list_sha256",
    "lkl.object_sha256",
    "lkl.effective_config_sha256",
    "images.rootfs_sha256",
    "images.cidata_sha256",
    "memory_parameters",
    "milestone_definition",
)

def canonical(value: Any) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def read_json(path: Path) -> dict[str, Any]:
    value = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(value, dict):
        raise ValueError(f"expected JSON object: {path}")
    return value


def nested(value: dict[str, Any], key: str) -> Any:
    current: Any = value
    for component in key.split("."):
        if not isinstance(current, dict):
            return None
        current = current.get(component)
    return current


def compatibility(a: dict[str, Any], b: dict[str, Any]) -> list[dict[str, Any]]:
    return [
        {"key": key, "a": nested(a, key), "b": nested(b, key)}
        for key in COMPATIBILITY_KEYS
        if nested(a, key) != nested(b, key)
    ]


def load_run(path: Path) -> dict[str, Any]:
    directory = path.resolve()
    if directory.is_file():
        directory = directory.parent
    records = []
    records_path = directory / RECORDS
    if records_path.is_file():
        for line in records_path.read_text(encoding="utf-8").splitlines():
            if line:
                records.append(json.loads(line))
    return {
        "directory": directory,
        "manifest": read_json(directory / MANIFEST),
        "summary": read_json(directory / SUMMARY),
        "loss": read_json(directory / LOSS),
        "records": records,
    }


def choose_predecessor(current: dict[str, Any]) -> dict[str, Any]:
    directory = current["directory"]

    candidates = sorted(
        (item for item in directory.parent.iterdir()
         if item.is_dir() and item.name < directory.name),
        key=lambda item: item.name,
        reverse=True,
    )
    rejected = []
    for candidate in candidates:
        if not (candidate / MANIFEST).is_file():
            continue
        try:
            prior = load_run(candidate)
        except (OSError, ValueError, json.JSONDecodeError) as error:
            rejected.append(f"{candidate.name}: {error}")
            continue
        if prior["manifest"].get("run_success") and prior["loss"].get("valid") and not compatibility(current["manifest"], prior["manifest"]):
            return prior
        rejected.append(f"{candidate.name}: incompatible or unsuccessful")
    raise ValueError("no compatible successful predecessor; " + "; ".join(rejected[-8:]))


def scalar_delta(a: int | float, b: int | float, percentages: bool) -> dict[str, Any]:
    delta = a - b
    percent = None
    if percentages and b != 0:
        percent = delta * 100.0 / b
    return {"a": a, "b": b, "delta": delta, "percent": percent}


def milestone_times(run: dict[str, Any]) -> dict[str, int]:
    result = {}
    for item in run["summary"].get("milestones", []):
        if isinstance(item, dict) and isinstance(item.get("kind"), str) and isinstance(item.get("kernel_time_ns"), int):
            result[item["kind"]] = item["kernel_time_ns"]
    return result


def interval_deltas(a: dict[str, Any], b: dict[str, Any], percentages: bool) -> list[dict[str, Any]]:
    at = milestone_times(a)
    bt = milestone_times(b)
    declared = [name for name in a["manifest"].get("milestones", []) if name in at and name in bt]
    result = []
    for start, end in zip(declared, declared[1:]):
        avalue = at[end] - at[start]
        bvalue = bt[end] - bt[start]
        result.append({"start": start, "end": end,
                       **scalar_delta(avalue, bvalue, percentages)})
    return result


def histogram_range(bin_index: int) -> dict[str, int | None]:
    if bin_index == 0:
        return {"lower_ns": 0, "upper_ns": 999}
    if bin_index >= 19:
        return {"lower_ns": 262144000, "upper_ns": None}
    return {"lower_ns": 1000 << (bin_index - 1), "upper_ns": (1000 << bin_index) - 1}


def percentile_range(histogram: list[int], quantile: float) -> dict[str, int | None] | None:
    total = sum(histogram)
    if total <= 0:
        return None
    target = max(1, math.ceil(total * quantile))
    cumulative = 0
    for index, count in enumerate(histogram):
        cumulative += count
        if cumulative >= target:
            return histogram_range(index)
    return histogram_range(len(histogram) - 1)


def metric_records(run: dict[str, Any]) -> dict[tuple[Any, ...], dict[str, Any]]:
    result = {}
    syscall_snapshots = [
        record.get("snapshot")
        for record in run["records"]
        if record.get("kind") == "syscalls"
        and isinstance(record.get("snapshot"), int)
    ]
    last_syscall_snapshot = max(syscall_snapshots, default=None)
    for record in run["records"]:
        payload = record.get("payload", {})
        kind = record.get("kind")
        if kind == "syscalls" and record.get("snapshot") == last_syscall_snapshot:
            key = (
                kind,
                payload.get("scope"),
                payload.get("syscall_nr"),
                payload.get("comm"),
            )
        elif kind in {"fault", "irq", "softirq", "scheduler"}:
            key = (kind, payload.get("id"), payload.get("comm"))
        else:
            continue
        result[key] = payload
    return result


def compare_metrics(a: dict[str, Any], b: dict[str, Any], percentages: bool) -> list[dict[str, Any]]:
    ar, br = metric_records(a), metric_records(b)
    rows = []
    for key in sorted(set(ar) | set(br), key=str):
        left, right = ar.get(key, {}), br.get(key, {})
        scalars = {}
        for field in sorted(set(left) | set(right)):
            avalue, bvalue = left.get(field), right.get(field)
            if isinstance(avalue, (int, float)) and isinstance(bvalue, (int, float)):
                scalars[field] = scalar_delta(avalue, bvalue, percentages)
        ah = left.get("bins", [])
        bh = right.get("bins", [])
        histogram = None
        if isinstance(ah, list) and isinstance(bh, list) and len(ah) == len(bh):
            histogram = {
                "a": ah,
                "b": bh,
                "delta": [x - y for x, y in zip(ah, bh)],
                "a_percentiles": {name: percentile_range(ah, value) for name, value in (("p50", .5), ("p90", .9), ("p99", .99))},
                "b_percentiles": {name: percentile_range(bh, value) for name, value in (("p50", .5), ("p90", .9), ("p99", .99))},
            }
        rows.append({"key": list(key), "scalars": scalars, "histogram": histogram})
    return rows


def markdown(report: dict[str, Any]) -> str:
    lines = [
        "# LKL kernel observability comparison",
        "",
        f"Verdict: **{report['verdict']}**",
        "",
        "| interval | A ns | B ns | delta ns | delta % |",
        "|---|---:|---:|---:|---:|",
    ]
    for row in report["intervals"]:
        percent = "n/a" if row["percent"] is None else f"{row['percent']:.3f}%"
        lines.append(f"| {row['start']} → {row['end']} | {row['a']} | {row['b']} | {row['delta']} | {percent} |")
    if report["compatibility_mismatches"]:
        lines += ["", "Compatibility mismatches:"] + [
            f"- `{item['key']}`: `{item['a']}` vs `{item['b']}`"
            for item in report["compatibility_mismatches"]
        ]
    if not report["semantic_qualification"]["external_syscall_tracepoints_qualified"]:
        lines += [
            "",
            "**INVALID: external syscall tracepoints are not semantically qualified.**",
        ]
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("run_a", type=Path, help="current run directory")
    parser.add_argument("run_b", type=Path, nargs="?", help="baseline; defaults to latest compatible successful predecessor")
    parser.add_argument("--compare-incomplete", action="store_true")
    args = parser.parse_args()
    try:
        a = load_run(args.run_a)
        b = load_run(args.run_b) if args.run_b else choose_predecessor(a)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        parser.error(str(error))

    mismatches = compatibility(a["manifest"], b["manifest"])
    loss_valid = bool(a["loss"].get("valid") and b["loss"].get("valid"))
    compatible = not mismatches
    percentages = compatible and loss_valid
    syscall_qualified = bool(
        nested(a["manifest"], "semantic_qualification.external_syscall_tracepoints_qualified")
        and nested(b["manifest"], "semantic_qualification.external_syscall_tracepoints_qualified")
    )
    valid = bool(
        percentages
        and syscall_qualified
        and a["manifest"].get("run_success")
        and b["manifest"].get("run_success")
    )
    if args.compare_incomplete and not valid:
        percentages = False
    report = {
        "schema": "lkl-kobs-compare/1",
        "run_a": a["manifest"].get("run"),
        "run_b": b["manifest"].get("run"),
        "directory_a": str(a["directory"]),
        "directory_b": str(b["directory"]),
        "valid": bool(valid),
        "verdict": "valid" if valid else "invalid-comparison",
        "compatible": compatible,
        "compatibility_mismatches": mismatches,
        "loss_valid": loss_valid,
        "loss_a": a["loss"],
        "loss_b": b["loss"],
        "semantic_qualification": {
            "external_syscall_tracepoints_qualified": syscall_qualified,
        },
        "intervals": interval_deltas(a, b, percentages),
        "metrics": compare_metrics(a, b, percentages),
        "host_transport": {
            "a": a["summary"].get("host_transport"),
            "b": b["summary"].get("host_transport"),
            "clock": "host transport clock; never added to lkl_host_monotonic_ns",
        },
    }
    output = a["directory"] / "kernel-observability-compare.json"
    output.write_text(canonical(report) + "\n", encoding="utf-8")
    (a["directory"] / "kernel-observability-compare.md").write_text(markdown(report), encoding="utf-8")
    print(canonical(report))
    return 0 if valid or args.compare_incomplete else 1


if __name__ == "__main__":
    sys.exit(main())
