#!/usr/bin/env python3
"""Exercise the CLI and shared protocol before running a native guest kmod."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'tools/lkl-ifacetest/lkl-ifacetest.c'


class IfaceTestHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.directory.name) / 'lkl-ifacetest'
        cls.build = subprocess.run(
            [os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
             '-O2', '-pthread', str(SOURCE),
             str(SOURCE.with_name('iface_hook_trigger.c')), '-o', str(cls.binary)],
            capture_output=True, text=True, check=False,
        )
        if cls.build.returncode != 0:
            raise AssertionError(cls.build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def call(self, *args):
        return subprocess.run([str(self.binary), *args], capture_output=True,
                              text=True, check=False, timeout=15)

    def test_inventory_names_and_categories(self):
        inventory = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())
        runnable = set(inventory['runnable_ids'])
        result = self.call('list')
        self.assertEqual(result.returncode, 0, result.stderr)
        records = [line.split('\t') for line in result.stdout.splitlines()]
        self.assertEqual(len(records), len(runnable))
        self.assertEqual({row[0] for row in records},
                         runnable)
        self.assertEqual({row[1] for row in records},
                         {entry['short_name'] for entry in inventory['entries']
                          if entry['id'] in runnable})
        category = self.call('list', '--category', 'kimports')
        self.assertEqual(category.returncode, 0, category.stderr)
        expected = {f"{entry['id']}\t{entry['short_name']}\tkimports"
                    for entry in inventory['entries']
                    if entry['category'] == 'kimports' and entry['id'] in runnable}
        self.assertEqual(set(category.stdout.splitlines()), expected)
        self.assertEqual(len(category.stdout.splitlines()), len(expected))

    def test_mock_abi_jsonl_id_and_short_name(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'copy.jsonl'
            result = self.call('--mock', '--tier', 'host', '--jsonl', str(output),
                               'run', 'kimports.copyin')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertFalse(result.stdout)
            record = json.loads(output.read_text())
            self.assertEqual(record['inventory_id'], 'kimports.copyin')
            self.assertEqual(record['short_name'], 'kimports.copyin')
            self.assertEqual(record['tier'], 'host')
            self.assertEqual(record['backend'], 'mock')
            self.assertEqual(record['status'], 'pass')
            self.assertTrue(record['qualified'])
            self.assertEqual(record['exit_status'], 0)
            self.assertEqual(record['checks'], 2)
            self.assertEqual(record['child_exit_status'], 0)
            self.assertEqual(record['child_signal'], 0)
            self.assertEqual(record['protocol_version'], 2)
            self.assertEqual(record['token'], 0)
            self.assertEqual(record['gate_stage'], 0)
            short = self.call('--mock', 'run', record['short_name'])
            self.assertEqual(short.returncode, 0, short.stderr)
            self.assertEqual(json.loads(short.stdout)['inventory_id'], record['inventory_id'])

    def test_offset_and_inline_examples_have_mock_coverage(self):
        inventory = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())
        examples = ['kabi.offset.thread.td_frame',
                    'inline.core.host.host_internal.h.assembly.0df39ef7e942']
        for name in examples:
            with self.subTest(name=name):
                expected = next(entry for entry in inventory['entries'] if entry['id'] == name)
                result = self.call('--mock', 'run', expected['short_name'])
                self.assertEqual(result.returncode, 0, result.stderr)
                record = json.loads(result.stdout)
                self.assertEqual(record['inventory_id'], name)
                self.assertEqual(record['short_name'], expected['short_name'])
                self.assertEqual(record['status'], 'pass')

    def test_native_only_cases_are_not_falsely_qualified_by_mock(self):
        result = self.call('--mock', 'run', 'kimports.vmspace_exec')
        self.assertEqual(result.returncode, 1)
        record = json.loads(result.stdout)
        self.assertEqual(record['status'], 'NOT_IMPLEMENTED')
        self.assertFalse(record['qualified'])
        self.assertEqual(record['exit_status'], 1)
        self.assertEqual(record['observed_errno'], 95)  # EOPNOTSUPP on host

    def test_affinity_cases_require_real_native_execution(self):
        inventory = json.loads((ROOT / 'artifacts/bsd-interface-inventory.json').read_text())
        entries = {entry['id']: entry for entry in inventory['entries']}
        for name in ('kimports.cpuset_setthread', 'loader.cpuset_setthread'):
            with self.subTest(name=name):
                self.assertIn(name, inventory['runnable_ids'])
                self.assertTrue(entries[name]['native_binding_required'])
                result = self.call('--mock', 'run', name)
                self.assertEqual(result.returncode, 1, result.stderr)
                record = json.loads(result.stdout)
                self.assertEqual(record['status'], 'NOT_IMPLEMENTED')
                self.assertFalse(record['qualified'])

    def test_existing_evidence_is_not_overwritten(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'existing.jsonl'
            output.write_text('failed attempt retained\n')
            result = self.call('--mock', '--jsonl', str(output),
                               'run', 'kimports.copyin')
            self.assertEqual(result.returncode, 2)
            self.assertEqual(output.read_text(), 'failed attempt retained\n')

    def test_hook_mock_is_not_native_qualification(self):
        result = self.call('--mock', 'run', 'hook.sysent.sy_call')
        self.assertEqual(result.returncode, 1)
        record = json.loads(result.stdout)
        self.assertEqual(record['status'], 'NOT_IMPLEMENTED')
        self.assertFalse(record['qualified'])
        self.assertEqual(record['failed_checks'], 1)

    def test_fixture_gate_is_native_only(self):
        result = self.call('--mock', '--gate-stage', '2', 'run', 'kimports.copyin')
        self.assertEqual(result.returncode, 2)

    def test_invalid_id_and_precondition_exits(self):
        missing = self.call('--mock', 'run', 'kimports.not_a_real_function')
        self.assertEqual(missing.returncode, 2)
        self.assertIn('unknown inventory ID', missing.stderr)
        invalid = self.call('--mock', '--timeout-ms', '0', 'run', 'kimports.copyin')
        self.assertEqual(invalid.returncode, 2)
        absent_device = self.call('--device', '/dev/not-an-ifacetest',
                                  'run', 'kimports.copyin')
        self.assertEqual(absent_device.returncode, 2)


if __name__ == '__main__':
    unittest.main()
