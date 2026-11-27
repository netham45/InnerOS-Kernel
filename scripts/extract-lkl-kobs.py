#!/usr/bin/env python3
"""Extract and validate direct KOBS1 records from a PS5 payload log."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path
from typing import Any

KOBS_TOKEN = " KOBS1 "
SCHEMA = "lkl-kobs/1"
RUN_SCHEMA = "lkl-kobs-run/1"
TRACEFS_QUALIFICATION = "lkl-syscall-tracefs-qualification.json"
OUTPUTS = {
    "records": "kernel-observability.ndjson",
    "manifest": "kernel-observability-manifest.json",
    "summary": "kernel-observability-summary.json",
    "loss": "kernel-observability-loss.json",
}
RELEVANT_CONFIG = (
    "CONFIG_LKL_OBSERVABILITY",
    "CONFIG_LKL_EXT_USER",
    "CONFIG_TRACEPOINTS",
    "CONFIG_EVENT_TRACING",
    "CONFIG_HAVE_SYSCALL_TRACEPOINTS",
    "CONFIG_FTRACE_SYSCALLS",
    "CONFIG_PROC_FS",
    "CONFIG_VM_EVENT_COUNTERS",
    "CONFIG_SCHED_INFO",
    "CONFIG_SCHEDSTATS",
)


def canonical(value: Any) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def write_json(path: Path, value: Any) -> None:
    path.write_text(canonical(value) + "\n", encoding="utf-8")


def sha256_file(path: Path) -> str | None:
    if not path.is_file():
        return None
    digest = hashlib.sha256()
    with path.open("rb") as source:
        while chunk := source.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def read_json(path: Path) -> dict[str, Any]:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return {}
    return value if isinstance(value, dict) else {}


def config_symbols(path: Path) -> dict[str, str | None]:
    wanted = set(RELEVANT_CONFIG)
    result: dict[str, str | None] = {key: None for key in RELEVANT_CONFIG}
    if not path.is_file():
        return result
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("# ") and line.endswith(" is not set"):
            key = line[2:-11]
            if key in wanted:
                result[key] = "n"
        elif "=" in line:
            key, value = line.split("=", 1)
            if key in wanted:
                result[key] = value
    return result


def patch_list_identity(lock: dict[str, Any]) -> tuple[list[dict[str, str]], str | None]:
    patches = lock.get("lkl", {}).get("patches", [])
    normalized = [
        {"path": item.get("path", ""), "sha256": item.get("sha256", "")}
        for item in patches
        if isinstance(item, dict)
    ]
    if not normalized:
        return normalized, None
    digest = hashlib.sha256()
    for item in normalized:
        digest.update(item["path"].encode())
        digest.update(b"\0")
        digest.update(item["sha256"].encode())
        digest.update(b"\n")
    return normalized, digest.hexdigest()


def reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    value: dict[str, Any] = {}
    for key, item in pairs:
        if key in value:
            raise ValueError(f"duplicate JSON key: {key}")
        value[key] = item
    return value


def extract_lines(payload: Path) -> tuple[list[dict[str, Any]], list[str]]:
    records: list[dict[str, Any]] = []
    errors: list[str] = []
    for number, line in enumerate(payload.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
        if line.startswith("KOBS1 "):
            position = 0
            payload_start = len("KOBS1 ")
        else:
            position = line.find(KOBS_TOKEN)
            payload_start = position + len(KOBS_TOKEN)
        if position < 0:
            continue
        prefix = line[:position]
        if "RUNTIME " in prefix:
            errors.append(f"line {number}: KOBS1 nested inside RUNTIME payload")
            continue
        text = line[payload_start:]
        try:
            value = json.loads(text, object_pairs_hook=reject_duplicate_keys)
        except (json.JSONDecodeError, ValueError) as error:
            message = error.msg if isinstance(error, json.JSONDecodeError) else str(error)
            errors.append(f"line {number}: invalid JSON: {message}")
            continue
        if not isinstance(value, dict) or value.get("schema") != SCHEMA:
            errors.append(f"line {number}: invalid KOBS schema")
            continue
        records.append(value)
    return records, errors


def validate(records: list[dict[str, Any]], parse_errors: list[str],
             allow_missing_entered: bool = False) -> dict[str, Any]:
    errors = list(parse_errors)
    kernel = [record for record in records if record.get("record_class") != "transport"]
    trailers = [record for record in records if record.get("kind") == "transport-final"]
    runs = {record.get("run") for record in records if record.get("run")}
    if len(runs) > 1:
        errors.append("records contain multiple run nonces")

    by_sequence: dict[int, str] = {}
    duplicate_sequences = 0
    for record in kernel:
        sequence = record.get("seq")
        if not isinstance(sequence, int) or sequence <= 0:
            errors.append("kernel record has invalid sequence")
            continue
        encoded = canonical(record)
        if sequence in by_sequence:
            duplicate_sequences += 1
            if by_sequence[sequence] != encoded:
                errors.append(f"sequence {sequence} has conflicting content")
        else:
            by_sequence[sequence] = encoded

    ordered = sorted(by_sequence)
    gaps: list[dict[str, int]] = []
    for previous, current in zip(ordered, ordered[1:]):
        if current != previous + 1:
            gaps.append({"after": previous, "before": current, "missing": current - previous - 1})

    multipart: dict[tuple[Any, Any], set[int]] = {}
    multipart_records: dict[tuple[Any, Any], int] = {}
    expected_parts: dict[tuple[Any, Any], int] = {}
    for record in kernel:
        key = (record.get("run"), record.get("snapshot"))
        part, parts = record.get("part"), record.get("parts")
        if not isinstance(part, int) or not isinstance(parts, int) or not (1 <= part <= parts):
            errors.append(f"snapshot {record.get('snapshot')}: invalid multipart fields")
            continue
        if key in expected_parts and expected_parts[key] != parts:
            errors.append(f"snapshot {record.get('snapshot')}: inconsistent part count")
        expected_parts[key] = parts
        multipart.setdefault(key, set()).add(part)
        multipart_records[key] = multipart_records.get(key, 0) + 1
    incomplete = []
    for key, parts in multipart.items():
        expected = expected_parts[key]
        missing = sorted(set(range(1, expected + 1)) - parts)
        duplicate_parts = multipart_records[key] - len(parts)
        if missing or duplicate_parts:
            incomplete.append({
                "run": key[0],
                "snapshot": key[1],
                "missing_parts": missing,
                "duplicate_parts": duplicate_parts,
            })

    trailer_transport = trailers[-1].get("transport", {}) if trailers else {}
    numeric_loss = {
        key: int(trailer_transport.get(key, 0) or 0)
        for key in (
            "checksum_errors",
            "encoding_errors",
            "producer_dropped_bytes",
            "producer_dropped_records",
            "sequence_gaps",
            "transport_errors",
        )
    }
    if gaps and numeric_loss["sequence_gaps"] == 0:
        errors.append("unexplained kernel sequence gap")
    if incomplete:
        errors.append("incomplete multipart snapshot")
    if duplicate_sequences:
        errors.append("duplicate kernel sequence")
    if len(trailers) != (1 if records else 0):
        errors.append(f"expected one transport-final record, found {len(trailers)}")
    if any(numeric_loss.values()):
        errors.append("transport reported nonzero loss")
    kinds = [record.get("kind") for record in kernel]
    if records and kinds.count("observer-ready") != 1:
        errors.append(f"expected one observer-ready record, found {kinds.count('observer-ready')}")
    if records and kinds.count("host-final") != 1:
        errors.append(f"expected one host-final record, found {kinds.count('host-final')}")
    ready = next((record for record in kernel if record.get("kind") == "observer-ready"), None)
    final = next((record for record in kernel if record.get("kind") == "host-final"), None)
    if ready and final and (
        not isinstance(ready.get("kernel_time_ns"), int)
        or not isinstance(final.get("kernel_time_ns"), int)
        or ready["kernel_time_ns"] >= final["kernel_time_ns"]
    ):
        errors.append("observer-ready time is not before host-final time")
    if trailers and trailer_transport.get("valid") is not True:
        errors.append("transport-final verdict is invalid")
    syscall_records = [record for record in kernel if record.get("kind") == "syscalls"]
    entered_missing = False
    for record in syscall_records:
        payload = record.get("payload")
        if not isinstance(payload, dict):
            errors.append("syscall record has invalid payload")
            continue
        bins = payload.get("bins")
        record_entered_missing = "entered" not in payload
        entered_missing = entered_missing or record_entered_missing
        count_fields = (
            "active", "attempted", "completed", "succeeded", "failed",
            "interrupted", "service_ns", "maximum_ns", "row_overflow",
            "unmatched", "aggregation_ns", "aggregation_calls",
        )
        if not (allow_missing_entered and record_entered_missing):
            count_fields += ("entered",)
        if (
            not isinstance(bins, list)
            or len(bins) != 20
            or any(not isinstance(value, int) or value < 0 for value in bins)
            or any(
                not isinstance(payload.get(field), int) or payload[field] < 0
                for field in count_fields
            )
        ):
            errors.append(f"syscall record seq={record.get('seq')}: invalid metrics")
            continue
        if payload["completed"] != sum(bins):
            errors.append(f"syscall record seq={record.get('seq')}: histogram/count mismatch")
        if payload["completed"] != (
            payload["succeeded"] + payload["failed"] + payload["interrupted"]
        ):
            errors.append(f"syscall record seq={record.get('seq')}: return-class mismatch")
        if isinstance(payload.get("entered"), int) and (
            payload["entered"] < payload["completed"]
        ):
            errors.append(f"syscall record seq={record.get('seq')}: lifecycle count mismatch")
    if any(
        record.get("payload", {}).get("unmatched", 0)
        for record in syscall_records
    ):
        errors.append("syscall aggregator reported unmatched events")
    final_snapshots = {
        record.get("snapshot")
        for record in kernel
        if record.get("kind") == "host-final"
    }
    if any(
        record.get("snapshot") in final_snapshots
        and record.get("payload", {}).get("active", 0)
        for record in syscall_records
    ):
        errors.append("final syscall snapshot reported active calls")
    if entered_missing:
        errors.append("syscall records missing entered counter")
    tolerated_metric_errors = set()
    if not trailers:
        tolerated_metric_errors.add("expected one transport-final record, found 0")
    if kinds.count("host-final") == 0:
        tolerated_metric_errors.add("expected one host-final record, found 0")
    if allow_missing_entered and entered_missing:
        tolerated_metric_errors.add("syscall records missing entered counter")
    metric_errors = [
        error for error in errors if error not in tolerated_metric_errors
    ]


    return {
        "schema": "lkl-kobs-loss/1",
        "valid": not errors,
        "metrics_valid": bool(syscall_records) and not metric_errors,
        "entered_missing": entered_missing,
        "metrics_errors": metric_errors,
        "errors": errors,
        "record_count": len(records),
        "kernel_record_count": len(kernel),
        "duplicate_sequences": duplicate_sequences,
        "sequence_gaps": gaps,
        "incomplete_snapshots": incomplete,
        "transport": trailer_transport,
        "run": next(iter(runs), None),
    }


def make_summary(records: list[dict[str, Any]], loss: dict[str, Any]) -> dict[str, Any]:
    kernel = [record for record in records if record.get("record_class") != "transport"]
    milestone_records = [
        record for record in kernel if record.get("kind") != "syscalls"
    ]
    milestones = [
        {
            "kind": record.get("kind"),
            "kernel_time_ns": record.get("kernel_time_ns"),
            "seq": record.get("seq"),
            "snapshot": record.get("snapshot"),
        }
        for record in milestone_records
    ]
    ready = next((item for item in milestones if item["kind"] == "observer-ready"), None)
    final = next((item for item in reversed(milestones) if item["kind"] == "host-final"), None)
    interval = None
    if ready and final and isinstance(ready["kernel_time_ns"], int) and isinstance(final["kernel_time_ns"], int):
        interval = final["kernel_time_ns"] - ready["kernel_time_ns"]

    bin_bounds_ns = [{"lower": 0, "upper": 1000}]
    for index in range(1, 20):
        lower = 1000 * (1 << (index - 1))
        bin_bounds_ns.append({
            "lower": lower,
            "upper": None if index == 19 else lower * 2,
        })
    snapshot_kinds = {
        record.get("snapshot"): record.get("kind")
        for record in milestone_records
    }
    syscall_snapshots = []
    for snapshot in sorted({
        record.get("snapshot")
        for record in kernel
        if record.get("kind") == "syscalls"
        and isinstance(record.get("snapshot"), int)
    }):
        rows = [
            record.get("payload", {})
            for record in kernel
            if record.get("kind") == "syscalls"
            and record.get("snapshot") == snapshot
        ]
        global_rows = [row for row in rows if row.get("scope") == 0]
        count_fields = (
            "attempted", "completed", "succeeded", "failed", "interrupted",
            "service_ns",
        )
        totals = {
            field: sum(int(row.get(field, 0)) for row in global_rows)
            for field in count_fields
        }
        snapshot_entered_missing = any("entered" not in row for row in rows)
        totals["entered"] = (
            None if snapshot_entered_missing else
            sum(int(row["entered"]) for row in global_rows)
        )
        totals["bins"] = [
            sum(int(row.get("bins", [0] * 20)[index]) for row in global_rows)
            for index in range(20)
        ]
        aggregation_ns = max(
            (int(row.get("aggregation_ns", 0)) for row in rows), default=0)
        aggregation_calls = max(
            (int(row.get("aggregation_calls", 0)) for row in rows), default=0)
        syscall_snapshots.append({
            "snapshot": snapshot,
            "milestone": snapshot_kinds.get(snapshot),
            "final": snapshot_kinds.get(snapshot) == "host-final",
            "entered_missing": snapshot_entered_missing,
            "totals": totals,
            "number_rows": global_rows,
            "top_comm_rows": [row for row in rows if row.get("scope") == 1],
            "row_overflow": max(
                (int(row.get("row_overflow", 0)) for row in rows), default=0),
            "unmatched": max(
                (int(row.get("unmatched", 0)) for row in rows), default=0),
            "active": max(
                (int(row.get("active", 0)) for row in rows), default=0),
            "aggregation_ns": aggregation_ns,
            "aggregation_calls": aggregation_calls,
            "estimated_cycles_per_aggregation_1596mhz": (
                aggregation_ns * 1_596_000_000
                / (aggregation_calls * 1_000_000_000)
                if aggregation_calls else None
            ),
            "estimated_cycles_per_completed_syscall_1596mhz": (
                aggregation_ns * 1_596_000_000
                / (totals["completed"] * 1_000_000_000)
                if totals["completed"] else None
            ),
        })
    transport = loss.get("transport", {})
    return {
        "schema": "lkl-kobs-summary/1",
        "run": loss.get("run"),
        "valid": loss.get("valid", False),
        "syscall_metrics_valid": loss.get("metrics_valid", False),
        "entered_missing": loss.get("entered_missing", False),
        "syscall_metrics_final": bool(
            syscall_snapshots and syscall_snapshots[-1]["final"]
        ),
        "milestones": milestones,
        "observer_ready_to_host_final_ns": interval,
        "syscall_histogram_bounds_ns": bin_bounds_ns,
        "syscall_snapshots": syscall_snapshots,
        "kobs_bytes": sum(len(canonical(record)) + len("KOBS1 \n") for record in records),
        "exporter_held_ns": transport.get(
            "producer_callback_ns",
            max(
                (record.get("payload", {}).get("exporter_held_ns", 0)
                 for record in milestone_records),
                default=0,
            ),
        ),
        "exporter_max_held_ns": transport.get(
            "producer_callback_max_ns",
            max(
                (record.get("payload", {}).get("exporter_max_held_ns", 0)
                 for record in milestone_records),
                default=0,
            ),
        ),
        "transport": transport,
    }


def log_kernel_identity(payload: Path) -> tuple[str | None, str | None]:
    uname = None
    command_line = None
    linux = re.compile(r"RUNTIME \[.*?\] Linux version (.*)$")
    cmd = re.compile(r"RUNTIME \[.*?\] Kernel command line:\s*(.*)$")
    for line in payload.read_text(encoding="utf-8", errors="replace").splitlines():
        if uname is None and (match := linux.search(line)):
            uname = match.group(1)
        if command_line is None and (match := cmd.search(line)):
            command_line = match.group(1)
    return uname, command_line


def make_manifest(run_dir: Path, repo: Path, raw: dict[str, Any], records: list[dict[str, Any]],
                  loss: dict[str, Any], payload: Path, provision_path: Path | None,
                  instance_id: str | None) -> dict[str, Any]:
    lock = read_json(repo / "sources.lock.json")
    patches, patch_hash = patch_list_identity(lock)
    provision = read_json(repo / "build/ps5/ubuntu/provision-manifest.json")
    config = repo / "build/ps5/lkl-systemd/.config"
    lkl_object = repo / "build/ps5/lkl-runtime/liblkl.a"
    run_provision = read_json(
        provision_path if provision_path is not None
        else run_dir / "provision-manifest.json"
    )
    tracefs_qualification = read_json(run_dir / TRACEFS_QUALIFICATION)
    rootfs = provision.get("rootfs", {})
    cidata = run_provision.get("cidata", provision.get("cidata", {}))
    uname, command_line = log_kernel_identity(payload)
    payload_record = raw.get("payload", {}) if isinstance(raw.get("payload"), dict) else {}
    milestones = []
    for record in records:
        kind = record.get("kind")
        if (
            record.get("record_class") != "transport"
            and kind != "syscalls"
            and kind not in milestones
        ):
            milestones.append(kind)
    final_snapshots = {
        record.get("snapshot")
        for record in records
        if record.get("kind") == "host-final"
    }
    return {
        "schema": RUN_SCHEMA,
        "schema_revision": max(
            (int(record.get("schema_revision", 1)) for record in records),
            default=1,
        ),
        "run": loss.get("run"),
        "observability_present": bool(records),
        "valid": loss.get("valid", False),
        "syscall_metrics_valid": loss.get("metrics_valid", False),
        "entered_missing": loss.get("entered_missing", False),
        "syscall_metrics_final": any(
            record.get("kind") == "syscalls"
            and record.get("snapshot") in final_snapshots
            for record in records
        ),
        "started_utc": raw.get("started_utc"),
        "finished_utc": raw.get("finished_utc"),
        "stage": raw.get("stage"),
        "diagnostic_selector": "PS5_UBUNTU_DIAGNOSTIC=1" if records else None,
        "observability_selector": "PS5_LKL_OBSERVABILITY=1" if records else None,
        "runtime_selector": "lkl_observe=on" if records else None,
        "clock": "lkl_host_monotonic_ns",
        "payload": {
            "path": payload_record.get("path"),
            "size": payload_record.get("size"),
            "sha256": payload_record.get("sha256"),
            "log_path": str(payload),
            "log_size": payload.stat().st_size,
            "log_sha256": sha256_file(payload),
        },
        "lkl": {
            "source_commit": lock.get("lkl", {}).get("commit"),
            "patches": patches,
            "patch_list_sha256": patch_hash,
            "object_path": str(lkl_object),
            "object_sha256": sha256_file(lkl_object),
            "effective_config_path": str(config),
            "effective_config_sha256": sha256_file(config),
            "config_symbols": config_symbols(config),
            "uname": uname,
            "command_line": command_line,
            "cpu_count": 1,
        },
        "images": {
            "rootfs_sha256": rootfs.get("sha256"),
            "rootfs_size": rootfs.get("size_bytes"),
            "cidata_sha256": cidata.get("sha256"),
            "cidata_size": cidata.get("size_bytes"),
            "instance_id": instance_id,
        },
        "supervisor_stage_elf_sha256": payload_record.get("sha256"),
        "memory_parameters": command_line,
        "ps5_tsc_hz": 1596000000,
        "milestones": milestones,
        "milestone_definition": ["observer-ready", "health", "host-final"],
        "loss": loss,
        "tracefs_qualification": tracefs_qualification,
        "semantic_qualification": {
            "external_syscall_tracepoints_qualified":
                tracefs_qualification.get("valid") is True,
            "external_fault_accounting_qualified": False,
            "perf_task_clock_qualified": False,
        },
        "collector": {
            "path": str(Path(__file__).resolve()),
            "sha256": sha256_file(Path(__file__).resolve()),
            "collector_syscalls": None,
            "collector_read_bytes": payload.stat().st_size,
        },
        "run_success": raw.get("observed_payload_exit_status") == 0 and loss.get("valid", False),
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("run", type=Path, help="run directory or 04-payload-log.stdout")
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--provision-manifest", type=Path)
    parser.add_argument("--instance-id")
    parser.add_argument(
        "--allow-missing-entered", action="store_true",
        help="retain metrics missing the renderer's entered counter"
    )
    arguments = parser.parse_args()
    run = arguments.run.resolve()
    run_dir = run if run.is_dir() else run.parent
    payload = run / "04-payload-log.stdout" if run.is_dir() else run
    if not payload.is_file():
        parser.error(f"payload log not found: {payload}")

    records, parse_errors = extract_lines(payload)
    loss = validate(
        records, parse_errors,
        allow_missing_entered=arguments.allow_missing_entered,
    )
    summary = make_summary(records, loss)
    raw_manifest = read_json(run_dir / "manifest.json")
    manifest = make_manifest(
        run_dir, arguments.repo.resolve(), raw_manifest, records, loss, payload,
        arguments.provision_manifest, arguments.instance_id,
    )
    (run_dir / OUTPUTS["records"]).write_text(
        "".join(canonical(record) + "\n" for record in records), encoding="utf-8")
    write_json(run_dir / OUTPUTS["loss"], loss)
    write_json(run_dir / OUTPUTS["summary"], summary)
    write_json(run_dir / OUTPUTS["manifest"], manifest)
    print(canonical({
        "run": loss.get("run"),
        "records": len(records),
        "valid": loss["valid"],
        "syscall_metrics_valid": summary["syscall_metrics_valid"],
        "syscall_metrics_final": summary["syscall_metrics_final"],
        "entered_missing": summary["entered_missing"],
        "outputs": OUTPUTS,
    }))
    if not records:
        return 0
    return 0 if loss["valid"] else 1


if __name__ == "__main__":
    sys.exit(main())
