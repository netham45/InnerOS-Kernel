#!/usr/bin/env python3
"""loader_run.py's owned stop: only the loader's EXACT pid (recorded right after the launch, or the pid the loader's own ACK reported), never a name
match and never 'any new process' (core18h2, 2026-11-22: the core's own kproc `lkl`, PID3336, was taken for the loader and `ps5ctl kill --force`d)."""
import json
import subprocess
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'ps5'))
import loader_run  # noqa: E402

BASE = [{'pid': 100 + i, 'name': f'SceProc{i}'} for i in range(5)] + [{'pid': 3, 'name': 'kernel'}, {'pid': 85, 'name': 'payload.elf'}]


class FakeClient:
    def __init__(self):
        self.rows = list(BASE)

    def request(self, path):
        assert path == '/processes_list', path
        return json.dumps({'processes': list(self.rows)})


def make_run(client, collector=None):
    args = types.SimpleNamespace(ps5ctl='/nonexistent/ps5ctl', sleep=lambda _s: None, poll_seconds=0.01, evidence_root='unused', label='unit')
    run = loader_run.Run.__new__(loader_run.Run)
    run.args, run.client, run.collector = args, client, collector
    run.result = {'errors': []}
    run.baseline_pids = {p['pid'] for p in client.rows}
    run.launch_pid = run.launch_name = None
    run.saved = {}
    run.save = lambda name, text: run.saved.__setitem__(name, text)
    return run


