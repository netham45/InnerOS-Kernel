#!/usr/bin/env python3
"""Host test of ps5/rearm.py (the launcher's single re-arm command): argument construction for loader_run, the safety refusals, exit-code mapping, the read-only --check.
The console is never contacted: loader_run.main and console.Client are replaced."""
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import console  # noqa: E402
import loader_run  # noqa: E402
import rearm  # noqa: E402

KNOBS = list(rearm.REQUIRED_KNOBS) + ['PHASE3_CORE_MODE']
ELF_SHA = 'ab' * 32


def write_receipt(directory, knobs=KNOBS, name='receipt.json'):
    path = Path(directory) / name
    path.write_text(json.dumps({'knobs': knobs, 'elf_sha256': ELF_SHA}))
    return path


class RearmHost(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        self.blob = self.dir / 'blob.bin'
        self.blob.write_bytes(b'blob')
        self.receipt = write_receipt(self.dir)

    def run_main(self, argv, fake_main=None):
        calls = []

        def default_main(a):
            calls.append(list(a))
            return 0
        out = io.StringIO()
        with mock.patch.object(rearm.loader_run, 'main', fake_main or default_main), contextlib.redirect_stdout(out):
            code = rearm.main(argv)
        return code, out.getvalue().strip().splitlines(), calls

    def test_dry_run_is_the_default_and_never_launches(self):
        code, lines, calls = self.run_main(['--blob', str(self.blob), '--receipt', str(self.receipt)])
        self.assertEqual(code, 0)
        self.assertTrue(lines[-1].startswith('rearm: dry-run ok blob='))
        self.assertEqual(len(calls), 1)
        self.assertNotIn('--launch', calls[0])
        self.assertNotIn('--confirm-launch', calls[0])

    def test_launch_builds_the_resident_loader_step(self):
        code, lines, calls = self.run_main(['--blob', str(self.blob), '--receipt', str(self.receipt), '--launch', '--label', 'rearm-x'])
        self.assertEqual(code, 0)
        self.assertRegex(lines[-1], r'^rearm: ok blob=[0-9a-f]{8} prepared=1 label=rearm-x$')
        argv = calls[0]
        self.assertIn('--continue-session', argv)                    # the resident loader only: never a new loader launch
        self.assertIn('--more', argv)                                # and it must stay resident for the next re-arm
        self.assertEqual(argv[argv.index('--session') + 1], 'core:2:prepare=1')
        self.assertEqual(argv[argv.index('--confirm-launch') + 1], ELF_SHA[:16])
        self.assertEqual(argv[argv.index('--collector') + 1], 'ack')
        self.assertNotIn('end', argv)                                # never ends the session loop
        self.assertIn('--launch', argv)

    def test_refusals_before_loader_run_is_called(self):
        # a step without prepare=1 is not a re-arm
        code, lines, calls = self.run_main(['--blob', str(self.blob), '--receipt', str(self.receipt), '--spec', 'core:2'])
        self.assertEqual((code, calls), (loader_run.EXIT_GATE, []))
        self.assertTrue(lines[-1].startswith('rearm: FAIL'))
        # a loader build without the pmap fix (or without the loop/reinit knobs)
        weak = write_receipt(self.dir, knobs=[k for k in KNOBS if k != 'PHASE3_SYNC_PMAP'], name='weak.json')
        code, lines, calls = self.run_main(['--blob', str(self.blob), '--receipt', str(weak), '--launch'])
        self.assertEqual((code, calls), (loader_run.EXIT_GATE, []))
        self.assertIn('PHASE3_SYNC_PMAP', lines[-1])
        # unreadable blob
        code, lines, calls = self.run_main(['--blob', str(self.dir / 'missing'), '--receipt', str(self.receipt), '--launch'])
        self.assertEqual((code, calls), (loader_run.EXIT_GATE, []))
        # unreadable receipt
        bad = self.dir / 'bad.json'
        bad.write_text('{')
        code, lines, calls = self.run_main(['--blob', str(self.blob), '--receipt', str(bad), '--launch'])
        self.assertEqual((code, calls), (loader_run.EXIT_GATE, []))

    def test_loader_run_exit_codes_are_reported_not_hidden(self):
        for exit_code, label in ((loader_run.EXIT_GATE, 'refused'), (loader_run.EXIT_UPLOAD, 'upload failed'), (loader_run.EXIT_LOADER, 'loader/collector failure'),
                                 (loader_run.EXIT_KILLED, 'loader killed or timed out'), (loader_run.EXIT_DIRTY, 'console not clean')):
            code, lines, _ = self.run_main(['--blob', str(self.blob), '--receipt', str(self.receipt), '--launch'], fake_main=lambda a, c=exit_code: c)
            self.assertEqual(code, exit_code)
            self.assertEqual(lines[-1], f'rearm: FAIL {label} (exit {exit_code})')

    def test_default_receipt_is_the_newest_build_with_every_knob(self):
        build = self.dir / 'build'
        for name, knobs in (('ps5loader-session-loop-old', KNOBS), ('ps5loader-session-loop-nofix', [k for k in KNOBS if k != 'PHASE3_SYNC_PMAP']), ('ps5loader-session-loop-new', KNOBS)):
            (build / name).mkdir(parents=True)
            write_receipt(build / name, knobs)
        import os
        os.utime(build / 'ps5loader-session-loop-old/receipt.json', (1, 1))
        os.utime(build / 'ps5loader-session-loop-new/receipt.json', (5, 5))
        os.utime(build / 'ps5loader-session-loop-nofix/receipt.json', (9, 9))            # newest, but without the fix: skipped
        with mock.patch.object(rearm, 'ROOT', self.dir):
            self.assertEqual(rearm.default_receipt(), build / 'ps5loader-session-loop-new/receipt.json')
        with mock.patch.object(rearm, 'ROOT', self.dir / 'nowhere'):
            self.assertIsNone(rearm.default_receipt())

    def test_check_is_read_only_and_reports_the_baseline(self):
        class Ok:
            def idle_check(self, loader_resident=0):
                assert loader_resident == 1
                return {}

        class Busy:
            def idle_check(self, loader_resident=0):
                raise console.ConsoleError('idle check: payload/loader-like processes differ (an app is running)')
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(rearm.check(None, client_factory=Ok), 0)
            self.assertEqual(rearm.check(None, client_factory=Busy), loader_run.EXIT_GATE)
        lines = out.getvalue().strip().splitlines()
        self.assertEqual(lines[0], 'rearm: check ok idle=1 resident-loader=1')
        self.assertTrue(lines[1].startswith('rearm: check FAIL idle check:'))

    def test_loader_run_offline_gates_accept_the_generated_argv(self):
        """The real loader_run.parse accepts exactly the argument vector rearm builds (no console contact)."""
        code, _lines, calls = self.run_main(['--blob', str(self.blob), '--receipt', str(self.receipt), '--launch'])
        args = loader_run.parse(calls[0])
        self.assertTrue(args.continue_session and args.more and args.launch and args.session == 'core:2:prepare=1' and args.collector == 'ack')


if __name__ == '__main__':
    unittest.main()
