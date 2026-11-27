#!/usr/bin/env python3
"""Host test of the guarded `console.py kill` (exact PID + exact process name, protected processes refused, bounded wait for the pid to disappear). The console and ps5ctl are faked."""
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import console  # noqa: E402

PROCS = [{'pid': 2752, 'name': 'ps5wl-install.elf', 'memory': 47.3, 'is_daemon': True}, {'pid': 2108, 'name': 'payload.elf', 'memory': 3.9, 'is_daemon': True},
         {'pid': 96, 'name': 'ftpsrv.elf', 'memory': 3.7, 'is_daemon': True}, {'pid': 500, 'name': 'SceShellUI', 'memory': 1.0, 'is_daemon': False},
         {'pid': 600, 'name': 'dup.elf', 'memory': 1.0, 'is_daemon': False}, {'pid': 600, 'name': 'dup.elf', 'memory': 1.0, 'is_daemon': False},
         {'pid': 5931, 'name': 'ps5wl-compositor.el', 'memory': 765.9, 'is_daemon': False}, {'pid': 5932, 'name': 'ps5wl-other.elf', 'memory': 1.0, 'is_daemon': False}]
PAYLOADS = ['/data/ps5wl-compositor.elf', '/data/ps5wl-install.elf']


class FakeClient:
    def __init__(self, vanish_after=0):
        self.listings, self.vanish_after, self.target = 0, vanish_after, None

    def payloads(self):
        return list(PAYLOADS)

    def request(self, path):
        assert path == '/processes_list'
        self.listings += 1
        procs = list(PROCS)
        if self.target is not None and self.listings > self.vanish_after:
            procs = [p for p in procs if p['pid'] != self.target]
        return json.dumps({'processes': procs})


class Runner:
    def __init__(self, client=None):
        self.calls, self.client = [], client

    def __call__(self, command, **kw):
        self.calls.append(command)
        if self.client is not None:
            self.client.target = int(command[2])
        return subprocess.CompletedProcess(command, 0, '', '')


