#!/usr/bin/env python3
"""Measure an already-running K5 PID-1 core without changing its boot profile.

The caller owns the slot and supplies a unique evidence directory. Each phase
brackets the unchanged K6 workload with read-only native CPU/IRQ snapshots.
The guest binaries are rebuilt, checksum-verified, executed and removed by the
existing K6 benchmark helpers. A failure keeps the raw evidence and exits 1.
"""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from k6_benchmark import build_benchmark, run_benchmark, run_command, succeeded
from k6_probes import management_ssh, run_k6_fixture, ssh_command

CTL = '/home/builder/lkl-kernel/tools/lklctl/lklctl'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--host', required=True)
    parser.add_argument('--slot', required=True, type=int)
    parser.add_argument('--port', required=True, type=int)
    parser.add_argument('--key', required=True, type=Path)
    parser.add_argument('--tier', required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    native = management_ssh(args.host, args.slot, args.key)
    guest = ssh_command(args.host, args.port, args.key)
    record = dict(format_version=1, created_utc=datetime.now(timezone.utc).isoformat(),
                  host=args.host, slot=args.slot, tier=args.tier, phases=[], passed=False)
    destination = args.out / 'measurement.json'

    def persist():
        destination.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')

    def snapshot():
        sample = {}
        for kind in ('cpu', 'irq-timer'):
            command = run_command([*native, CTL + ' snapshot ' + kind], timeout=30)
            try:
                parsed = json.loads(command['stdout'].strip())
            except ValueError:
                parsed = None
            sample[kind] = dict(command=command, data=parsed)
        return sample

    def bracket(name, operation):
        phase = dict(name=name, before=snapshot())
        start = time.monotonic_ns()
        try:
            phase['workload'] = operation()
        finally:
            phase['elapsed_ns'] = time.monotonic_ns() - start
            phase['after'] = snapshot()
            before, after = phase['before'], phase['after']
            phase['snapshot_ok'] = all(
                succeeded(before[kind]['command']) and succeeded(after[kind]['command']) and
                isinstance(before[kind]['data'], dict) and isinstance(after[kind]['data'], dict) and
                before[kind]['data'].get('kind') == after[kind]['data'].get('kind') == kind and
                before[kind]['data'].get('state') == after[kind]['data'].get('state') == 2
                for kind in ('cpu', 'irq-timer'))
            if phase['snapshot_ok']:
                phase['delta'] = {}
                for kind in ('cpu', 'irq-timer'):
                    previous, current = before[kind]['data'], after[kind]['data']
                    delta = {}
                    for key, old in previous.items():
                        # High-water marks are not interval counters: keep their raw endpoints.
                        if key in ('max_waiters', 'sirq_max', 'irq_max', 'irq_exit_max', 'defer_max'):
                            continue
                        new = current.get(key)
                        if type(old) is int and type(new) is int and key not in ('version', 'state'):
                            delta[key] = new - old
                        elif isinstance(old, list) and isinstance(new, list) and len(old) == len(new) and all(
                                type(a) is int and type(b) is int for a, b in zip(old, new)):
                            delta[key] = [b - a for a, b in zip(old, new)]
                    phase['delta'][kind] = delta
            record['phases'].append(phase)
            persist()
        return phase

    def idle():
        time.sleep(10)
        return dict(sleep_seconds=10)

    try:
        time.sleep(5)  # identical steady-state warmup after the completed A1 fixture section
        bracket('idle', idle)
        provenance = build_benchmark(args.out / 'getppid-build')
        record['getppid_provenance'] = provenance
        persist()
        if not provenance['passed']:
            return 1
        bracket('getppid', lambda: run_benchmark(guest, provenance, args.out / 'getppid-build'))
        for name, argv, timeout in (('lease_wait_latency', ('10', '4', '100000'), 30),
                                    ('wake_stress', ('60', '2', '0xff', '1000'), 100)):
            bracket(name, lambda n=name, a=argv, t=timeout: run_k6_fixture(n, a, t, guest, args.out,
                                                                             state_ssh=native, ctl_path=CTL))
        record['passed'] = all(phase['snapshot_ok'] and
                               (phase['workload'].get('passed') if phase['name'] != 'idle'
                                else phase['workload'].get('sleep_seconds') == 10)
                               for phase in record['phases']) and len(record['phases']) == 4
        return 0 if record['passed'] else 1
    finally:
        persist()


if __name__ == '__main__':
    sys.exit(main())
