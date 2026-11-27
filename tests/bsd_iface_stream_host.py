#!/usr/bin/env python3
"""Exercise real native CLI + TCP collector; prior records survive a killed suite."""
import importlib.util
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
from unittest import mock
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools/lkl-ifacetest'
spec = importlib.util.spec_from_file_location('iface_collector', TOOLS / 'iface_collector.py')
collector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collector)
runner_spec = importlib.util.spec_from_file_location('iface_runner', TOOLS / 'iface_runner.py')
runner = importlib.util.module_from_spec(runner_spec)
runner_spec.loader.exec_module(runner)


class StreamCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix='iface-stream-host-')
        cls.cli = str(Path(cls.temp.name) / 'lkl-ifacetest')
        result = subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-pthread',
                                 str(TOOLS / 'lkl-ifacetest.c'), str(TOOLS / 'iface_hook_trigger.c'),
                                 '-o', cls.cli], capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def setUp(self):
        self.temp_run = tempfile.TemporaryDirectory(prefix='iface-stream-run-')
        self.root = Path(self.temp_run.name)
        evidence = self.root / 'host'
        evidence.mkdir()
        self.server = collector.Server(('127.0.0.1', 0), evidence)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=10)
        self.temp_run.cleanup()

    def command(self, run, *ids):
        return [sys.executable, str(TOOLS / 'iface_runner.py'), '--cli', self.cli,
                '--target', 'freebsd', '--firmware', '14.4', '--tier', '14.4',
                '--collector', f'127.0.0.1:{self.server.server_address[1]}',
                '--output', str(self.root / ('local-' + run)), '--run-id', run, '--mock',
                *(part for ident in ids for part in ('--id', ident))]

    def test_mid_suite_kill_keeps_first_result(self):
        observed = threading.Event()
        original = collector.accept

        def signal_after_durable(root, record, sequences):
            ack = original(root, record, sequences)
            if record.get('kind') == 'RESULT' and record.get('seq') == 1:
                observed.set()
                self.assertTrue(Path(ack['path']).is_file())
            return ack

        collector.accept = signal_after_durable
        try:
            child = subprocess.Popen(self.command('kill-case', 'kimports.copyin',
                                                  'kabi.offset.thread.td_frame'),
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertTrue(observed.wait(30), 'first result was not committed')
            child.kill()
            child.communicate(timeout=10)
            self.assertEqual(child.returncode, -signal.SIGKILL)
            prior = self.root / 'host/kill-case/000001-RESULT.json'
            self.assertEqual(json.loads(prior.read_text())['status'], 'pass')
            self.assertEqual(json.loads((self.root / 'host/kill-case/000000-BEGIN.json').read_text())['inventory_id'],
                             'kimports.copyin')
        finally:
            collector.accept = original

    def test_unbound_id_counts_failure(self):
        executed = subprocess.run(self.command('unbound-case', 'kimports.mtx_lock_flags_'),
                                  capture_output=True, text=True, timeout=30)
        self.assertEqual(executed.returncode, 1, executed.stderr)
        record = json.loads((self.root / 'host/unbound-case/000001-RESULT.json').read_text())
        self.assertEqual(record['status'], 'NOT_IMPLEMENTED')
        self.assertFalse(record['qualified'])
        self.assertEqual(record['exit_status'], 1)
        self.assertEqual(record['target'], 'freebsd')
        self.assertEqual(record['firmware'], '14.4')
        self.assertEqual(record['build_target'], 'freebsd')
        self.assertIsInstance(record['elapsed_ns'], int)
        self.assertRaises(collector.CollectorError, collector.accept, self.root / 'host',
                          dict(record, run_id='bad-result', seq=1, qualified=True, exit_status=0), {})
        for status in ('STATIC_ONLY', 'FORBIDDEN'):
            self.assertRaises(collector.CollectorError, collector.accept, self.root / 'host',
                              dict(record, run_id='native-proof-gate', seq=1, status=status,
                                   checks=0, failed_checks=0, qualified=False, exit_status=0), {})

    def test_guest_staging_requires_verified_blob_and_loader_before_cases(self):
        expected = '1' * 64
        receipt = dict(kind='stage', blob_sha256=expected, loader_sha256='2' * 64,
                       exit_status=0)
        with mock.patch.dict(os.environ, {'IFACE_GUEST_BLOB_SHA256': expected}):
            with mock.patch.object(runner.subprocess, 'run',
                                   return_value=subprocess.CompletedProcess([], 0, json.dumps(receipt), '')) as run:
                runner.stage_native_guest('guest-proxy', self.root)
                run.assert_called_once_with(['guest-proxy', '--stage'],
                                            capture_output=True, text=True, timeout=210)
            self.assertEqual(json.loads((self.root / 'stage-receipt.json').read_text()), receipt)
            with mock.patch.object(runner.subprocess, 'run',
                                   return_value=subprocess.CompletedProcess([], 255, '', 'blob absent')):
                with self.assertRaisesRegex(ValueError, 'blob absent'):
                    runner.stage_native_guest('guest-proxy', self.root)
            failure = json.loads((self.root / 'stage-failure.json').read_text())
            self.assertEqual((failure['exit_status'], failure['stderr']), (255, 'blob absent'))

    def test_result_must_follow_matching_begin(self):
        base = dict(run_id='misordered', inventory_id='kimports.copyin',
                    target='freebsd', firmware='11.4')
        collector.accept(self.root / 'host', dict(base, seq=0, kind='BEGIN'), {})
        result = dict(base, seq=1, kind='RESULT', status='pass',
                      checks=2, failed_checks=0, qualified=True, exit_status=0)
        self.assertRaises(collector.CollectorError, collector.accept,
                          self.root / 'host', dict(result, inventory_id='other'), {})


if __name__ == '__main__':
    unittest.main()
