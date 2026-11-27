#!/usr/bin/env python3
"""Host-only contracts with explicit process/JSONL test doubles, never VM receipts."""
import argparse
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'scripts/probe-ubuntu-session-stack-pid1.sh'
SOURCE = SCRIPT.read_text().split("<<'PY'\n", 1)[1].rsplit('\nPY\n', 1)[0]
probe = types.ModuleType('retained_probe_host')
with patch.object(sys, 'argv', ['retained-probe', str(ROOT)]):
    exec(compile(SOURCE, str(SCRIPT), 'exec'), probe.__dict__)


def outcome(status=0, stdout='', timed_out=False):
    return dict(command=[], exit_status=status, timed_out=timed_out, stdout=stdout, stderr='')


def elf(segment=1, kind=2, machine=62, osabi=0):
    data = bytearray(120)
    data[:8] = b'\x7fELF\x02\x01\x01' + bytes([osabi])
    struct.pack_into('<HHI', data, 16, kind, machine, 1)
    struct.pack_into('<Q', data, 32, 64)
    struct.pack_into('<HHH', data, 52, 64, 56, 1)
    struct.pack_into('<I', data, 64, segment)
    return data


class ProbeContracts(unittest.TestCase):
    def args(self, directory, mode='session-stack'):
        result = probe.options(['--slot', '2', '--blob', 'build/sealed/lkl-core.bin',
                                '--probe', mode, *(['--pty-fixture', str(directory / 'pty')] if mode == 'console-server' else [])])
        result.directory = directory
        result.output = directory / 'probe.jsonl'
        result.key = directory / 'key'
        result.key.write_text('host-test-key')
        result.run_id = 'host-contract'
        return result

    def test_entrypoints_have_only_native_launch_edges(self):
        for name, mode in (('probe-ubuntu-pid1-first-boot.sh', 'first-boot'),
                           ('probe-console-server.sh', 'console-server')):
            text = (ROOT / 'scripts' / name).read_text()
            self.assertIn('probe-ubuntu-session-stack-pid1.sh', text)
            self.assertIn('--probe ' + mode, text)
            self.assertIn('"$@"', text)
        for text in (SCRIPT.read_text(), *( (ROOT / 'scripts' / name).read_text() for name in (
                'probe-ubuntu-pid1-first-boot.sh', 'probe-console-server.sh'))):
            for retired in ('lkl-' + 'translated-runner', 'lkl-' + 'ubuntu-runtime', 'LKL_RUNNER', 'RUNTIME RUNNER'):     # split so the K7 no-translator inventory does not flag this regression test
                self.assertNotIn(retired, text)
        self.assertIn('k6.bank(args)', SOURCE)
        self.assertIn('k6.execute(args, names, steps)', SOURCE)
        self.assertIn('k6.source_fingerprint', SOURCE)
        self.assertIn('qualified=False', SOURCE)

    def test_cli_requires_explicit_native_prerequisites(self):
        for argv in ([], ['RUNTIME', 'RUNNER', 'ROOTFS', 'FIXTURE'],
                     ['--slot', '2', '--blob', 'b', '--execute'],
                     ['--slot', '2', '--blob', 'b', '--seed-local', '../seed'],
                     ['--slot', '2', '--blob', 'b', '--runtime-port', '0'],
                     ['--slot', '2', '--blob', 'b', '--init-timeout', '0']):
            with self.subTest(argv=argv), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                probe.options(argv)
            self.assertEqual(error.exception.code, 2)

    def test_plans_keep_authentication_native_control_and_cleanup(self):
        with tempfile.TemporaryDirectory() as temporary:
            for mode in ('first-boot', 'session-stack', 'console-server'):
                args = self.args(Path(temporary), mode)
                names, steps = probe.k6.plan(args)
                run = dict(steps)['run-pid1'][-1]
                cleanup = dict(steps)['post-cleanup'][-1]
                self.assertIn(probe.k6.IMAGE_SHA256, run)
                self.assertIn('SOURCE_IMAGE_UNCHANGED', run)
                self.assertIn('DISPOSABLE_IMAGES_REMOVED', run)
                self.assertIn('ORDERLY_POWEROFF', run)
                self.assertIn('RESET_STATUS', run)
                self.assertIn('--disk-ro', run)
                self.assertIn('--mount-root', run)
                self.assertIn('/sbin/init', run)
                self.assertIn('lklctl', run)
                self.assertIn('kldunload', cleanup)
                self.assertLess(cleanup.index('kldunload'), cleanup.index('rm -f'))
                self.assertIn('CLEANUP_OWNER_MISMATCH', cleanup)
                self.assertIn('bundle', names)
                self.assertEqual(args.probes, mode != 'first-boot')
                self.assertEqual('--trace' in run, mode == 'session-stack')
                install = dict(steps)['install-frozen-abi'][-1]
                self.assertIn('/bundle/. ', install)
                self.assertNotIn('/bundle/core/.', install)
                if mode == 'session-stack':
                    self.assertIn('trace --from "$cursor"', run)
                    self.assertIn('cursor=1; active=0', run)
                    self.assertLess(run.index('trace_loop &'), run.rindex(' boot '))

    def test_dry_run_never_banks_or_launches(self):
        with patch.object(probe.k6, 'bank') as bank, patch.object(probe.k6, 'execute') as execute, \
                redirect_stdout(io.StringIO()) as output:
            result = probe.main(['--slot', '2', '--blob', 'nonexistent', '--probe', 'first-boot'])
        self.assertEqual(result, 0)
        self.assertTrue(json.loads(output.getvalue())['dry_run'])
        self.assertFalse(json.loads(output.getvalue())['qualified'])
        bank.assert_not_called()
        execute.assert_not_called()

    def test_first_boot_only_accepts_real_native_only_success_and_stable_source(self):
        for native_status, fingerprints, expected in (
                (3, ('same', 'same'), 0), (1, ('same', 'same'), 1),
                (124, ('same', 'same'), 124), (3, ('before', 'after'), 1)):
            with self.subTest(native_status=native_status, fingerprints=fingerprints), tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                args = self.args(directory, 'first-boot')
                args.execute = True
                args.allow_pid1 = True
                args.directory = directory / 'run'
                args.output = args.directory / 'probe.jsonl'
                with patch.object(probe, 'options', return_value=args), \
                        patch.object(probe.k6, 'plan', return_value=({}, [])), \
                        patch.object(probe.k6, 'bank', return_value='sealed-sha') as bank, \
                        patch.object(probe.k6, 'execute', return_value=native_status) as execute, \
                        patch.object(probe.k6, 'source_fingerprint', side_effect=fingerprints), \
                        patch.object(probe.tempfile, 'gettempdir', return_value=temporary), \
                        redirect_stdout(io.StringIO()):
                    status = probe.main([])
                self.assertEqual(status, expected)
                bank.assert_called_once_with(args)
                execute.assert_called_once()
                summary = json.loads(args.output.read_text().splitlines()[-1])
                self.assertFalse(summary['qualified'])
                self.assertEqual(summary['passed'], expected == 0)
                self.assertEqual(summary['blob_sha256'], 'sealed-sha')

    def test_static_linux_fixture_validation(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'pty'
            path.write_bytes(elf())
            self.assertEqual(probe.fixture_bytes(path), bytes(elf()))
            path.write_bytes(elf(kind=3))
            self.assertEqual(probe.fixture_bytes(path), bytes(elf(kind=3)))
            for data in (b'#!/bin/sh\nexit 0\n', elf(segment=3), elf(segment=2),
                         elf(kind=1), elf(machine=183), elf(osabi=9), elf()[:100]):
                path.write_bytes(data)
                with self.subTest(data=data[:24]), self.assertRaises(ValueError):
                    probe.fixture_bytes(path)

    def test_session_runs_independent_inventory_and_real_poweroff(self):
        with tempfile.TemporaryDirectory() as temporary:
            args = self.args(Path(temporary))
            seen = []

            def command(args, label, argv, **kwargs):
                seen.append((label, argv, kwargs))
                if label == 'session-stack':
                    (args.directory / 'session.status').write_text('SESSION_STACK_RESULT complete=true capabilities_zero=false\n')
                return outcome()

            with patch.object(probe, 'command', side_effect=command):
                result = probe.session_probe(args, lambda row: None)
            self.assertTrue(result['inventory_passed'])
            self.assertFalse(result['passed'])  # Empty test-double trace cannot pass.
            self.assertFalse(result['trace_collector']['passed'])
            self.assertIn('stream-native-trace', [row[0] for row in seen])
            inventory = next(row for row in seen if row[0] == 'session-stack')
            self.assertTrue(inventory[1][-1].endswith('/probe-ubuntu-session-stack.sh'))
            self.assertEqual(inventory[2]['env']['LKL_HOST_SOCKET_SSH_PORT'], '2322')
            self.assertEqual(inventory[2]['timeout'], args.session_timeout + 30)
            self.assertIn('systemctl poweroff --no-block', seen[-1][1][-1])

    def test_trace_audit_uses_real_command_status_and_dedicated_stream(self):
        for outcome_value, expected in ((outcome(), 0), (outcome(status=1), 4),
                                        (outcome(timed_out=True), 4)):
            with tempfile.TemporaryDirectory() as temporary:
                args = self.args(Path(temporary))
                rows = []
                with patch.object(probe, 'command', return_value=outcome_value) as command, \
                        patch.object(probe, 'record', side_effect=lambda args, row: rows.append(row)):
                    result = probe.trace_audit(args)
                self.assertEqual(result, expected)
                self.assertEqual(rows[-1]['passed'], expected == 0)
                self.assertEqual(rows[-1]['kind'], 'trace-audit')
                self.assertEqual(command.call_args.kwargs['env']['LKL_SESSION_RUNTIME_LOG'],
                                 str(args.directory / 'trace.raw.jsonl'))

    def test_console_rejects_deploy_hash_mismatch_before_native_spawn(self):
        with tempfile.TemporaryDirectory() as temporary:
            args = self.args(Path(temporary), 'console-server')
            args.pty_fixture.write_bytes(elf())
            with patch.object(probe, 'command', return_value=outcome(stdout='wronghash  fixture\n')) as command:
                result = probe.console_probe(args, lambda row: None)
            self.assertFalse(result['passed'])
            self.assertEqual(command.call_count, 1)
            self.assertEqual(result['fixture_sha256'], hashlib.sha256(elf()).hexdigest())
            self.assertIn('sha256sum', command.call_args.args[2][-1])

    def test_console_preserves_websocket_assertions_wait_status_and_stop(self):
        class Process:
            returncode = 0

            def wait(self, timeout=None):
                return self.returncode

        for wait_status, client_status in ((0, 1), (1792, 0)):
            with self.subTest(wait_status=wait_status, client_status=client_status), tempfile.TemporaryDirectory() as temporary:
                args = self.args(Path(temporary), 'console-server')
                args.pty_fixture.write_bytes(elf())
                seen = []

                def command(args, label, argv, **kwargs):
                    seen.append((label, argv, kwargs))
                    if label == 'deploy-pty-fixture':
                        return outcome(stdout=hashlib.sha256(elf()).hexdigest() + '  fixture\n')
                    if label == 'spawn-pty-fixture':
                        return outcome(stdout='{"operation":"spawn","pid":41,"linux_errno":0}\n')
                    if label == 'wait-pty-fixture':
                        return outcome(stdout=json.dumps(dict(operation='wait', pid=41, linux_errno=0, status=wait_status)))
                    if label == 'console-websocket':
                        return outcome(status=client_status)
                    return outcome()

                with patch.object(probe, 'command', side_effect=command), \
                        patch.object(probe, 'winsize_probe', return_value={'passed': True}), \
                        patch.object(probe.subprocess, 'Popen', return_value=Process()):
                    result = probe.console_probe(args, lambda row: None)
                self.assertFalse(result['passed'])
                self.assertTrue(result['resize_required'])
                client = next(row for row in seen if row[0] == 'console-websocket')
                self.assertTrue(client[1][1].endswith('/probe-console-websocket.py'))
                self.assertNotIn('--observe', client[1])
                self.assertNotIn('--session-gates', client[1])
                self.assertIn('stop-browser', [row[0] for row in seen])
                self.assertIn('orderly-poweroff', [row[0] for row in seen])
                self.assertIn('--console', next(row[1][-1] for row in seen if row[0] == 'spawn-pty-fixture'))
                self.assertEqual(result['fixture_wait']['exit_status'], 0)
        # Keep the independent client untouched: these are substantive checks,
        # not markers reinterpreted by the native adapter.
        client_source = (ROOT / 'scripts/probe-console-websocket.py').read_text()
        for required in ('P5_TTY_SIZE=40 120 STATUS=0', 'P5_LS_STATUS=0 GREP_STATUS=0',
                         'P5_FORK_EXEC_STATUS=7', 'LKL_CONSOLE_ONLY_FILE', 'unauthorized_status != 401'):
            self.assertIn(required, client_source)


    def test_canonical_console_fixture_builds_are_explicit_test_doubles(self):
        with tempfile.TemporaryDirectory() as temporary:
            args = self.args(Path(temporary), 'console-server')
            args.pty_fixture = None
            seen = []

            def simulated_compile(args, label, argv, **kwargs):
                seen.append(argv)
                Path(argv[argv.index('-o') + 1]).write_bytes(elf())
                return outcome()

            with patch.object(probe, 'command', side_effect=simulated_compile), \
                    patch.object(probe, 'record'):
                self.assertTrue(probe.build_console_fixtures(args))
            self.assertEqual([Path(argv[-1]).name for argv in seen], ['winsize_probe.c', 'console_pty.c'])
            self.assertTrue(all('-static' in argv for argv in seen))
            self.assertTrue(args.pty_fixture.is_file())
            self.assertTrue(args.winsize_fixture.is_file())
            source = (ROOT / 'fixtures/console_pty.c').read_text()
            for operation in ('/dev/console', 'posix_openpt', 'SIGWINCH', 'TIOCGWINSZ', 'TIOCSWINSZ',
                              'TIOCSCTTY', 'dup2', 'execl', 'waitpid'):
                self.assertIn(operation, source)
            self.assertNotIn('P5_TTY_SIZE', source)  # Geometry comes from stty, never the bridge.

    def test_winsize_consumer_requires_real_shaped_signal_and_wait_records(self):
        # These JSON objects are explicit producer test doubles, not guest results.
        for signals, wait_status, expected in ((2, 0, True), (3, 0, False), (2, 256, False)):
            with tempfile.TemporaryDirectory() as temporary:
                args = self.args(Path(temporary), 'console-server')
                args.winsize_fixture = Path(temporary) / 'winsize'
                args.winsize_fixture.write_bytes(elf())
                events = [
                    dict(fixture='winsize_probe', event='ready', n=0, rows=24, cols=60),
                    dict(fixture='winsize_probe', event='sigwinch', n=1, rows=24, cols=80),
                    dict(fixture='winsize_probe', event='sigwinch', n=2, rows=24, cols=100),
                    dict(fixture='winsize_probe', event='done', signals=signals, expected=2,
                         rows=24, cols=100, ok=signals == 2),
                ]
                seen = []

                def simulated_control(args, label, argv, **kwargs):
                    seen.append((label, argv))
                    if label == 'deploy-winsize-fixture':
                        return outcome(stdout=hashlib.sha256(elf()).hexdigest() + '  fixture\n')
                    if label == 'spawn-winsize-fixture':
                        return outcome(stdout=json.dumps(dict(operation='spawn', linux_errno=0, pid=42)))
                    if label == 'winsize-read-output':
                        data = (json.dumps(events.pop(0)) + '\n').encode().hex()
                        return outcome(stdout=json.dumps(dict(operation='console', action='read-out', data_hex=data)))
                    if label == 'wait-winsize-fixture':
                        return outcome(stdout=json.dumps(dict(operation='wait', pid=42, status=wait_status, linux_errno=0)))
                    return outcome()

                with patch.object(probe, 'command', side_effect=simulated_control):
                    result = probe.winsize_probe(args, lambda row: None)
                self.assertEqual(result['passed'], expected)
                unchanged = next(argv[-1] for label, argv in seen if label == 'winsize-unchanged')
                self.assertTrue(unchanged.endswith('console winsize 24 100'))

    def test_hostops_stages_whole_sdk_without_dropping_selftests(self):
        source = (ROOT / 'scripts/core-hostops.py').read_text()
        self.assertIn("bundle / 'manifest.json'", source)
        self.assertIn('cp -R {frozen}/. /home/builder/lkl-kernel/', source)
        for retained in ('test-hostops', 'test-net', 'test-mm', 'kproc_lkl_still_alive',
                         'kldunload lkl_loader', 'malloc_lkl_zero'):
            self.assertIn(retained, source)


class NativeTraceFixtures(unittest.TestCase):
    """Synthetic producer-shaped JSONL for parser mutation tests, not evidence."""

    labels = ('identity xdg_runtime loginctl dbus_session systemd_user systemd_run_user '
              'systemd_user_timer journal_user polkit_actions polkit_pkexec accountsservice '
              'display_manager gnome_keyring_secret_service sudo_root sudo_target_user '
              'pam_graphical_audit locale font_cache update_alternatives dpkg_reconfigure').split()

    @staticmethod
    def batch(events, start=1, written=None):
        rows = [dict(event='trace_meta', schema=1, enabled=True, build_id='a' * 64,
                     event_size=128, ring_events=8192, overwritten=0,
                     first_seq=1 if events else 0,
                     written=start + len(events) - 1 if written is None else written)]
        rows += [dict(row, seq=start + n) for n, row in enumerate(events)]
        rows.append(dict(event='trace_end', **{'from': start},
                         next_seq=start + len(events), events=len(events), lost=0, not_ready=0, dropped=0))
        return '\n'.join(json.dumps(row) for row in rows) + '\n'

    def fixture(self):
        transcript = []
        events = []
        for n, label in enumerate(self.labels):
            root, child = 100 + n, 1000 + n
            transcript += [f'SESSION_PROBE_EXEC label={label} pid={root} command=/bin/sh',
                           f'SESSION_PROBE_STATUS label={label} status=0']
            events += [dict(event='linux_process_exec', pid=root, tid=root, path_hex='2f62696e2f7368'),
                       dict(event='linux_process_fork', parent=root, parent_tid=root, child=child),
                       dict(event='linux_process_exec', pid=child, tid=child, path_hex='2f62696e2f74727565'),
                       dict(event='syscall_error', linux_pid=child, linux_tid=child,
                            nr=2, result=-2, ts_entry=1, ts_exit=2, fast=False, noreturn=False)]
        return '\n'.join(transcript) + '\n', events

    def run_audit(self, directory, transcript, trace):
        (directory / 'session').write_text(transcript)
        (directory / 'raw').write_text(trace)
        script = ROOT / 'scripts/probe-ubuntu-session-trace-audit.sh'
        source = script.read_text().split("<<'PY'\n", 1)[1].rsplit('\nPY\n', 1)[0]
        argv = ['audit-fixture', str(ROOT), *(str(directory / name)
                for name in ('session', 'raw', 'audit', 'status'))]
        # Execute the real consumer on explicitly synthetic files; no subprocess,
        # SSH session, VM or positive native receipt is manufactured.
        with patch.object(sys, 'argv', argv), \
                redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            exec(compile(source, str(script), 'exec'), {'__name__': 'audit_fixture'})

    def test_v15_schema_stream_cursor_drop_loss_and_presence_mutations(self):
        _, events = self.fixture()
        valid = self.batch(events)
        result = probe.k6.native_trace_coverage(valid)
        self.assertEqual(result['events'], 80)
        self.assertEqual(result['next_seq'], 81)
        self.assertEqual(result['dropped'], 0)
        # A second fetch resumes the exact next_seq, not the oldest ring slot.
        combined = self.batch(events[:40]) + self.batch(events[40:], start=41)
        self.assertEqual(probe.k6.native_trace_coverage(combined)['batches'], 2)
        mutations = [
            '', self.batch([]), valid.replace('"enabled": true', '"enabled": false'),
            valid.replace('"schema": 1', '"schema": 2'),
            valid.replace('"lost": 0', '"lost": 1'),
            valid.replace('"dropped": 0', '"dropped": 1'),
            valid.replace(', "dropped": 0', ''),
            valid.replace('"dropped": 0', '"dropped": false'),
            valid.replace('"dropped": 0', '"dropped": -1'),
            valid.replace('"dropped": 0', '"dropped": "0"'),
            '\n'.join(valid.splitlines()[1:]) + '\n',
            valid.replace('"event_size": 128', '"event_size": 64'),
            valid.replace('"ring_events": 8192', '"ring_events": 0'),
            self.batch(events[:40]) + self.batch(events[40:], start=41).replace('"dropped": 0', '"dropped": 1'),
            self.batch(events[:40]).replace(', "dropped": 0', '') + self.batch(events[40:], start=41),
            valid.replace('"written": 80', '"written": 81'),
            valid.replace('"seq": 2}', '"seq": 3}'),
            valid.replace('"next_seq": 81', '"next_seq": 82'),
            valid.replace('"event": "trace_end"', '"event": "missing_end"'),
            valid.replace('"build_id": "' + 'a' * 64 + '"', '"build_id": ""'),
            '\n'.join(valid.splitlines()[:-1]) + '\n',
        ]
        for changed in mutations:
            self.assertNotEqual(changed, valid)
            with self.subTest(mutation=changed[:90]), self.assertRaises(ValueError):
                probe.k6.native_trace_coverage(changed)


    def test_real_audit_preserves_twenty_label_descendant_exec_error_correlation(self):
        transcript, events = self.fixture()
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            self.run_audit(directory, transcript, self.batch(events))
            rows = [json.loads(line) for line in (directory / 'audit').read_text().splitlines()]
            summaries = [row for row in rows if row.get('event') == 'session_trace_probe_summary']
            self.assertEqual(len(summaries), 20)
            self.assertTrue(all(len(row['descendant_pids']) == 2 and row['syscall_events'] == 1
                                and row['exec_events'] == 2 and row['correlated_failure_events'] == 1
                                for row in summaries))
            self.assertIn('SESSION_TRACE_LOST=0', (directory / 'status').read_text())
            self.assertIn('SESSION_TRACE_DROPPED=0', (directory / 'status').read_text())
            for changed_transcript, changed_trace in (
                    (transcript, ''), (transcript, self.batch(events).replace('"lost": 0', '"lost": 1')),
                    (transcript, self.batch(events).replace('"dropped": 0', '"dropped": 1')),
                    (transcript, self.batch(events).replace(', "dropped": 0', '')),
                    (transcript.replace('label=identity ', 'label=missing '), self.batch(events)),
                    (transcript, self.batch([row for row in events if row['event'] != 'syscall_error'])),
                    (transcript, self.batch([row for row in events if row['event'] != 'linux_process_exec']))):
                with self.subTest(trace_length=len(changed_trace)), self.assertRaises(SystemExit):
                    self.run_audit(directory, changed_transcript, changed_trace)


    def test_unmatched_native_faults_and_service_errors_remain_visible(self):
        transcript, events = self.fixture()
        events += [
            dict(event='linux_process_exec', pid=9000, tid=9000,
                 path_hex=b'/usr/lib/polkit-1/polkitd'.hex()),
            dict(event='syscall_error', linux_pid=9000, linux_tid=9000, nr=2, result=-13),
            dict(event='linux_process_fault', linux_pid=9001, linux_tid=9001, signal=11),
        ]
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            self.run_audit(directory, transcript, self.batch(events))
            self.assertIn('SESSION_TRACE_UNMATCHED_SERVICE_FAILURE_EVENTS=2',
                          (directory / 'status').read_text())


if __name__ == '__main__':
    unittest.main()
