#!/usr/bin/env python3
"""Host-only drain model and CLI verdict regression; no Native qualification."""
import errno
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ISOLATION = ROOT / 'kmod/lkl_ifacetest/iface_isolation.c'


class IfaceDrainHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.directory.name) / 'iface-drain-host'
        command = [os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra',
                   '-Werror', '-pthread', str(ROOT / 'tests/bsd_iface_drain_host.c'),
                   str(ROOT / 'tools/lkl-ifacetest/iface_hook_trigger.c'),
                   '-o', str(cls.binary)]
        result = subprocess.run(command, capture_output=True, text=True,
                                check=False, timeout=60)
        if result.returncode != 0:
            cls.directory.cleanup()
            raise AssertionError(result.stdout + result.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def test_owned_token_and_child_drain_state_machine(self):
        result = subprocess.run([str(self.binary)], capture_output=True,
                                text=True, check=False, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('9 host-only', result.stdout)

    def test_stuck_job_fails_run_and_names_unexecuted_remainder(self):
        result = subprocess.run([str(self.binary), '--cli-stuck'],
                                capture_output=True, text=True,
                                check=False, timeout=10)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(len(rows), 1, 'No subsequent case may be admitted')
        row = rows[0]
        self.assertEqual(row['status'], 'fail')
        self.assertFalse(row['qualified'])
        self.assertEqual(row['exit_status'], 1)
        self.assertEqual(row['drain_status'], 'not_drained')
        self.assertEqual(row['drain_errno'], errno.ETIMEDOUT)
        self.assertEqual(row['token'], 77)
        self.assertIn(row['inventory_id'], result.stderr)
        self.assertIn('drain not proved within 25 ms', result.stderr)
        inventory = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())
        self.assertIn('not_executed=' + str(len(inventory['runnable_ids']) - 1),
                      result.stderr)
        self.assertNotIn('Device busy', result.stderr)

    def test_native_timeout_handoff_keeps_old_worker_pinned(self):
        source = ISOLATION.read_text()
        self.assertIn('if (curproc != isolation_supervisor)\n            break;',
                      source, 'retired supervisor must not accept a later job')
        self.assertIn('if (isolation_job == job)\n            isolation_job = NULL;',
                      source, 'old retirement must not erase successor admission')
        self.assertIn('if (isolation_job != NULL || !LIST_EMPTY(&isolation_vectors) ||\n'
                      '        !LIST_EMPTY(&isolation_orphans))',
                      source, 'module must remain pinned while an orphan works')
        self.assertIn('KASSERT(orphan->job == NULL,', source,
                      'orphan cannot be reaped before native retirement')
        submit = source[source.index('static int\nisolation_submit('):
                        source.index('\nint\niface_isolation_run_stopped(')]
        self.assertLess(submit.index('isolation_replace(job)'),
                        submit.rindex('isolation_job_release(job)'),
                        'ioctl must not drop its job reference before handoff')


if __name__ == '__main__':
    unittest.main()
