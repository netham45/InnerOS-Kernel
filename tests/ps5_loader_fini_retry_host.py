#!/usr/bin/env python3
"""Host gates for ps5/loader-patches/standalone-99zsr-fini-retry.patch: the C test drives the REAL reinit_run() and reinit_run_soft() of the staged, patched loader against a fake
kernel whose FINI answers EBUSY a scripted number of times; mutation checks remove each rule of the retry; the release patch chain still applies in order."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import build_module_loader as bml  # noqa: E402

CHAIN = sorted(['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode', '60-reinit', '70-session-mode', '80-session-loop', '89-ml-lib', '90-cfi-diag', '92-sync-pmap-arg',
                '93-bootstrap-harden', '94-prev-ring', '95-unquarantine', '96-dead-attachment', '97-sync-before-marker', '98-core-stage3', '99-session-syscall', '99y-temp-route-trace',
                '99z-fresh-path-acks', '99zs-reinit-soft', '99zsr-fini-retry'])


class FiniRetry(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=ROOT / 'build')
        cls.out = Path(cls.tmp.name)
        bml.stage_source(bml.DEFAULT_SOURCE, cls.out)
        bml.apply_patches(cls.out / 'src', CHAIN)
        cls.src = cls.out / 'src'

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def build(self, name, header_text=None):
        extra = []
        if header_text is not None:
            d = self.out / name
            (d / 'include').mkdir(parents=True, exist_ok=True)
            (d / 'include/loader_reinit1060.h').write_text(header_text)
            extra = ['-I' + str(d / 'include')]
        exe = self.out / (name + '.bin')
        r = subprocess.run(['cc', '-std=gnu11', '-D_GNU_SOURCE', '-DPHASE3_REINIT', '-DPHASE3_REINIT_SOFT', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', *extra,
                            '-I' + str(self.src / 'include'), '-o', str(exe), str(ROOT / 'tests/ps5_loader_fini_retry_host.c'), str(self.src / 'phase2_router1060.c'),
                            str(self.src / 'phase3_module1060.c'), str(self.src / 'firmware_profile1060.c')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return exe

    def test_scenarios(self):
        r = subprocess.run([str(self.build('retry'))], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('fini-retry-host: PASS', r.stdout)

    def test_both_fini_call_sites_use_the_retry(self):
        header = (self.src / 'include/loader_reinit1060.h').read_text()
        self.assertEqual(header.count('o->call_fini('), 1)
        self.assertEqual(header.count('reinit_fini_active(o, e, &g, &m)'), 2)

    def test_the_tests_fail_when_a_rule_is_removed(self):
        header = (self.src / 'include/loader_reinit1060.h').read_text()
        mutations = {
            'no retry': ('if (call >= REINIT_FINI_TRIES) {', 'if (call >= 1) {'),
            'unbounded': ('if (call >= REINIT_FINI_TRIES) {', 'if (call >= 1000) {'),
            'other errno retried': ('if (issued && !(fini.carry && fini.rax == PHASE3_EBUSY)) {', 'if (0) {'),
            'not issued retried': ('    if (!issued)\n      return REINIT_FINI_REFUSED;\n', ''),
            'FINALIZING kept during the wait': ('    if (phase3_module_transition(m, PHASE3_MODULE_FINALIZING, PHASE3_MODULE_ACTIVE) ||\n        reinit_put(o, e->module_address, m, sizeof(*m))) {\n      reinit_quarantine(o, e, g, m, "reinit-fini-revert-failed");',
                                                '    if (0) {\n      reinit_quarantine(o, e, g, m, "reinit-fini-revert-failed");'),
            'no wait': ('    o->pause_ms(o->ctx, REINIT_FINI_RETRY_PAUSE_MS);\n', ''),
            'step offset unchecked': ('offset > total - sizeof(step) ||', ''),
        }
        for name, (old, new) in mutations.items():
            self.assertIn(old, header, name)
            done = subprocess.run([str(self.build('retry-mutant', header.replace(old, new, 1)))], capture_output=True, text=True)
            self.assertNotEqual(done.returncode, 0, f'mutation survived: {name}')

    def test_release_chain_applies_in_order(self):
        release = json.loads((ROOT / 'ps5/release/loader.json').read_text())
        self.assertIn('99zsr-fini-retry', release['patches'])
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            src, _ = bml.stage_source(bml.DEFAULT_SOURCE, Path(tmp), release['patches'])
            bml.apply_patches(src, sorted(['00-build-knobs'] + release['patches']))
            header = (src / 'include/loader_reinit1060.h').read_text()
            self.assertEqual(header.count('reinit_fini_active(o, e, &g, &m)'), 2)


if __name__ == '__main__':
    unittest.main()
