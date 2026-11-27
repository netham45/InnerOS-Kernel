#!/usr/bin/env python3
"""Host-only tests of the K0-pagecache matrix row and driver (pagecache_boot.py); never touches a VM or kvmhost."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import core_matrix as matrix
import pagecache_boot

ROOT = Path(__file__).resolve().parents[2]


class PlanTests(unittest.TestCase):
    def test_one_production_row_per_tier_never_on_the_memguard_kernel(self):
        rows = matrix.component_plan(matrix.BASE_COMPONENTS, [1, 4, 6], True, 30, True, matrix.ALL_TIERS, 30)
        mine = [row for row in rows if row['component'] == 'k0-pagecache']
        self.assertEqual(sorted(row['id'] for row in mine), ['k0-pagecache-11', 'k0-pagecache-11.0', 'k0-pagecache-14'])
        self.assertTrue(all(row['variant'] == 'core' and row['blob_qualification'] == 'production' and row['phase'] == 0 for row in mine))
        self.assertFalse([row for row in rows if row['id'].startswith('k0-pagecache') and row['tier'] == '14m'])

    def test_driver_is_the_committed_pagecache_script_with_the_production_blob(self):
        row = dict(component='k0-pagecache', tier='11', slot=4, variant='core')
        command = matrix.driver_command(row, Path('/src'), Path('/led.jsonl'), 'run-1')
        self.assertEqual(command[1], '/src/scripts/kvm-kmod/pagecache_boot.py')
        self.assertEqual(command[command.index('--blob') + 1], '/src/build/matrix-pair/core/lkl-core.bin')
        self.assertNotIn('--blob-kind', command)          # that flag belongs to core-k0.py
        self.assertIn(matrix.PAGECACHE_DRIVER, matrix.DRIVERS)
        plain = matrix.driver_command(dict(component='k0', tier='11', slot=4, variant='core-test'), Path('/src'), Path('/l'), 'r')
        self.assertEqual(plain[1], '/src/scripts/core-k0.py')
        self.assertIn('--blob-kind', plain)


class SubsetTests(unittest.TestCase):
    def plan(self):
        return matrix.component_plan(['k0', 'k0-pagecache'], [1, 4], False, 5, False, ('14', '11', '11.0'), 0)

    def test_smoke_selection_is_the_named_rows_spread_over_the_slots(self):
        ids = ['k0-pagecache-14', 'k0-pagecache-11', 'k0-pagecache-11.0', 'k0-11']
        rows = matrix.select_rows(self.plan(), ids, [1, 4])
        self.assertEqual(sorted(row['id'] for row in rows), sorted(ids))
        self.assertEqual([row['slot'] for row in rows], [1, 4, 1, 4])
        self.assertEqual({row['id']: row['variant'] for row in rows}['k0-11'], 'core-test')          # the control keeps the test blob
        self.assertEqual({row['variant'] for row in rows if row['component'] == 'k0-pagecache'}, {'core'})

    def test_unknown_duplicate_or_empty_selection_is_refused(self):
        for bad in (['nope'], ['k0-14', 'k0-14'], []):
            with self.assertRaises(ValueError):
                matrix.select_rows(self.plan(), bad, [1])

    def test_the_nightly_wrapper_refuses_a_subset(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location('nightly_subset_test', ROOT / 'scripts/run-nightly-matrix.py')
        nightly = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(nightly)
        with self.assertRaises(SystemExit):
            nightly.main(['--driver-sha', 'HEAD', '--pair-name', 'x', '--blob-pair', '/x', '--slots', '1', '--rows', 'k0-14'])


class DriverTests(unittest.TestCase):
    def setUp(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        self.dir = Path(tempfile.mkdtemp(dir=ROOT / 'build', prefix='pagecache-test-'))
        self.addCleanup(shutil.rmtree, self.dir, True)
        pair = self.dir / 'core'
        (pair / 'bundle/core/include').mkdir(parents=True)
        (pair / 'lkl-core.bin').write_bytes(b'blob')
        (pair / 'bundle/core/include/a.h').write_text('x')
        (pair / 'bundle/manifest.json').write_text(json.dumps(dict(
            blob_sha256=hashlib.sha256(b'blob').hexdigest(),
            files={'core/include/a.h': hashlib.sha256(b'x').hexdigest()})))
        self.blob = pair / 'lkl-core.bin'
        self.out = self.dir / 'out.jsonl'
        self.scripts = []

    def run_driver(self, fail_cycle=None, cycles=3):
        calls = []

        def fake(cmd, **kwargs):
            action = cmd[2]
            calls.append(cmd)
            script = cmd[-1] if action == 'run' else ''
            self.scripts.append(script)
            if action == 'run' and 'kldload' in script and 'cycle' in script:
                index = sum(1 for c in calls if c[2] == 'run' and 'kldload' in c[-1])
                ok = fail_cycle != index - 1
                guest = dict(exit_status=0 if ok else 1, timed_out=False, panic_detected=False)
                return subprocess.CompletedProcess(cmd, 0 if ok else 1, json.dumps(guest) + '\n', '')
            guest = dict(exit_status=0, timed_out=False, panic_detected=False)
            return subprocess.CompletedProcess(cmd, 0, json.dumps(guest) + '\n', '')

        with patch.object(pagecache_boot.subprocess, 'run', side_effect=fake):
            status = pagecache_boot.main(['--slot', '4', '--tier', '11', '--blob', str(self.blob), '--cycles', str(cycles),
                                          '--output', str(self.out)])
        records = [json.loads(line) for line in self.out.read_text().splitlines()]
        return status, records, calls

    def test_all_cycles_pass_is_the_only_qualified_summary(self):
        status, records, calls = self.run_driver()
        summary = [r for r in records if r.get('kind') == 'summary']
        self.assertEqual(status, 0)
        self.assertEqual(len(summary), 1)
        self.assertTrue(summary[0]['qualified'])
        self.assertEqual(summary[0]['cycles_completed'], 3)
        self.assertEqual(calls[0][2], 'up')

    def test_one_failed_cycle_fails_the_run_without_retry(self):
        status, records, calls = self.run_driver(fail_cycle=1)
        summary = [r for r in records if r.get('kind') == 'summary'][0]
        self.assertEqual(status, 1)
        self.assertFalse(summary['qualified'])
        self.assertEqual(summary['cycles_completed'], 1)
        self.assertEqual(sum(1 for c in calls if c[2] == 'run' and 'kldload' in c[-1]), 2)     # cycle 0 ok, cycle 1 failed, no cycle 2, no retry
        self.assertTrue(calls[-1][-1].startswith('rm -f '))                                    # the cache file is removed even after a failure

    def test_the_guest_cycle_script_enforces_the_preconditions_and_postconditions(self):
        script = pagecache_boot.CYCLE_SCRIPT.format(guest='/g', cache='/c', min_inactive=pagecache_boot.MIN_INACTIVE_PAGES, ram_mib=2048, cycle=0)
        self.assertTrue(script.startswith('set -eu'))                                          # an unset variable can never reach halt/unload
        for needle in ('v_inactive_count', 'test "$inact" -ge 262144', 'test $((free * 4096)) -lt $((2048 * 1048576))',
                       'test "$boot_rc" -eq 0', '"state\\":2', 'shmem_init ok'):
            self.assertIn(needle, script)

    def test_a_failed_boot_takes_the_ring_before_halt_and_unload(self):
        script = pagecache_boot.CYCLE_SCRIPT.format(guest='/g', cache='/c', min_inactive=pagecache_boot.MIN_INACTIVE_PAGES, ram_mib=2048, cycle=0)
        diag, halt, unload = script.index('DIAG_CAPTURE'), script.index('"$L" halt'), script.index('kldunload')
        self.assertLess(diag, halt)
        self.assertLess(diag, unload)
        for name in ('snapshot core', 'snapshot tasks', 'logs'):
            self.assertIn(name, script[diag - 200:halt])
        self.assertIn('[ "$boot_rc" -ne 0 ] || [ "$state_ok" -ne 1 ]', script[:halt])            # only a failed or DEAD boot pays for it
        check = subprocess.run(['sh', '-n'], input=script, capture_output=True, text=True)       # the generated guest script is valid sh
        self.assertEqual(check.returncode, 0, check.stderr)

    def test_k0_failure_takes_the_ring_before_the_unload(self):
        source = (ROOT / 'scripts/core-k0.py').read_text()
        start = source.index("'set -eu; cd /home/builder/lkl-kernel/kmod/lkl_loader; '")
        block = source[start:source.index("invoke('run', '--timeout', '120', '--', command)", start)]
        self.assertLess(block.index('DIAG_CAPTURE'), block.index('kldunload lkl_loader'))
        self.assertIn('"snapshot core" "snapshot tasks" "logs"', block)
        self.assertIn('exit "$k0rc"', block)                                                       # the failure status is preserved

    def test_a_bundle_of_another_blob_is_refused(self):
        (self.blob).write_bytes(b'other')
        with self.assertRaises(SystemExit):
            pagecache_boot.main(['--blob', str(self.blob), '--output', str(self.out)])


if __name__ == '__main__':
    unittest.main()
