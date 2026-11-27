#!/usr/bin/env python3
"""Unprivileged security-driver protocol/lifecycle regressions; no enforcement claim.

Run: python3 tests/parity_security_host.py
Every process, credential transition, policy interface and sysctl write is mocked.
Temporary ordinary files model readback only; no privileged syscalls are executed.
The real C helper is deliberately neither built nor launched by this host test.
"""
import argparse
import contextlib
import importlib.util
import io
from pathlib import Path
import signal
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location('parity_security', ROOT / 'fixtures/guest-checks/parity-security.py')
DRIVER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DRIVER)


def transcript(names=('parity_apparmor', 'parity_landlock', 'parity_yama')):
    return ''.join('GUESTCHK %s PASS\n' % n for n in names) + 'GUESTCHK_DONE total=%d fail=0\n' % len(names)


class Protocol(unittest.TestCase):
    def setUp(self):
        self.expected = tuple('parity_' + name for name in DRIVER.DEFAULT_CASES)
        self.good = transcript(self.expected)

    def reject(self, text, **kwargs):
        with self.assertRaises(DRIVER.Failure):
            DRIVER.parse_results(text, self.expected, **kwargs)

    def test_complete_default_and_explicit_safesetid(self):
        self.assertEqual(set(DRIVER.parse_results(self.good, self.expected)), set(self.expected))
        self.assertEqual(DRIVER.parse_results(transcript(('parity_safesetid',)), ('parity_safesetid',)),
                         {'parity_safesetid': 'PASS'})
        self.reject(transcript(('parity_safesetid',)))
        with self.assertRaises(DRIVER.Failure):
            DRIVER.parse_results(self.good, ('parity_safesetid',))

    def test_missing_duplicate_unexpected_and_after_summary(self):
        for text in ('', self.good.replace('GUESTCHK parity_yama PASS\n', ''),
                     self.good.replace('GUESTCHK_DONE total=3 fail=0\n', ''),
                     'GUESTCHK parity_yama PASS\n' + self.good,
                     self.good + 'GUESTCHK parity_yama PASS\n',
                     self.good + 'GUESTCHK_DONE total=3 fail=0\n',
                     self.good.replace('parity_yama', 'parity_unknown')):
            with self.subTest(text=text):
                self.reject(text)

    def test_nonzero_failure_error_and_timeout_never_pass(self):
        self.reject(self.good, returncode=1)
        self.reject(self.good, returncode=-signal.SIGKILL)
        self.reject(self.good, stderr='helper error')
        for text in (self.good.replace('parity_yama PASS', 'parity_yama FAIL'),
                     self.good.replace('fail=0', 'fail=1'),
                     self.good.replace('parity_yama PASS', 'parity_yama PASS ERROR'),
                     self.good.replace('parity_yama PASS', 'parity_yama PASS skipped'),
                     'ERROR helper missing\n' + self.good, 'Traceback boom\n' + self.good,
                     'timeout waiting for helper\n' + self.good,
                     self.good.replace('total=3', 'total=2'),
                     self.good.replace('parity_yama PASS', 'parity_yama SKIP')):
            with self.subTest(text=text):
                self.reject(text)

    def test_case_selection_requires_exact_inventory(self):
        for cases in ('', 'apparmor,apparmor', 'landlock,unknown', 'apparmor,'):
            with self.subTest(cases=cases), self.assertRaises(DRIVER.Failure):
                DRIVER.selected_cases(argparse.Namespace(cases=cases))
        self.assertEqual(DRIVER.selected_cases(argparse.Namespace(cases='landlock')), ('landlock',))
        self.assertEqual(DRIVER.selected_cases(argparse.Namespace(cases='safesetid')), ('safesetid',))


    def test_verdict_cli_requires_real_exit_status(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'transcript'
            path.write_text(self.good)
            for status, expected in ((None, 1), (1, 1), (0, 0)):
                argv = ['parity-security.py', '--verdict', str(path)]
                if status is not None:
                    argv.extend(['--exit-status', str(status)])
                with self.subTest(status=status), patch.object(DRIVER, 'guard') as guard, \
                        patch('sys.argv', argv), contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(DRIVER.main(), expected)
                guard.assert_not_called()


    def test_skip_markers_fail_but_parser_skip_cache_argument_is_not_coverage(self):
        names = ('parity_apparmor', 'parity_landlock', 'parity_yama')
        good = transcript(names)
        for text in (
                good.replace('parity_landlock PASS', 'parity_landlock PASS SKIP missing feature'),
                'SKIP missing feature\n' + good,
                good + 'skipping missing feature\n'):
            with self.subTest(text=text), self.assertRaises(DRIVER.Failure):
                DRIVER.parse_results(text, names)
        DRIVER.parse_results('SECURITY_COMMAND {"argv":["apparmor_parser","--skip-cache"]}\n' + good, names)


class Commands(unittest.TestCase):
    def run_mock(self, proc, **kwargs):
        with patch.object(DRIVER.subprocess, 'Popen', return_value=proc) as launch, \
                contextlib.redirect_stdout(io.StringIO()):
            result = DRIVER.command(['/not/executed'], **kwargs)
        return result, launch.call_args.kwargs

    def test_nonzero_and_missing_helper_protocol_fail(self):
        for code, out, err in ((127, '', 'missing helper'), (0, '', ''),
                               (0, transcript(('landlock',)), 'error'),
                               (1, transcript(('landlock',)), '')):
            proc = Mock(returncode=code)
            proc.communicate.return_value = (out, err)
            with self.subTest(code=code, out=out), self.assertRaises(DRIVER.Failure):
                self.run_mock(proc, protocol='landlock')

    def test_ordinary_user_credential_options_and_group_timeout(self):
        proc = Mock(returncode=0)
        proc.communicate.return_value = (transcript(('apparmor',)), '')
        _, options = self.run_mock(proc, protocol='apparmor', uid=61100, gid=61100)
        self.assertEqual((options['user'], options['group'], options['extra_groups']), (61100, 61100, ()))
        self.assertTrue(options['start_new_session'])
        proc = Mock(pid=4444, returncode=None)
        proc.communicate.side_effect = [subprocess.TimeoutExpired('mock', 20), ('', '')]
        with patch.object(DRIVER.os, 'killpg') as kill, self.assertRaises(subprocess.TimeoutExpired):
            self.run_mock(proc)
        kill.assert_called_once_with(4444, signal.SIGKILL)
        self.assertEqual(proc.communicate.call_count, 2)

    def test_zero_exit_error_is_not_success(self):
        proc = Mock(returncode=0)
        proc.communicate.return_value = ('ERROR parser did not load profile', '')
        with self.assertRaises(DRIVER.Failure):
            self.run_mock(proc)
        for marker in ('SKIP missing feature', 'skipping unavailable feature'):
            proc.communicate.return_value = (marker, '')
            with self.subTest(marker=marker), self.assertRaises(DRIVER.Failure):
                self.run_mock(proc)

    def test_exception_after_reap_does_not_signal_reusable_group(self):
        proc = Mock(pid=4444, returncode=0)
        proc.communicate.side_effect = [UnicodeError('bad output'), ('', '')]
        with patch.object(DRIVER.os, 'killpg') as kill, self.assertRaises(UnicodeError):
            self.run_mock(proc)
        kill.assert_not_called()


    def test_missing_helper_spawn_is_an_error(self):
        with patch.object(DRIVER.subprocess, 'Popen', side_effect=FileNotFoundError('helper missing')), \
                self.assertRaises(FileNotFoundError):
            DRIVER.command(['/not/executed'])


class PolicyLifecycle(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        (self.root / 'safesetid').mkdir()
        self.paths = {k: self.root / 'safesetid' / (k + '_allowlist_policy') for k in ('uid', 'gid')}
        for path in self.paths.values():
            path.write_bytes(b'')
        (self.root / 'lsm').write_text('capability,landlock,yama,apparmor,safesetid\n')
        self.yama = self.root / 'ptrace_scope'
        self.yama.write_bytes(b'0\n')
        self.writes = []
        self.addCleanup(patch.stopall)
        patch.object(DRIVER, 'SECURITY', self.root).start()
        patch.object(DRIVER, 'YAMA', self.yama).start()
        patch.object(DRIVER, 'write_once', side_effect=self.write).start()

    def write(self, path, data):
        self.writes.append((path, data))
        # Model the documented C-string policy parser, not a real kernel policy.
        path.write_bytes(b'' if data == b'\0' else data)

    def test_yama_strengthens_and_restores_after_probe_failure(self):
        with self.assertRaisesRegex(RuntimeError, 'probe failed'):
            with DRIVER.yama_policy():
                self.assertEqual(self.yama.read_bytes(), b'1\n')
                raise RuntimeError('probe failed')
        self.assertEqual(self.yama.read_bytes(), b'0\n')
        self.assertEqual([data for _, data in self.writes], [b'1\n', b'0\n'])

    def test_yama_never_relaxes_and_refuses_external_change(self):
        for value in (b'2\n', b'3\n'):
            self.yama.write_bytes(value)
            with self.assertRaises(DRIVER.Failure), DRIVER.yama_policy():
                self.fail('must not yield under stricter Yama policy')
        self.assertEqual(self.writes, [])
        self.yama.write_bytes(b'1\n')
        with self.assertRaises(DRIVER.Failure):
            with DRIVER.yama_policy():
                self.yama.write_bytes(b'2\n')
        self.assertEqual(self.yama.read_bytes(), b'2\n')
        self.assertEqual(self.writes, [])

    def test_safesetid_refuses_inactive_or_existing_policy(self):
        (self.root / 'lsm').write_text('landlock,yama,apparmor\n')
        with self.assertRaises(DRIVER.Failure), DRIVER.safesetid_policy('uid', 61100, 61101):
            self.fail('must not yield for inactive SafeSetID')
        (self.root / 'lsm').write_text('safesetid\n')
        for kind in ('uid', 'gid'):
            self.paths[kind].write_bytes(b'10:11\n')
            with self.assertRaises(DRIVER.Failure), DRIVER.safesetid_policy('uid', 61100, 61101):
                self.fail('must not yield over existing policy')
            self.paths[kind].write_bytes(b'')
        self.assertEqual(self.writes, [])

    def test_safesetid_restores_owned_state_on_error_only(self):
        for kind in ('uid', 'gid'):
            with self.assertRaisesRegex(RuntimeError, 'operation failed'):
                with DRIVER.safesetid_policy(kind, 61100, 61101):
                    self.assertEqual(self.paths[kind].read_bytes(), b'61100:61101\n61101:61101\n')
                    raise RuntimeError('operation failed')
            self.assertEqual(self.paths[kind].read_bytes(), b'')
        self.assertEqual([data for _, data in self.writes],
                         [b'61100:61101\n61101:61101\n', b'\0'] * 2)
        self.writes.clear()
        with self.assertRaises(DRIVER.Failure):
            with DRIVER.safesetid_policy('uid', 61100, 61101):
                self.paths['uid'].write_bytes(b'999:999\n')
        self.assertEqual(self.paths['uid'].read_bytes(), b'999:999\n')
        self.assertEqual(len(self.writes), 1)

    def test_safesetid_control_allow_deny_and_restored_control(self):
        fixture = object.__new__(DRIVER.Fixture)
        fixture.args = argparse.Namespace(uid=61100, gid=61100)
        fixture.probe = Mock()
        fixture.safesetid()
        for kind in ('uid', 'gid'):
            calls = [call.args for call in fixture.probe.call_args_list if call.args[1] == kind]
            self.assertEqual(calls, [('transition', kind, 61100, 61101, 'allow'),
                                     ('transition', kind, 61100, 61102, 'allow'),
                                     ('transition', kind, 61100, 61101, 'allow'),
                                     ('transition', kind, 61100, 61102, 'deny'),
                                     ('transition', kind, 61100, 61102, 'allow')])
        self.assertEqual([p.read_bytes() for p in self.paths.values()], [b'', b''])

    def test_missing_stock_apparmor_tools_fail_before_policy_changes(self):
        fixture = object.__new__(DRIVER.Fixture)
        with patch.object(DRIVER.shutil, 'which', return_value=None), \
                patch.object(DRIVER, 'command') as operation, self.assertRaises(DRIVER.Failure):
            fixture.apparmor()
        operation.assert_not_called()

    def test_apparmor_load_replace_and_owned_cleanup(self):
        aa = self.root / 'apparmor'
        (aa / 'features/file').mkdir(parents=True)
        (aa / 'features/file/mask').write_text('read write exec\n')
        (aa / 'profiles').write_text('preexisting (enforce)\n')
        directory = self.root / 'owned'
        directory.mkdir()
        fixture = object.__new__(DRIVER.Fixture)
        fixture.directory = directory
        fixture.helper = directory / 'helper'
        fixture.files = [directory / 'a', directory / 'b']
        fixture.execs = [directory / 'x', directory / 'y']
        fixture.env = {}
        fixture.probe = Mock()
        actions = []

        def parser(argv, **_kwargs):
            action = next(flag for flag in ('--add', '--replace', '--remove') if flag in argv)
            actions.append(action)
            if action != '--remove':
                self.assertEqual(argv[argv.index('--policy-features') + 1], str(aa / 'features'))
            text = (aa / 'profiles').read_text()
            profile = 'lkl_parity_owned'
            if action == '--add':
                (aa / 'profiles').write_text(text + profile + ' (enforce)\n')
            if action == '--remove':
                (aa / 'profiles').write_text('preexisting (enforce)\n')

        with patch.object(DRIVER.shutil, 'which', side_effect=lambda name: '/mock/' + name), \
                patch.object(DRIVER, 'command', side_effect=parser), \
                contextlib.redirect_stdout(io.StringIO()):
            fixture.apparmor()
        self.assertEqual(actions, ['--add', '--replace', '--remove'])
        self.assertEqual((aa / 'profiles').read_text(), 'preexisting (enforce)\n')
        calls = fixture.probe.call_args_list
        self.assertEqual([call.args[0] for call in calls], ['baseline', 'apparmor', 'apparmor'])
        self.assertTrue(all(call.kwargs['user'] for call in calls))
        self.assertEqual(calls[1].args[1:5], (directory / 'a', directory / 'b', directory / 'x', directory / 'y'))
        self.assertEqual(calls[2].args[1:5], (directory / 'b', directory / 'a', directory / 'y', directory / 'x'))
        actions.clear()
        fixture.probe.side_effect = [None, RuntimeError('denial did not enforce')]
        with patch.object(DRIVER.shutil, 'which', return_value='/mock/parser'), \
                patch.object(DRIVER, 'command', side_effect=parser), \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(RuntimeError):
            fixture.apparmor()
        self.assertEqual(actions, ['--add', '--remove'])
        self.assertEqual((aa / 'profiles').read_text(), 'preexisting (enforce)\n')


class RequiredAccounting(unittest.TestCase):
    def run_execute(self, names, failure=None, cleanup_failure=False):
        fixture = Mock()
        if failure:
            getattr(fixture, names[0]).side_effect = failure
        lock = Mock()
        if cleanup_failure:
            lock.rmdir.side_effect = OSError('lock cleanup failed')
        with tempfile.TemporaryDirectory() as temp:
            context = contextlib.nullcontext(temp)
            with patch.object(DRIVER, 'guard', return_value=Path('/not/executed')), \
                    patch.object(DRIVER, 'LOCK', lock), \
                    patch.object(DRIVER.tempfile, 'TemporaryDirectory', return_value=context), \
                    patch.object(DRIVER, 'Fixture', return_value=fixture), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                status = DRIVER.execute(argparse.Namespace(), names)
        return status, out.getvalue(), fixture

    def test_skipped_after_failure_is_fail_with_full_required_count(self):
        status, text, fixture = self.run_execute(DRIVER.DEFAULT_CASES, subprocess.TimeoutExpired('mock', 20))
        self.assertEqual(status, 1)
        self.assertIn('GUESTCHK parity_apparmor FAIL', text)
        self.assertIn('GUESTCHK parity_landlock FAIL not run', text)
        self.assertIn('GUESTCHK parity_yama FAIL not run', text)
        self.assertIn('GUESTCHK_DONE total=3 fail=3', text)
        fixture.landlock.assert_not_called()
        with self.assertRaises(DRIVER.Failure):
            DRIVER.parse_results(text, tuple('parity_' + n for n in DRIVER.DEFAULT_CASES))

    def test_cleanup_failure_cannot_leave_all_pass(self):
        status, text, _ = self.run_execute(('safesetid',), cleanup_failure=True)
        self.assertEqual(status, 1)
        self.assertIn('GUESTCHK parity_safesetid FAIL', text)
        self.assertIn('GUESTCHK_DONE total=1 fail=1', text)

    def test_guard_refusal_reports_every_required_case_without_process(self):
        with patch.object(DRIVER, 'guard', side_effect=DRIVER.Failure('wrong guest')), \
                patch.object(DRIVER.subprocess, 'Popen') as process, \
                contextlib.redirect_stdout(io.StringIO()) as out:
            status = DRIVER.execute(argparse.Namespace(), DRIVER.DEFAULT_CASES)
        process.assert_not_called()
        self.assertEqual(status, 1)
        self.assertEqual(out.getvalue().count(' FAIL wrong guest'), 3)

    def test_hostname_and_kernel_guards_precede_all_mutation(self):
        args = argparse.Namespace(expected_guest_hostname='deliberately-not-this-machine')
        with patch.object(DRIVER.socket, 'gethostname', return_value='workstation'), \
                self.assertRaises(DRIVER.Failure):
            DRIVER.guard(args)
        args.expected_guest_hostname = 'named-disposable'
        uname = Mock(sysname='Linux', release='6.6-workstation')
        with patch.object(DRIVER.socket, 'gethostname', return_value='named-disposable'), \
                patch.object(DRIVER.os, 'uname', return_value=uname), \
                self.assertRaises(DRIVER.Failure):
            DRIVER.guard(args)


if __name__ == '__main__':
    unittest.main()