class OwnedStop(unittest.TestCase):
    def test_the_core_kproc_is_never_the_loader(self):
        client = FakeClient()
        run = make_run(client)
        client.rows += [{'pid': 3335, 'name': 'module_loader.elf'}]       # the loader shows up first
        run.record_launch_pid(window=0)
        self.assertEqual((run.launch_pid, run.launch_name), (3335, 'module_loader.elf'))
        client.rows += [{'pid': 3336, 'name': 'lkl'}]                      # PREPARE's kproc appears while the loader runs
        self.assertEqual([p['pid'] for p in run.loader_processes()], [3335])
        client.rows = [p for p in client.rows if p['pid'] != 3335]         # the loader exited: only `lkl` is new
        self.assertEqual(run.loader_processes(), [])                       # not 'still running'
        with mock.patch.object(subprocess, 'run') as sub:
            self.assertFalse(run.kill_once())
            sub.assert_not_called()
        self.assertFalse(run.result.get('killed'))

    def test_exactly_the_recorded_pid_is_stopped(self):
        client = FakeClient()
        run = make_run(client)
        client.rows += [{'pid': 3335, 'name': 'module_loader.elf'}, {'pid': 3336, 'name': 'lkl'}]
        run.launch_pid, run.launch_name = 3335, 'module_loader.elf'
        done = subprocess.CompletedProcess([], 0, 'Killed', '')
        with mock.patch.object(subprocess, 'run', return_value=done) as sub:
            self.assertTrue(run.kill_once())
            self.assertEqual(sub.call_args[0][0], ['/nonexistent/ps5ctl', 'kill', '3335', '--force'])
        self.assertEqual(run.result['kill']['pid'], 3335)

    def test_a_reused_pid_with_another_name_is_not_stopped(self):
        client = FakeClient()
        run = make_run(client)
        run.launch_pid, run.launch_name = 3335, 'module_loader.elf'
        client.rows += [{'pid': 3335, 'name': 'lkl'}]
        with mock.patch.object(subprocess, 'run') as sub:
            self.assertFalse(run.kill_once())
            sub.assert_not_called()

    def test_two_new_processes_after_the_launch_are_not_guessed(self):
        client = FakeClient()
        run = make_run(client)
        client.rows += [{'pid': 3335, 'name': 'module_loader.elf'}, {'pid': 3336, 'name': 'lkl'}]
        run.record_launch_pid(window=0)
        self.assertIsNone(run.launch_pid)
        self.assertEqual(run.loader_processes(), [])
        with mock.patch.object(subprocess, 'run') as sub:
            self.assertFalse(run.kill_once())
            sub.assert_not_called()

    def test_the_ack_reported_pid_identifies_the_loader_and_kernel_names_never_qualify(self):
        client = FakeClient()
        collector = types.SimpleNamespace(loader_pid=3335)
        run = make_run(client, collector)
        client.rows += [{'pid': 3335, 'name': 'payload.elf'}, {'pid': 3336, 'name': 'lkl'}]
        self.assertEqual([p['pid'] for p in run.loader_processes()], [3335])
        collector.loader_pid = 3336                                       # even a (bogus) ACK pid cannot select a kernel process
        with mock.patch.object(subprocess, 'run') as sub:
            self.assertFalse(run.kill_once())
            sub.assert_not_called()
        self.assertTrue(any('kernel' in e or 'system' in e for e in run.result['errors']))

    def test_no_kill_inside_the_temporary_route_window(self):
        import loader_ack_collector
        client = FakeClient()
        collector = loader_ack_collector.AckCollector('127.0.0.1', Path('/dev/null'), silence=1, connect_window=1, port=1)
        run = make_run(client, collector)
        client.rows += [{'pid': 3335, 'name': 'module_loader.elf'}]
        run.launch_pid, run.launch_name = 3335, 'module_loader.elf'
        m = lambda name: collector._track_window(f'PHASE3_ACK {name} a=0000000000000000 b=0000000000000000')  # noqa: E731
        done = subprocess.CompletedProcess([], 0, 'Killed', '')
        with mock.patch.object(subprocess, 'run', return_value=done) as sub:
            m('reinit-begin')
            self.assertFalse(collector.temp_window_open)
            m('temp-route-preflight')
            self.assertTrue(collector.temp_window_open)
            self.assertFalse(run.kill_once())
            sub.assert_not_called()
            self.assertTrue(run.result.get('critical_window_open'))
            m('temp-vector-restored')
            self.assertTrue(collector.temp_window_open)             # the landing is not restored yet
            self.assertFalse(run.kill_once())
            m('temp-landing-restored')
            self.assertFalse(collector.temp_window_open)
            run.result['errors'].clear()
            self.assertTrue(run.kill_once())                        # closed: an exact-PID stop is allowed again
            m('temp-syscall-begin')                                  # a second temporary syscall of the same run opens it again
            self.assertTrue(collector.temp_window_open)
            sub.reset_mock()
            self.assertFalse(run.kill_once())
            sub.assert_not_called()

    def test_no_recorded_pid_means_no_candidates(self):
        client = FakeClient()
        run = make_run(client)
        client.rows += [{'pid': 3335, 'name': 'module_loader.elf'}]
        self.assertEqual(run.loader_processes(), [])

    def test_an_ack_from_another_loader_is_not_valid_evidence_for_the_launched_elf(self):
        """Run 20261122T114755575369Z: eboot.bin pid 1861 was launched, the ACK came from the resident core20 loop loader pid 96 (its HOLD path)."""
        run = make_run(FakeClient(), types.SimpleNamespace(loader_pid=96))
        run.launch_pid = 1861
        self.assertIn('pid 96', run.foreign_loader(False))
        self.assertIsNone(run.foreign_loader(True))                      # a continued session answers from the resident loader by design
        run.collector = types.SimpleNamespace(loader_pid=1861)
        self.assertIsNone(run.foreign_loader(False))
        run.collector = types.SimpleNamespace(loader_pid=None)
        self.assertIsNone(run.foreign_loader(False))
        run.launch_pid = None
        run.collector = types.SimpleNamespace(loader_pid=96)
        self.assertIsNone(run.foreign_loader(False))                     # no recorded launch pid: nothing to compare

    def test_a_resident_loop_loader_blocks_a_fresh_launch_and_is_forgotten_at_the_end(self):
        import tempfile
        with tempfile.TemporaryDirectory(dir=str(Path(__file__).resolve().parents[1] / 'build')) as root:
            client = FakeClient()
            run = make_run(client)
            run.args.evidence_root, run.args.more, run.args.session = root, True, ''
            run.dir = Path(root) / 'run-a'
            run.elf_sha = 'b3beac18' + '0' * 56
            run.launch_pid, run.launch_name = 96, 'eboot.bin'
            run.update_loop_state(False, 0)                                           # a --more run leaves the loop loader (pid 96) resident
            self.assertEqual(json.loads((Path(root) / 'loop-loader.json').read_text())['pid'], 96)
            listing = [{'pid': 96, 'name': 'payload.elf'}, {'pid': 95, 'name': 'ftpsrv.elf'}]
            self.assertEqual(run.resident_loop_loader(listing)['pid'], 96)           # listed under the renamed process: refuse a fresh launch
            self.assertIsNone(run.resident_loop_loader([{'pid': 95, 'name': 'ftpsrv.elf'}]))
            self.assertIsNone(run.resident_loop_loader([{'pid': 96, 'name': 'ftpsrv.elf'}]))   # a reused pid under a non-loader name is not it
            run.args.session, run.args.more = 'end', False                            # the end step (continued): forgotten
            run.update_loop_state(True, 0)
            self.assertFalse((Path(root) / 'loop-loader.json').exists())
            self.assertIsNone(run.resident_loop_loader(listing))
            run.args.more = False                                                     # no --more, but the step left a session-loop loader resident (core20 re-arm): recorded too
            run.result['resident_loop_loader'] = 96
            run.update_loop_state(False, 0)
            self.assertEqual(json.loads((Path(root) / 'loop-loader.json').read_text())['pid'], 96)
            run.update_loop_state(True, 0)                                            # still flagged in this run: stays recorded; a plain one-shot clears it
            del run.result['resident_loop_loader']
            run.update_loop_state(False, 0)
            self.assertFalse((Path(root) / 'loop-loader.json').exists())
            run.args.more = True                                                      # a failed --more run does not record a loader
            run.update_loop_state(False, 5)
            self.assertFalse((Path(root) / 'loop-loader.json').exists())

    def test_the_renamed_loader_is_still_the_loader(self):
        """elfldr launches it as eboot.bin, the console lists it as payload.elf a moment later (run 20261122T124310169747Z: core20 loop loader pid 3166 was taken for gone)."""
        client = FakeClient()
        run = make_run(client)
        run.launch_pid, run.launch_name = 3166, 'eboot.bin'
        client.rows += [{'pid': 3166, 'name': 'payload.elf'}]
        self.assertEqual([p['pid'] for p in run.loader_processes()], [3166])
        client.rows[-1] = {'pid': 3166, 'name': 'ftpsrv.elf'}              # a reused pid under a non-loader name is not it
        self.assertEqual(run.loader_processes(), [])


if __name__ == '__main__':
    unittest.main()
