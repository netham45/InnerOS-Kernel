#!/usr/bin/env python3
"""Host-only tests of scripts/core-prepared.py (sealed prepared guest root): sha verification, pipelines, argument handling, dry-run.  No VM, no network."""
import importlib.util
import io
import subprocess
import sys
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_prepared', ROOT / 'scripts/core-prepared.py')
cp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cp)
GOOD = 'deb4223da47cf904244a7adc3dc738e03ec6b694b6734dd0d0d98c6e0244219f'


class PreparedTests(unittest.TestCase):
    def test_verify_sha_accepts_only_identical_wellformed_digests(self):
        self.assertTrue(cp.verify_sha(GOOD, GOOD))
        for got, want in ((GOOD, GOOD[:-1] + '0'), ('', GOOD), (GOOD, ''), ('', ''), (None, None), (GOOD.upper(), GOOD.upper()), (GOOD[:-1], GOOD[:-1]), (GOOD + '\n', GOOD + '\n')):
            self.assertFalse(cp.verify_sha(got, want), (got, want))

    def test_stage_refuses_and_removes_a_mismatching_image(self):
        calls = []

        def fake_run(cmd, **kw):
            calls.append(cmd)
            if cmd[:3] == ['bash', '-o', 'pipefail']:          # the pipeline (run under pipefail): prints a WRONG sha
                return subprocess.CompletedProcess(cmd, 0, stdout='0' * 64 + '\n', stderr='')
            return subprocess.CompletedProcess(cmd, 0, stdout=GOOD + '\n', stderr='')   # the recorded sha on kvmhost
        args = cp.argparse.Namespace(slot=2, host='kvmhost', name='steam-apt9-root', dry_run=False)
        with mock.patch.object(cp, 'guard'), mock.patch.object(cp.subprocess, 'run', side_effect=fake_run), mock.patch.object(cp, 'bsd') as bsd:
            with self.assertRaises(SystemExit) as raised:
                cp.cmd_stage(args)
        self.assertIn('REFUSED', str(raised.exception))
        self.assertTrue(any('rm -f ' + cp.SEALED_VM in c[0] for c in bsd.call_args_list), 'mismatching image must be removed')

    def test_stage_accepts_matching_image(self):
        def fake_run(cmd, **kw):
            return subprocess.CompletedProcess(cmd, 0, stdout=GOOD + '\n', stderr='')
        args = cp.argparse.Namespace(slot=2, host='kvmhost', name='steam-apt9-root', dry_run=False)
        out = io.StringIO()
        with mock.patch.object(cp, 'guard'), mock.patch.object(cp.subprocess, 'run', side_effect=fake_run), mock.patch.object(cp, 'bsd') as bsd, redirect_stdout(out):
            cp.cmd_stage(args)
        bsd.assert_not_called()
        self.assertIn(GOOD, out.getvalue())

    def test_pipelines_are_sparse_tmp_then_move_and_slot_specific(self):
        seal = cp.seal_pipeline(3, 'kvmhost', 'x', GOOD)
        self.assertIn('-p 2330', seal)
        self.assertIn('.ext4.gz.tmp && mv ', seal)
        self.assertLess(seal.index('mv '), seal.index(GOOD))     # the sha record is written only after the image is in place
        self.assertIn('gzip -1', seal)
        stage = cp.stage_pipeline(5, 'kvmhost', 'x')
        self.assertIn('-p 2350', stage)
        self.assertIn('conv=sparse', stage)
        self.assertIn('sha256 -q ' + cp.SEALED_VM, stage)

    def test_rerun_stream_pipeline_goes_straight_to_the_work_image(self):
        pipe = cp.rerun_stream_pipeline(2, 'kvmhost', 'x', '/w/a.ext4')
        self.assertIn('/root/klkl/images/x.ext4.gz', pipe)
        self.assertIn('dd of=/w/a.ext4', pipe)
        self.assertIn('gunzip -c; echo $? >', pipe)       # both stage statuses are checked
        self.assertNotIn(cp.SEALED_VM, pipe)

    def test_dry_run_prints_pipeline_without_guard_or_ssh(self):
        out = io.StringIO()
        with mock.patch.object(cp, 'guard', side_effect=AssertionError('guard must not run')), mock.patch.object(cp.subprocess, 'run', side_effect=AssertionError('no subprocess')), redirect_stdout(out):
            cp.cmd_stage(cp.argparse.Namespace(slot=2, host='kvmhost', name='n', dry_run=True))
        self.assertIn('/root/klkl/images/n.ext4.gz', out.getvalue())

    def run_script(self, script, data):
        return subprocess.run(['sh', '-c', script], input=data, capture_output=True)

    def test_gunzip_dd_script_reports_both_stages(self):
        import gzip, tempfile, os
        d = tempfile.mkdtemp()
        dest = os.path.join(d, 'out.img')
        good = gzip.compress(b'x' * 100000)
        self.assertEqual(self.run_script(cp.gunzip_dd_script(dest), good).returncode, 0)       # both stages fine
        self.assertEqual(open(dest, 'rb').read(), b'x' * 100000)
        self.assertNotEqual(self.run_script(cp.gunzip_dd_script(dest), good[:len(good) // 2]).returncode, 0)   # truncated gzip: gunzip fails, dd would still exit 0
        self.assertNotEqual(self.run_script(cp.gunzip_dd_script(os.path.join(d, 'no/such/dir/out.img')), good).returncode, 0)   # dd cannot open its output
        self.assertNotEqual(self.run_script(cp.gunzip_dd_script(dest), b'not gzip at all').returncode, 0)

    def test_local_pipefail_surfaces_a_dead_producer(self):
        self.assertNotEqual(cp.local_pipefail('false | cat').returncode, 0)
        self.assertEqual(cp.local_pipefail('true | cat').returncode, 0)
        self.assertNotEqual(cp.local_pipefail('echo hi | false').returncode, 0)

    def test_seal_refuses_a_short_work_image(self):
        args = cp.argparse.Namespace(slot=2, host='kvmhost', ssh_port=2322, name='x', dry_run=False)
        def fake_bsd(slot, host, cmd, **kw):
            out = '12345\n' if 'stat -f %z' in cmd else '/w/interactive-ubuntu-1.ext4\n'
            return subprocess.CompletedProcess(cmd, 0, stdout=out, stderr='')
        with mock.patch.object(cp, 'guard'), mock.patch.object(cp, 'find_work', return_value='/w/a.ext4'), mock.patch.object(cp, 'bsd', side_effect=fake_bsd), \
                mock.patch.object(cp, 'guest_poweroff', side_effect=AssertionError('must refuse before powering off')):
            with self.assertRaises(SystemExit) as raised:
                cp.cmd_seal(args)
        self.assertIn('REFUSED', str(raised.exception))

    def test_cli_requires_a_command_and_a_slot(self):
        for argv in ([], ['seal'], ['bogus', '--slot', '2']):
            with mock.patch.object(sys, 'argv', ['core-prepared.py', *argv]), self.assertRaises(SystemExit):
                with mock.patch('sys.stderr', io.StringIO()):
                    cp.main()

    def test_manifest_matches_documented_sha(self):
        import json
        if not (ROOT / 'artifacts/prepared-roots.json').is_file():
            self.skipTest('artifacts/prepared-roots.json is not part of this tree')
        m = json.loads((ROOT / 'artifacts/prepared-roots.json').read_text())
        root = m['roots']['steam-apt9-root']
        self.assertTrue(cp.verify_sha(root['raw_sha256'], root['raw_sha256']))
        self.assertEqual(root['kvmhost_path'], '/root/klkl/images/steam-apt9-root.ext4.gz')


if __name__ == '__main__':
    unittest.main()
