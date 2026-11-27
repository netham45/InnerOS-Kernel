#!/usr/bin/env python3
"""Host test for scripts/core-smoke.py's VM ownership: however a run ends (qualified, a failing step, an exception, Ctrl-C, SIGTERM) the VM is brought down and the slot
reset, in that order, on the run's own slot and host; a teardown error never replaces the run's status; a run that never parsed its arguments touches no VM."""
import importlib.util
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_smoke_under_test', ROOT / 'scripts/core-smoke.py')
smoke = importlib.util.module_from_spec(spec)
spec.loader.exec_module(smoke)


class Fake:
    """A Qualification stand-in: execute() runs `behaviour` after setting args like the real one does after parsing."""
    def __init__(self, directory, behaviour, parsed=True):
        self.behaviour = behaviour
        self.parsed = parsed
        self.directory = directory

    def execute(self, callback):
        if self.parsed:
            self.args = SimpleNamespace(slot=4, host='kvmhost', tier='14', output=Path(self.directory) / 'smoke.jsonl')
        return self.behaviour()


class Recorder:
    def __init__(self, fail=False):
        self.calls = []
        self.fail = fail

    def __call__(self, command, **kwargs):
        self.calls.append(command)
        if self.fail:
            raise subprocess.TimeoutExpired(command, 1)
        return subprocess.CompletedProcess(command, 0, '', '')


class SmokeVmOwnership(unittest.TestCase):
    def run_case(self, behaviour, parsed=True, fail_teardown=False):
        recorder = Recorder(fail_teardown)
        with tempfile.TemporaryDirectory() as directory:
            fake = Fake(directory, behaviour, parsed)
            outcome = None
            with patch.object(smoke.subprocess, 'run', recorder):
                try:
                    outcome = ('returned', smoke.run_guarded(fake, None))
                except BaseException as error:           # noqa: BLE001 - the test asserts on exactly what propagates
                    outcome = ('raised', type(error), getattr(error, 'code', None))
            ledger = Path(directory) / 'smoke.jsonl'
            records = [json.loads(line) for line in ledger.read_text().splitlines()] if ledger.exists() else []
        return outcome, recorder.calls, records

    def assert_torn_down(self, calls, records):
        actions = [command[2] for command in calls]
        self.assertEqual(actions, ['down', 'reset'])
        for command in calls:
            self.assertEqual(command[command.index('--slot') + 1], '4')
            self.assertEqual(command[command.index('--host') + 1], 'kvmhost')
        self.assertEqual([record['action'] for record in records], ['down', 'reset'])

    def test_failing_step_exit_status_is_kept_and_vm_torn_down(self):
        outcome, calls, records = self.run_case(lambda: 1)           # execute() returns 1 when a step failed
        self.assertEqual(outcome, ('returned', 1))
        self.assert_torn_down(calls, records)

    def test_qualified_run_is_torn_down_too(self):
        outcome, calls, records = self.run_case(lambda: 0)
        self.assertEqual(outcome, ('returned', 0))
        self.assert_torn_down(calls, records)

    def test_exception_propagates_after_teardown(self):
        def boom():
            raise RuntimeError('step blew up')
        outcome, calls, records = self.run_case(boom)
        self.assertEqual(outcome[:2], ('raised', RuntimeError))
        self.assert_torn_down(calls, records)

    def test_ctrl_c_tears_down(self):
        def interrupted():
            raise KeyboardInterrupt
        outcome, calls, records = self.run_case(interrupted)
        self.assertEqual(outcome[:2], ('raised', KeyboardInterrupt))
        self.assert_torn_down(calls, records)

    def test_sigterm_and_sighup_tear_down(self):
        for number in (signal.SIGTERM, signal.SIGHUP):
            with self.subTest(signal=number):
                before = signal.getsignal(number)
                outcome, calls, records = self.run_case(lambda number=number: os.kill(os.getpid(), number))
                self.assertEqual(outcome, ('raised', SystemExit, 128 + number))
                self.assert_torn_down(calls, records)
                self.assertEqual(signal.getsignal(number), before)           # the handlers are restored

    def test_teardown_error_never_replaces_the_run_status(self):
        outcome, calls, records = self.run_case(lambda: 1, fail_teardown=True)
        self.assertEqual(outcome, ('returned', 1))
        self.assertEqual([command[2] for command in calls], ['down', 'reset'])      # both attempted
        self.assertTrue(all(record['exit_status'] is None for record in records))

    def test_no_arguments_no_vm_touched(self):
        outcome, calls, records = self.run_case(lambda: 2, parsed=False)
        self.assertEqual(outcome, ('returned', 2))
        self.assertEqual(calls, [])

    def test_main_runs_under_the_guard(self):
        source = (ROOT / 'scripts/core-smoke.py').read_text()
        self.assertIn('return run_guarded(q, lambda value: smoke(value))', source)
        self.assertEqual(source.count('q.execute('), 1)                 # only inside run_guarded


if __name__ == '__main__':
    unittest.main()
