#!/usr/bin/env python3
"""Aggregate per-mm MIXED projection census events into per-case totals."""

import argparse
import json
import sys
from pathlib import Path

CAUSES = (
    "partial_presence",
    "permission_split",
    "file_offset_misalignment",
    "source_mix",
    "cow_split",
    "noncontiguous_pfns",
)
FIELDS = ("unique", "transitions", "current")


def percentage(value, total):
    return 0.0 if total == 0 else round(100.0 * value / total, 6)


def parse_case(specification):
    if "=" not in specification:
        raise ValueError(f"case must be NAME=LOG: {specification}")
    name, path_text = specification.split("=", 1)
    if not name or not path_text:
        raise ValueError(f"case must be NAME=LOG: {specification}")
    path = Path(path_text)
    totals = {cause: {field: 0 for field in FIELDS} for cause in CAUSES}
    events = 0

    with path.open("r", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "external_user_mixed_census" not in line:
                continue
            start = line.find("{")
            try:
                event = json.loads(line[start:])
            except (ValueError, json.JSONDecodeError) as error:
                raise ValueError(f"{path}: malformed census event") from error
            if event.get("event") != "external_user_mixed_census":
                continue
            if event.get("dropped") is not False:
                raise ValueError(f"{path}: census allocation was dropped")
            causes = event.get("causes")
            if not isinstance(causes, dict):
                raise ValueError(f"{path}: census event has no causes object")
            for cause in CAUSES:
                values = causes.get(cause)
                if not isinstance(values, dict):
                    raise ValueError(f"{path}: census event lacks {cause}")
                for field in FIELDS:
                    value = values.get(field)
                    if not isinstance(value, int) or value < 0:
                        raise ValueError(
                            f"{path}: invalid {cause}.{field}: {value!r}"
                        )
                    totals[cause][field] += value
            events += 1
    if events == 0:
        raise ValueError(f"{path}: no external_user_mixed_census events")

    field_totals = {
        field: sum(totals[cause][field] for cause in CAUSES)
        for field in FIELDS
    }
    for cause in CAUSES:
        for field in FIELDS:
            totals[cause][f"{field}_percent"] = percentage(
                totals[cause][field], field_totals[field]
            )
    return {
        "case": name,
        "log": str(path),
        "mm_events": events,
        "totals": field_totals,
        "causes": totals,
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--case", action="append", required=True, metavar="NAME=LOG",
        help="case name and combined trace log (repeat for every case)",
    )
    args = parser.parse_args()
    cases = [parse_case(specification) for specification in args.case]
    aggregate = {cause: {field: 0 for field in FIELDS} for cause in CAUSES}
    for case in cases:
        for cause in CAUSES:
            for field in FIELDS:
                aggregate[cause][field] += case["causes"][cause][field]
    aggregate_totals = {
        field: sum(aggregate[cause][field] for cause in CAUSES)
        for field in FIELDS
    }
    for cause in CAUSES:
        for field in FIELDS:
            aggregate[cause][f"{field}_percent"] = percentage(
                aggregate[cause][field], aggregate_totals[field]
            )
    print(json.dumps({
        "case": "mixed_census_summary",
        "case_count": len(cases),
        "cases": cases,
        "totals": aggregate_totals,
        "causes": aggregate,
        "passed": True,
    }, indent=2, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        print(f"mixed census summary failed: {error}", file=sys.stderr)
        sys.exit(1)