class KillHost(unittest.TestCase):
    def kill(self, pid, name, **kw):
        client = FakeClient(vanish_after=kw.pop('vanish_after', 1))
        runner = Runner(client)
        ticks = iter(range(0, 1000))
        result = console.kill_process(client, pid, name, ps5ctl='/fake/ps5ctl', run=runner, sleep=lambda s: None, now=lambda: float(next(ticks)), **kw)
        return result, runner

    def test_exact_pid_and_name_is_killed_and_confirmed_gone(self):
        result, runner = self.kill(2752, 'ps5wl-install.elf')
        self.assertEqual(runner.calls, [['/fake/ps5ctl', 'kill', '2752']])
        self.assertTrue(result['gone'])
        self.assertEqual((result['pid'], result['name'], result['force']), (2752, 'ps5wl-install.elf', False))

    def test_tool_output_and_listing_entry_are_kept_bounded(self):
        client = FakeClient(vanish_after=10 ** 6)
        big = 'e' * (console.KILL_OUTPUT_MAX + 500)
        runner = lambda command, **kw: subprocess.CompletedProcess(command, 1, 'out text', big)
        ticks = iter(range(0, 1000))
        result = console.kill_process(client, 2752, 'ps5wl-install.elf', ps5ctl='/fake/ps5ctl', run=runner, sleep=lambda s: None, now=lambda: float(next(ticks)), wait=3.0)
        self.assertEqual(result['returncode'], 1)
        self.assertEqual(result['stdout'], 'out text')
        self.assertEqual(len(result['stderr']), console.KILL_OUTPUT_MAX)
        self.assertEqual(result['listing_entry']['pid'], 2752)
        self.assertFalse(result['gone'])

    def refusing(self, pid, name, stderr='ps5ctl: Refusing PID %d (%s): name does not match an uploaded payload; --force overrides\n', payloads=None):
        client = FakeClient(vanish_after=1)
        calls = []

        def run(command, **kw):
            calls.append(command)
            if '--force' in command:
                client.target = pid
                return subprocess.CompletedProcess(command, 0, 'Killed\n', '')
            return subprocess.CompletedProcess(command, 1, '', stderr % (pid, name) if '%d' in stderr else stderr)
        if payloads is not None:
            client.payloads = lambda: payloads
        ticks = iter(range(0, 1000))
        result = console.kill_process(client, pid, name, ps5ctl='/fake/ps5ctl', run=run, sleep=lambda s: None, now=lambda: float(next(ticks)))
        return result, calls

    def test_comm_truncated_name_of_an_uploaded_payload_is_retried_with_force_and_recorded(self):
        result, calls = self.refusing(5931, 'ps5wl-compositor.el')
        self.assertEqual(calls, [['/fake/ps5ctl', 'kill', '5931'], ['/fake/ps5ctl', 'kill', '5931', '--force']])
        self.assertTrue(result['gone'] and result['name_truncated_retry'] and result['force'])
        self.assertIn('name does not match an uploaded payload', result['first_refusal']['stderr'])

    def test_refusal_is_never_overridden_for_other_names_or_other_messages(self):
        # not a proper prefix of any uploaded payload
        result, calls = self.refusing(5932, 'ps5wl-other.elf')
        self.assertEqual(len(calls), 1)
        self.assertFalse(result['name_truncated_retry'] or result['gone'])
        # the payload is not in the uploaded listing
        result, calls = self.refusing(5931, 'ps5wl-compositor.el', payloads=['/data/ps5wl-install.elf'])
        self.assertEqual(len(calls), 1)
        # another refusal reason
        result, calls = self.refusing(5931, 'ps5wl-compositor.el', stderr='ps5ctl: PID 5931 is protected\n')
        self.assertEqual(len(calls), 1)
        # a short (guessable) prefix is never accepted
        result, calls = self.refusing(5931, 'ps5wl-compositor.el', payloads=['/data/ps5wl-compositor.el0'])
        self.assertEqual(len(calls), 2)          # 19 chars, proper prefix of an uploaded name: the legitimate truncation case
        self.assertTrue(console._is_truncated_payload_name(FakeClient(), 'ps5wl-compositor.el'))
        self.assertFalse(console._is_truncated_payload_name(FakeClient(), 'ps5wl-'))

    def test_exact_r4o_refusal_is_retried_with_the_stated_full_name(self):
        """The exact output of g24-hwgl8c-r4o-kill-normal-refused-before-superposition.json: the compositor is installed and launched by ps5wl-launcher from /data/ps5wl/bin, so the payload
        manager's listing (what the first fix checked) does not contain it; the caller's --full-name is the evidence."""
        pid, name = 15239, 'ps5wl-compositor.el'
        procs = [{'is_daemon': False, 'memory': 1193.8, 'name': name, 'pid': pid}]
        stderr = 'ps5ctl: Refusing PID 15239 (ps5wl-compositor.el): name does not match an uploaded payload; --force overrides\n'

        class Client:
            def __init__(self):
                self.gone = False

            def request(self, path):
                assert path == '/processes_list'
                return json.dumps({'processes': [] if self.gone else procs})

            def payloads(self):
                return ['/data/pldmgr/payloads/lklfb-x/lklfb-x.elf']        # does not contain the compositor

        client = Client()
        calls = []

        def run(command, **kw):
            calls.append(command)
            if '--force' in command:
                client.gone = True
                return subprocess.CompletedProcess(command, 0, 'Killed\n', '')
            return subprocess.CompletedProcess(command, 1, '', stderr)
        ticks = iter(range(0, 1000))
        kw = dict(ps5ctl='/fake/ps5ctl', run=run, sleep=lambda s: None, now=lambda: float(next(ticks)))
        # without --full-name the payload listing does not match: refused, nothing is forced
        result = console.kill_process(client, pid, name, **kw)
        self.assertEqual(calls, [['/fake/ps5ctl', 'kill', '15239']])
        self.assertFalse(result['name_truncated_retry'] or result['gone'])
        # with the stated full name: one refusal, one forced retry, recorded
        calls.clear()
        result = console.kill_process(client, pid, name, full_name='ps5wl-compositor.elf', **kw)
        self.assertEqual(calls, [['/fake/ps5ctl', 'kill', '15239'], ['/fake/ps5ctl', 'kill', '15239', '--force']])
        self.assertTrue(result['gone'] and result['name_truncated_retry'] and result['force'])
        self.assertEqual(result['first_refusal']['stderr'], stderr)
        # the full name must be a proper prefix extension of the listed name and a plain .elf
        for bad in ('ps5wl-other.elf', 'ps5wl-compositor.el', 'ps5wl-compositor.elf.sh', 'x/ps5wl-compositor.elf', 'elfldr.elf', None):
            calls.clear(); client.gone = False
            result = console.kill_process(client, pid, name, full_name=bad, **kw)
            self.assertEqual(len(calls), 1, bad)
        self.assertFalse(console._is_truncated_payload_name(None, 'ps5wl-', 'ps5wl-compositor.elf'))     # a short name is never accepted

    def test_force_is_explicit(self):
        _result, runner = self.kill(2752, 'ps5wl-install.elf', force=True)
        self.assertEqual(runner.calls, [['/fake/ps5ctl', 'kill', '2752', '--force']])

    def test_a_pid_that_does_not_disappear_is_reported_not_hidden(self):
        result, _ = self.kill(2752, 'ps5wl-install.elf', vanish_after=10 ** 6, wait=5.0)
        self.assertFalse(result['gone'])

    def test_refusals_never_call_ps5ctl(self):
        cases = [(2752, 'wrong.elf'), (9999, 'ps5wl-install.elf'), (600, 'dup.elf'),                      # name mismatch, unknown pid, duplicate pid
                 (2108, 'payload.elf'), (96, 'ftpsrv.elf'), (500, 'SceShellUI'), (1, 'init'),                # protected resident / system processes
                 (0, 'x'), (-5, 'x'), ('2752', 'ps5wl-install.elf'), (2752, ''), (2752, ' ps5wl-install.elf')]
        for pid, name in cases:
            client, calls = FakeClient(), []
            with self.assertRaises(console.ConsoleError, msg=f'{pid!r} {name!r}'):
                console.kill_process(client, pid, name, ps5ctl='/fake/ps5ctl', run=lambda *a, **k: calls.append(a), sleep=lambda s: None)
            self.assertEqual(calls, [], f'{pid!r} {name!r}')

    def test_a_malformed_listing_refuses(self):
        class Bad:
            def request(self, path):
                return '{"nope": 1}'
        calls = []
        with self.assertRaises(console.ConsoleError):
            console.kill_process(Bad(), 2752, 'ps5wl-install.elf', run=lambda *a, **k: calls.append(a))
        self.assertEqual(calls, [])

    def test_cli_has_the_guarded_subcommand(self):
        out = subprocess.run([sys.executable, str(ROOT / 'ps5/console.py'), 'kill', '--help'], capture_output=True, text=True).stdout
        self.assertIn('--pid', out)
        self.assertIn('--name', out)


if __name__ == '__main__':
    unittest.main()
