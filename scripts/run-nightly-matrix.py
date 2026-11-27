#!/usr/bin/env python3
"""Run the release check (one qualifying run), with strict evidence aggregation: by default the single-boot SMOKE (scripts/core-smoke.py, one VM per tier, production blob only);
--full runs the per-gate K0-K5 rows against both blobs instead.

K6 (wake-latency / Ubuntu acceptance rows, ~72 % of the old matrix time) is NOT part of the default formal matrix: run it on demand with --include-k6
(then --k6-runs-11/--k6-runs-110 must be at least 30) for commits that touch futex, scheduler, vcpu or lease code.  --runs raises the number of consecutive runs.

Assigned disposable slots, --driver-sha and the sealed --blob-pair are required.
Default is a non-executing plan, never a qualification receipt. Legacy make
probe targets and hosted-runtime options are intentionally no longer accepted.
"""

import argparse
from datetime import datetime, timezone
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from pid1_evidence import FINGERPRINT_INPUTS, source_fingerprint as fingerprint
import core_matrix


def source_fingerprint(selected=()):
    return fingerprint(ROOT, selected)


def append_json_line(path, record):
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = (json.dumps(record, sort_keys=True) + '\n').encode()
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX)
        offset = 0
        while offset < len(payload):
            written = os.write(descriptor, payload[offset:])
            if written == 0:
                raise OSError('short ledger write')
            offset += written
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def matrix_passed(status, record, *, k6_runs_11=30, tiers=core_matrix.ALL_TIERS, k6_runs_110=30, k6_controls=False, include_k6=False, full=False):
    """No missing/blocked/skipped component, timeout or nonzero status may pass.  K6 rows are required only when the run asked for them (include_k6)."""
    components = record.get('components', [])
    required = {row['id'] for row in core_matrix.component_plan(
        core_matrix.BASE_COMPONENTS if full else core_matrix.SMOKE_COMPONENTS, [1], include_k6, k6_runs_11, True, tiers,
        k6_runs_110 if ('11.0' in tiers and include_k6) else 0, k6_controls and include_k6)}
    return (type(status) is int and status == 0 and record.get('qualified') is True
            and record.get('k7_complete_scope') is True and record.get('dry_run') is False
            and record.get('simulation') is False and len(components) == len(required)
            and {row.get('id') for row in components} == required
            and all(type(row.get('exit_status')) is int and row['exit_status'] == 0
                    and row.get('qualified') is True and row.get('timed_out') is False
                    and row.get('panic_detected') is False for row in components))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    core_matrix.add_arguments(parser)
    parser.set_defaults(backend='core', include_k6=False, include_production=True, k6_runs_11=30,
                        tiers=list(core_matrix.ALL_TIERS), k6_runs_110=30, components=list(core_matrix.SMOKE_COMPONENTS))
    parser.add_argument('--full', action='store_true', help='run the per-gate K0-K5 rows against both blobs (the old formal matrix, ~80 min of wall on two slots) instead of the release smoke')
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--runs', type=int, default=1, help='consecutive full native matrices required (default 1)')
    args = parser.parse_args(argv)
    if args.backend != 'core':
        parser.error('the hosted matrix is retired; --backend core is the only backend')
    if args.runs < 1:
        parser.error('--runs must be at least 1 full native matrix')
    if args.include_k6 and args.k6_runs_11 < 30:
        parser.error('--k6-runs-11 must be at least 30 when K6 is included')
    if set(args.tiers) != set(core_matrix.ALL_TIERS) or len(set(args.tiers)) != len(args.tiers):
        parser.error('--tiers must retain every native tier: ' + ','.join(core_matrix.ALL_TIERS))
    if args.include_k6 and args.k6_runs_110 < 30:
        parser.error('--k6-runs-110 must be at least 30 when K6 is included')
    if not args.include_k6:
        args.k6_runs_110 = 0                       # no K6 rows planned: core_matrix requires 11.0 K6 rows exactly when K6 is included
        if getattr(args, 'k6_reference_pair', None) is not None:
            parser.error('--k6-reference-pair needs --include-k6')
    if args.rows:
        parser.error('--rows is a smoke selection; the nightly matrix runs every row')
    if args.full and args.components == list(core_matrix.SMOKE_COMPONENTS):
        args.components = list(core_matrix.BASE_COMPONENTS)
    if args.include_k6 and not args.full:
        parser.error('--include-k6 needs --full: K6 is not part of the release smoke')
    if not args.full:
        if args.components != list(core_matrix.SMOKE_COMPONENTS):
            parser.error('the release smoke runs the smoke component only; use --full for the per-gate rows')
    else:
        required = set(core_matrix.BASE_COMPONENTS)
        if set(args.components) - {'k6'} != required or len(set(args.components)) != len(args.components):
            parser.error('--components must retain every native K0-K5 gate with --full')
    output = (args.output or ROOT / 'artifacts/nightly' /
              datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ') / 'result.json').resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    selected = ((args.blob_pair.resolve(),
                 args.blob_pair.resolve().with_name(args.blob_pair.name + '-test'))
                if args.blob_pair else ())
    try:
        before = source_fingerprint(selected)
        results = []
        source_stable = True
        for ordinal in range(1, (args.runs if args.execute else 1) + 1):
            options = argparse.Namespace(**vars(args))
            options.output = output.with_name(f'{output.stem}-run{ordinal}.json')
            status = core_matrix.run(options, ROOT)
            record = json.loads(options.output.read_text())
            after = source_fingerprint(selected)
            source_stable = source_stable and before == after
            results.append(dict(ordinal=ordinal, exit_status=status,
                                passed=matrix_passed(status, record, k6_runs_11=args.k6_runs_11, tiers=tuple(args.tiers),
                                                     k6_runs_110=args.k6_runs_110,
                                                     k6_controls=getattr(args, 'k6_reference_pair', None) is not None,
                                                     include_k6=args.include_k6, full=args.full), matrix=record,
                                source_fingerprint_after=after))
            if not args.execute or not results[-1]['passed'] or not source_stable:
                break
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.error(str(error))
    passed = (args.execute and source_stable and len(results) == args.runs
              and all(row['passed'] for row in results))
    summary = dict(schema=2, kind='nightly_matrix', backend='core',
                   required_consecutive_runs=args.runs, completed_runs=len(results),
                   dry_run=not args.execute, source_fingerprint_before=before,
                   source_fingerprint_after=after, source_stable=source_stable,
                   selected_inputs=[str(path) for path in selected],
                   results=results, passed=passed,
                   finished_at=datetime.now(timezone.utc).isoformat())
    output.write_text(json.dumps(summary, indent=2) + '\n')
    append_json_line(ROOT / 'artifacts/nightly/ledger.jsonl', summary)
    print(json.dumps(summary, sort_keys=True), flush=True)
    return 0 if passed or not args.execute else 1


if __name__ == '__main__':
    sys.exit(main())
