#!/usr/bin/env python3
"""Prepare, inspect or explicitly release pins through the existing VM harness.

prepare/status return success only when a complete vm.phys_free report proves
there are no free runs of order >= 2. A failed gate NEVER releases the fixture.
Raw guest and harness records remain in the JSON output, including failures.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time

from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / "scripts/kvm-kmod.py"
GUEST = "/home/builder/lkl-kernel/scripts/kvm-kmod/fragment-memory.sh"


def positive(value: str) -> int:
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("must be positive")
    return number


def parse_phys_free(raw: str, page_size: int) -> dict:
    """Read the FreeBSD 11/14 sysctl_vm_phys_free table, not numeric guesses.

    Every domain/list must have its headers, all pool columns and every order
    down to zero. Unknown or truncated output is an error, never zero counts.
    """
    domain = None
    domains = set()
    lists = set()
    tables = []
    table = None
    state = "domain"
    max_order = None
    counts = {}

    def finish_table() -> None:
        if table is not None:
            if state != "rows" or table["next_order"] != -1:
                raise ValueError("incomplete buddy table")
            tables.append(table)

    for original in raw.splitlines():
        line = original.strip()
        if not line:
            continue
        match = re.fullmatch(r"DOMAIN (\d+):", line)
        if match:
            finish_table()
            if domain is not None and not any(key[0] == domain for key in lists):
                raise ValueError("domain without free lists")
            domain = int(match[1])
            if domain in domains:
                raise ValueError("duplicate domain")
            domains.add(domain)
            table = None
            state = "list"
            continue
        match = re.fullmatch(r"FREE LIST (\d+):", line)
        if match:
            finish_table()
            if domain is None:
                raise ValueError("free list without domain")
            key = (domain, int(match[1]))
            if key in lists:
                raise ValueError("duplicate free list")
            lists.add(key)
            table = {"domain": domain, "free_list": key[1], "orders": {}, "next_order": None}
            state = "header"
            continue
        if state == "header" and re.fullmatch(r"ORDER\s+\(SIZE\)\s*\|\s*NUMBER", line):
            state = "pools"
            continue
        if state == "pools" and re.fullmatch(r"(?:\|\s*POOL\s+\d+\s*)+", line):
            pools = [int(value) for value in re.findall(r"POOL\s+(\d+)", line)]
            if pools != list(range(len(pools))):
                raise ValueError("noncontiguous pool columns")
            table["pools"] = len(pools)
            state = "separator"
            continue
        if state == "separator" and re.fullmatch(r"[-\s]+", line) and "-" in line:
            state = "rows"
            continue
        match = re.fullmatch(r"(\d+)\s+\(\s*(\d+)K\)\s*((?:\|\s*\d+\s*)+)", line)
        if state == "rows" and match:
            order, size_kib = int(match[1]), int(match[2])
            values = [int(value.strip()) for value in match[3].split("|")[1:]]
            if len(values) != table["pools"]:
                raise ValueError("buddy pool column count changed")
            if table["next_order"] is None:
                if not 2 <= order <= 30:
                    raise ValueError("invalid highest buddy order")
                if max_order is None:
                    max_order = order
                if order != max_order:
                    raise ValueError("inconsistent highest buddy order")
                table["next_order"] = order
            if order != table["next_order"] or size_kib * 1024 != page_size << order:
                raise ValueError("missing/duplicate buddy order or inconsistent page geometry")
            table["orders"][str(order)] = values
            table["next_order"] -= 1
            counts[order] = counts.get(order, 0) + sum(values)
            continue
        raise ValueError("unrecognized vm.phys_free line: " + original)
    finish_table()
    if not tables or domain is None or not any(key[0] == domain for key in lists):
        raise ValueError("missing buddy tables")
    for item in tables:
        del item["next_order"]
    return {
        "orders": {str(order): counts[order] for order in sorted(counts)},
        "order0": counts[0], "order1": counts[1], "order2": counts[2],
        "order3_plus": sum(count for order, count in counts.items() if order >= 3),
        "order2_plus": sum(count for order, count in counts.items() if order >= 2),
        "free_pages_from_runs": sum(count << order for order, count in counts.items()),
        "tables": tables,
    }


def block(stdout: str, name: str) -> tuple[str, int]:
    expression = (r"^KLKL_FRAGMENT_BEGIN " + re.escape(name) + r"\n(.*?)"
                  r"\nKLKL_FRAGMENT_END " + re.escape(name) + r" (\d+)\r?$")
    matches = list(re.finditer(expression, stdout, re.M | re.S))
    if len(matches) != 1:
        raise ValueError("missing or duplicate guest block: " + name)
    return matches[0][1], int(matches[0][2])


def snapshot(stdout: str, release: bool) -> dict:
    result = {"raw_phys_free": None, "v_free_count": None, "module": None,
              "buddy": None, "no_order2": None, "parse_error": None}
    try:
        raw, status = block(stdout, "phys_free")
        result["raw_phys_free"] = raw
        if status != 0:
            raise ValueError("vm.phys_free exited " + str(status))
        free, status = block(stdout, "v_free_count")
        if status != 0 or not re.fullmatch(r"\s*\d+\s*", free):
            raise ValueError("unreadable vm.stats.vm.v_free_count")
        result["v_free_count"] = int(free)
        geometry, status = block(stdout, "page_size")
        if status != 0 or not re.fullmatch(r"\s*\d+\s*", geometry):
            raise ValueError("unreadable hw.pagesize")
        size = int(geometry)
        if size < 1024 or size & (size - 1):
            raise ValueError("invalid native page size")
        result["page_size"] = size
        result["buddy"] = parse_phys_free(raw, size)
        result["no_order2"] = result["buddy"]["order2_plus"] == 0
        if release:
            return result
        module, status = block(stdout, "module")
        if status != 0:
            raise ValueError("fragmentation module status exited " + str(status))
        module = json.loads(module)
        required = ("requested_mib", "free_every", "allocated_pages", "retained_pages",
                    "freed_pages", "coverage_pins", "coverage_attempts", "coverage_failures", "page_size")
        if not isinstance(module, dict) or any(type(module.get(key)) is not int or module[key] < 0
                                               for key in required):
            raise ValueError("invalid fragmentation module JSON/metrics")
        result["module"] = module
        if module["page_size"] != size or module["retained_pages"] == 0:
            result["no_order2"] = None
            raise ValueError("inconsistent page size or fixture has no retained pins")
    except (ValueError, TypeError, KeyError) as error:
        result["parse_error"] = str(error)
    return result


def text(value) -> str:
    return value.decode(errors="replace") if isinstance(value, bytes) else value or ""


def parse_harness_output(stdout: str) -> dict:
    """Keep setup-transport diagnostics, but require exactly one terminal harness record."""
    setup = []
    terminal = None
    for line in stdout.splitlines():
        if not line.strip():
            continue
        row = json.loads(line)
        if not isinstance(row, dict):
            raise ValueError("non-object harness record")
        if row.get("kind") == "setup_transport":
            if (terminal is not None or row.get("command") != "setup-transport"
                    or type(row.get("slot")) is not int or row["slot"] not in range(1, 7)
                    or type(row.get("transport_exit_status")) not in (int, type(None))
                    or type(row.get("transport_timed_out")) is not bool
                    or not isinstance(row.get("transport_attempts"), list)):
                raise ValueError("invalid or misplaced setup transport record")
            setup.append(row)
        elif terminal is None:
            if (row.get("kind") is not None or not isinstance(row.get("command"), str)
                    or type(row.get("slot")) is not int or row["slot"] not in range(1, 7)
                    or type(row.get("exit_status")) not in (int, type(None))
                    or type(row.get("timed_out")) is not bool
                    or any(previous["slot"] != row["slot"] for previous in setup)):
                raise ValueError("invalid terminal harness record")
            terminal = row
        else:
            raise ValueError("multiple terminal harness records")
    if terminal is None:
        raise ValueError("missing terminal harness record")
    terminal["setup_transport_records"] = setup
    return terminal


def invoke(command: list[str], timeout: int) -> dict:
    started = time.monotonic()
    transport = {"command": command, "timeout_seconds": timeout}
    try:
        completed = subprocess.run(command, cwd=ROOT, capture_output=True, text=True,
                                   timeout=timeout, check=False)
        transport.update(exit_status=completed.returncode, timed_out=False,
                         stdout=completed.stdout, stderr=completed.stderr)
    except subprocess.TimeoutExpired as error:
        transport.update(exit_status=None, timed_out=True, stdout=text(error.stdout), stderr=text(error.stderr))
    except OSError as error:
        transport.update(exit_status=None, timed_out=False, stdout="", stderr=str(error))
    transport["duration_seconds"] = time.monotonic() - started
    try:
        record = parse_harness_output(transport["stdout"])
    except (ValueError, TypeError):
        record = {"invalid_json_record": True, "stdout": transport["stdout"],
                  "stderr": transport["stderr"], "exit_status": None, "timed_out": transport["timed_out"]}
    record["transport"] = transport
    return record


def successful(record: dict) -> bool:
    return (not record.get("invalid_json_record") and record["exit_status"] == 0
            and not record["timed_out"] and record["transport"]["exit_status"] == 0
            and not record["transport"]["timed_out"]
            and all(record.get(key) is False for key in
                    ("panic_detected", "witness_detected", "assertion_detected"))
            and not record.get("recovery_error") and not record.get("observation_errors"))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    for action in ("prepare", "status", "release"):
        command = sub.add_parser(action)
        command.add_argument("--slot", type=int, choices=range(1, 7), required=True)
        command.add_argument("--host", default="kvmhost")
        command.add_argument("--mib", type=positive, default=3584)
        command.add_argument("--free-every", type=positive, default=4)
        command.add_argument("--coverage", type=int, choices=(0, 1), default=1)
        command.add_argument("--timeout", type=positive, default=300,
                             help="guest command deadline; shared recovery budget is added outside it")
        command.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.free_every < 2:
        parser.error("--free-every must be at least 2")
    report = {"action": args.action, "slot": args.slot, "host": args.host,
              "requested_mib": args.mib, "free_every": args.free_every, "coverage": args.coverage,
              "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat(),
              "recovery_budget_seconds": RUN_RECOVERY_BUDGET_SECONDS,
              "records": [], "snapshot": None, "passed": False, "exit_status": None,
              "pins_released_by_helper": False}

    def save() -> None:
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            temporary = args.output.with_name(args.output.name + ".tmp-" + str(os.getpid()))
            try:
                temporary.write_text(json.dumps(report, indent=2) + "\n")
                os.replace(temporary, args.output)
            finally:
                temporary.unlink(missing_ok=True)

    base = [sys.executable, str(HARNESS)]
    common = ["--slot", str(args.slot), "--host", args.host]
    paths = ["scripts/kvm-kmod/fragment-memory.sh"]
    if args.action == "prepare":
        paths += ["scripts/kvm-kmod/fragment-boot.sh", "scripts/kvm-kmod/fragment-compare.sh",
                  "scripts/kvm-kmod/fixtures/memory_fragment"]
    sync = invoke(base + ["sync"] + common + paths,
                  args.timeout + 60 + RUN_RECOVERY_BUDGET_SECONDS)
    report["records"].append({"phase": "sync", **sync})
    save()
    if successful(sync):
        guest = ["/bin/sh", GUEST, args.action, "--mib", str(args.mib),
                 "--free-every", str(args.free_every), "--coverage", str(args.coverage)]
        row = invoke(base + ["run"] + common + ["--timeout", str(args.timeout), "--", shlex.join(guest)],
                     args.timeout + RUN_RECOVERY_BUDGET_SECONDS)
        report["records"].append({"phase": args.action, **row})
        report["snapshot"] = snapshot(row.get("stdout", ""), args.action == "release")
        loaded = re.findall(r"^KLKL_FRAGMENT_LOADED ([01])\r?$", row.get("stdout", ""), re.M)
        if args.action == "release":
            report["pins_released_by_helper"] = loaded == ["0"]
            gate = report["pins_released_by_helper"] and report["snapshot"]["parse_error"] is None
        else:
            gate = (loaded == ["1"] and report["snapshot"]["no_order2"] is True
                    and report["snapshot"]["parse_error"] is None)
            if args.action == "prepare" and report["snapshot"]["module"]:
                module = report["snapshot"]["module"]
                gate = gate and module["requested_mib"] == args.mib and module["free_every"] == args.free_every
        report["passed"] = successful(row) and gate
    for key in ("timed_out", "panic_detected", "witness_detected", "assertion_detected"):
        values = [record.get(key) for record in report["records"]]
        if key == "timed_out":
            values += [record["transport"]["timed_out"] for record in report["records"]]
        report[key] = True if any(value is True for value in values) else (
            False if all(value is False for value in values) else None)
    report["exit_status"] = 0 if report["passed"] else 1
    save()
    print(json.dumps(report), flush=True)
    return report["exit_status"]


if __name__ == "__main__":
    raise SystemExit(main())
