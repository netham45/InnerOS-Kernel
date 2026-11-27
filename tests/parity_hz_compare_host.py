#!/usr/bin/env python3
"""The HZ summary must reject incomplete inventories and compare real counters, not labels."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'scripts/parity-hz-compare.py'
SPEC = importlib.util.spec_from_file_location('parity_hz_compare', SOURCE)
COMPARE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(COMPARE)
BUILDS = {'source_scope_differences': ['config/lkl-systemd.config'],
          'hz100': {'blob_sha256': '1' * 64}, 'hz1000': {'blob_sha256': '2' * 64}}
EVENTS = ('parity_fanotify', 'parity_anon_vma', 'parity_proc_connector', 'parity_configfs')
SECURITY = ('parity_apparmor', 'parity_landlock', 'parity_yama')


def trial(directory, tier, variant, hold_tsc=200):
    directory.mkdir()
    (directory / 'blob.txt').write_text('blob sha256: ' + BUILDS[variant]['blob_sha256'] + '\n')
    (directory / 'guest-checks.status').write_text('0\n')
    lines = ([f'GUESTCHK baseline_{i} PASS' for i in range(49)] +
             ['GUESTCHK_DONE total=49 fail=0'] +
             [f'GUESTCHK {name} PASS' for name in SECURITY] +
             ['GUESTCHK_DONE total=3 fail=0'] +
             [f'GUESTCHK {name} PASS' for name in EVENTS] +
             ['GUESTCHK_DONE total=4 fail=0'])
    (directory / 'guest-checks.txt').write_text('\n'.join(lines) + '\n')
    phases = []
    for name in COMPARE.PHASES:
        value = {'name': name, 'snapshot_ok': True, 'elapsed_ns': 1_000_000_000,
                 'delta': {'cpu': {'holds': [0, 0, 0, 5, 0, 0],
                                   'held_tsc': [0, 0, 0, hold_tsc, 0, 0],
                                   'gets': 10, 'waits': 2},
                           'irq-timer': {'sirq_count': [0, 20] + [0] * 8,
                                         'timer_set': 5, 'timer_callout': 4,
                                         'timer_run': 3}}}
        if name == 'getppid':
            value['workload'] = {'passed': True, 'measurement': {
                'tsc_ns_per_tick': 0.5, 'p50_ns': 2, 'p90_ns': 3,
                'p99_ns': 4, 'p999_ns': 5, 'max_ns': 6}}
        elif name == 'lease_wait_latency':
            value['workload'] = {'passed': True, 'measurement': {
                'p50_us': 2, 'p99_us': 3, 'p999_us': 4, 'max_us': 5}}
        elif name == 'wake_stress':
            rows = ''.join(f'{kind} rounds 100 lost 0 stalled(>1000ms) 0 worst 2 ms\n'
                           for kind in sorted(COMPARE.WAKE_KINDS))
            value['workload'] = {'passed': True, 'execution': {'stdout': rows + 'wake_stress: ok\n'}}
        else:
            value['workload'] = {'sleep_seconds': 10}
        phases.append(value)
    (directory / 'hz-measure').mkdir()
    (directory / 'hz-measure/measurement.json').write_text(json.dumps({'passed': True, 'tier': tier,
                                                                         'phases': phases}))
    return directory


class HZComparison(unittest.TestCase):
    def setUp(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix='hz-compare-test-', dir=ROOT / 'build')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def test_timer_softirq_and_irq_lease_are_distinct(self):
        path = trial(self.root / 'trial', '11', 'hz100')
        key, result = COMPARE.extract(path, BUILDS)
        self.assertEqual(key, ('11', 'hz100'))
        self.assertEqual(result['phases']['idle']['irq_lease_ns_per_s'], 100)
        self.assertEqual(result['phases']['idle']['timer_softirqs_per_s'], 20)
        self.assertEqual(result['phases']['wake_stress']['wake_rounds'], 800)

    def test_summaries_cannot_hide_missing_case_snapshot_or_wake_kind(self):
        path = trial(self.root / 'trial', '11', 'hz100')
        checks = path / 'guest-checks.txt'
        checks.write_text(checks.read_text().replace('GUESTCHK parity_configfs PASS\n', ''))
        with self.assertRaisesRegex(ValueError, 'guest inventory verdict failed'):
            COMPARE.extract(path, BUILDS)
        checks.write_text(checks.read_text().replace('GUESTCHK_DONE total=4 fail=0',
                                                     'GUESTCHK parity_configfs PASS\nGUESTCHK_DONE total=4 fail=0'))
        measurement = path / 'hz-measure/measurement.json'
        report = json.loads(measurement.read_text())
        report['phases'][0]['snapshot_ok'] = False
        measurement.write_text(json.dumps(report))
        with self.assertRaisesRegex(ValueError, 'incomplete native measurement'):
            COMPARE.extract(path, BUILDS)
        report['phases'][0]['snapshot_ok'] = True
        wake = report['phases'][3]['workload']['execution']
        rows = wake['stdout'].splitlines()
        rows[1] = rows[0]
        wake['stdout'] = '\n'.join(rows) + '\n'
        measurement.write_text(json.dumps(report))
        with self.assertRaisesRegex(ValueError, 'incomplete wake-stress counts'):
            COMPARE.extract(path, BUILDS)

    def test_repeat_medians_require_two_fresh_runs_each_variant_and_tier(self):
        builds = self.root / 'builds.json'
        builds.write_text(json.dumps(BUILDS))
        paths = [trial(self.root / f'{tier}-{variant}-{index}', tier, variant,
                       hold_tsc=200 + 200 * index)
                 for tier in ('11', '14') for variant in ('hz100', 'hz1000') for index in range(2)]
        result = self.root / 'comparison.json'
        command = [sys.executable, str(SOURCE), '--builds', str(builds), '--output', str(result)]
        too_few = subprocess.run([*command, *map(str, paths[:-1])], capture_output=True, text=True)
        self.assertNotEqual(too_few.returncode, 0)
        self.assertFalse(result.exists())
        complete = subprocess.run([*command, *map(str, paths)], capture_output=True, text=True)
        self.assertEqual(complete.returncode, 0, complete.stderr)
        output = json.loads(result.read_text())
        self.assertEqual(output['medians']['11/hz100']['idle']['irq_lease_ns_per_s'], 150)
        self.assertEqual(output['medians']['14/hz1000']['getppid']['p99_ns'], 4)


if __name__ == '__main__':
    unittest.main()
