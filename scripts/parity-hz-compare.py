#!/usr/bin/env python3
"""Compare complete, repeated native HZ100/HZ1000 trial receipts.

Input directories are unique `guest-checks-*` artifacts made by
`core-guest-checks.sh --parity-a1 --hz-measure`. No benchmark or IRQ event is
inferred from an unqualified or incomplete receipt. Maxima are not subtracted.
"""
import argparse
import json
from pathlib import Path
import re
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PHASES = ('idle', 'getppid', 'lease_wait_latency', 'wake_stress')
WAKE = re.compile(r'^(.+?)\s+rounds\s+(\d+) lost (\d+) stalled\(>(\d+)ms\) (\d+) worst (\d+) ms$')
WAKE_KINDS = frozenset(('pipe+poll', 'eventfd+epoll', 'socketpair+poll', 'futex',
                        'condvar', 'timerfd+poll', 'pipe+blocking-read',
                        'nanosleep+futex'))


def extract(directory, builds):
    directory = directory.resolve()
    digest = (directory / 'blob.txt').read_text().split(': ', 1)[1].strip()
    variant = next((name for name in ('hz100', 'hz1000')
                    if builds[name]['blob_sha256'] == digest), None)
    if variant is None:
        raise ValueError('trial blob does not match either build: ' + str(directory))
    if (directory / 'guest-checks.status').read_text().strip() != '0':
        raise ValueError('guest check command failed: ' + str(directory))
    sections = (directory / 'guest-checks.txt').read_text().splitlines()
    if [line for line in sections if line.startswith('GUESTCHK_DONE')] != [
            'GUESTCHK_DONE total=49 fail=0', 'GUESTCHK_DONE total=3 fail=0',
            'GUESTCHK_DONE total=4 fail=0'] or any(
                line.startswith('GUESTCHK ') and ' PASS' not in line for line in sections):
        raise ValueError('incomplete guest check inventory: ' + str(directory))
    inventory = subprocess.run(['sh', str(ROOT / 'scripts/core-guest-checks.sh'),
                                '--verdict', str(directory / 'guest-checks.txt'), 'a1'],
                               capture_output=True, text=True)
    if inventory.returncode != 0:
        raise ValueError('guest inventory verdict failed: ' + str(directory) + ': ' + inventory.stderr)
    measurement = json.loads((directory / 'hz-measure/measurement.json').read_text())
    if (not measurement.get('passed') or
            [p['name'] for p in measurement['phases']] != list(PHASES) or
            any(not p.get('snapshot_ok') or
                (p['name'] != 'idle' and not p['workload'].get('passed'))
                for p in measurement['phases'])):
        raise ValueError('incomplete native measurement: ' + str(directory))
    key = (str(measurement['tier']), variant)
    if key[0] not in ('11', '14'):
        raise ValueError('invalid tier: ' + str(directory))
    calibration = measurement['phases'][1]['workload']['measurement']['tsc_ns_per_tick']
    phases = {}
    for phase in measurement['phases']:
        cpu, irq = phase['delta']['cpu'], phase['delta']['irq-timer']
        seconds = phase['elapsed_ns'] / 1_000_000_000
        if seconds <= 0 or len(cpu['holds']) <= 3 or len(irq['sirq_count']) <= 1:
            raise ValueError('incomplete IRQ/CPU snapshot: ' + str(directory))
        value = dict(seconds=seconds, irq_lease_holds=cpu['holds'][3],
                     irq_lease_ns_per_s=cpu['held_tsc'][3] * calibration / seconds,
                     irq_lease_holds_per_s=cpu['holds'][3] / seconds,
                     timer_softirqs_per_s=irq['sirq_count'][1] / seconds,
                     timer_set_per_s=irq['timer_set'] / seconds,
                     timer_callout_per_s=irq['timer_callout'] / seconds,
                     timer_run_per_s=irq['timer_run'] / seconds,
                     lease_gets_per_s=cpu['gets'] / seconds,
                     lease_waits_per_s=cpu['waits'] / seconds)
        if phase['name'] == 'getppid':
            value['percentiles_ns'] = phase['workload']['measurement']
        elif phase['name'] == 'lease_wait_latency':
            value['latency_us'] = phase['workload']['measurement']
        elif phase['name'] == 'wake_stress':
            rows = [WAKE.fullmatch(line) for line in phase['workload']['execution']['stdout'].splitlines()]
            rows = [row for row in rows if row]
            if len(rows) != len(WAKE_KINDS) or {row[1].strip() for row in rows} != WAKE_KINDS:
                raise ValueError('incomplete wake-stress counts: ' + str(directory))
            value['wake_rounds'] = sum(int(row[2]) for row in rows)
            value['wake_rounds_per_s'] = value['wake_rounds'] / seconds
            value['wake_worst_ms'] = max(int(row[6]) for row in rows)
            value['wake_lost'] = sum(int(row[3]) for row in rows)
            value['wake_stalled'] = sum(int(row[5]) for row in rows)
        phases[phase['name']] = value
    return key, dict(directory=str(directory.relative_to(ROOT)), blob_sha256=digest, phases=phases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--builds', type=Path, default=ROOT / 'artifacts/parity-a1-smaps-hz-variant-builds.json')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('trials', nargs='+', type=Path)
    args = parser.parse_args()
    builds = json.loads(args.builds.read_text())
    if builds['source_scope_differences'] != ['config/lkl-systemd.config']:
        parser.error('variants do not have the same frozen non-config source')
    trials = {}
    for path in args.trials:
        key, trial = extract(path, builds)
        if any(old['directory'] == trial['directory'] for old in trials.get(key, [])):
            parser.error('same trial supplied twice: ' + trial['directory'])
        trials.setdefault(key, []).append(trial)
    result = dict(format_version=1, builds=str(args.builds), repeated_trials={}, medians={},
                  policy_decision='none; interpret timing and Ubuntu behavior before selecting a shipped HZ')
    for tier in ('11', '14'):
        for variant in ('hz100', 'hz1000'):
            key = (tier, variant)
            samples = trials.get(key, [])
            if len(samples) < 2:
                parser.error(f'need at least two fresh {tier}.4/{variant} trials')
            label = tier + '/' + variant
            result['repeated_trials'][label] = samples
            result['medians'][label] = {
                phase: {field: statistics.median(sample['phases'][phase][field] for sample in samples)
                        for field in ('irq_lease_ns_per_s', 'irq_lease_holds_per_s',
                                      'timer_softirqs_per_s', 'timer_callout_per_s',
                                      'timer_run_per_s', 'lease_gets_per_s', 'lease_waits_per_s')}
                for phase in PHASES}
            for field in ('p50_ns', 'p90_ns', 'p99_ns', 'p999_ns', 'max_ns'):
                result['medians'][label]['getppid'][field] = statistics.median(
                    sample['phases']['getppid']['percentiles_ns'][field] for sample in samples)
            for field in ('p50_us', 'p99_us', 'p999_us', 'max_us'):
                result['medians'][label]['lease_wait_latency'][field] = statistics.median(
                    sample['phases']['lease_wait_latency']['latency_us'][field] for sample in samples)
            for field in ('wake_rounds_per_s', 'wake_worst_ms', 'wake_lost', 'wake_stalled'):
                result['medians'][label]['wake_stress'][field] = statistics.median(
                    sample['phases']['wake_stress'][field] for sample in samples)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.output.exists():
        parser.error('refusing to replace existing comparison: ' + str(args.output))
    args.output.write_text(json.dumps(result, sort_keys=True, indent=2) + '\n')
    print(json.dumps({'comparison': str(args.output), 'trial_count': len(args.trials), 'passed': True}))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, IndexError) as error:
        print(f'comparison failed: {error}', file=sys.stderr)
        raise SystemExit(1)
