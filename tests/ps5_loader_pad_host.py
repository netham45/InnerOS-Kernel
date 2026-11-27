#!/usr/bin/env python3
"""Host gates for PHASE3_LAYOUT_PAD (ps5/loader-patches/standalone-99zzz-layout-pad.patch): the C test runs the REAL reinit_retarget_journal / loader_segment_final_leaf / loader_segment_page_is_zero and
the layout gate extracted from the patched loader on the REAL blobs hwgl12 -> hwgl13g (the pad rule makes the gate pass: 0 real NX->X pages, 152 zero padding pages kept NX) and hwgl12 -> hwgl13f (two
pages carry real code: the gate still refuses, 2); mutation: without the zero check the gate would refuse hwgl13g too; knob off: the rule is absent from the compiled source."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
sys.path.insert(0, str(ROOT / 'tests'))
import build_module_loader as bml  # noqa: E402
from ps5_loader_hold_pp import preprocess, function_body  # noqa: E402

CHAIN = sorted(['00-build-knobs', '10-ack-channel', '30-segment-permissions', '40-core-mode', '60-reinit', '70-session-mode', '80-session-loop', '89-ml-lib', '90-cfi-diag', '92-sync-pmap-arg',
                '93-bootstrap-harden', '94-prev-ring', '95-unquarantine', '96-dead-attachment', '97-sync-before-marker', '98-core-stage3', '99-session-syscall', '99y-temp-route-trace',
                '99z-fresh-path-acks', '99h-reinit-hold', '99zz-local-sync', '99zzz-layout-pad'])
KNOBS = {'PHASE3_REINIT', 'PHASE3_SEGMENT_PERMISSIONS', 'PHASE3_LOCAL_SYNC', 'PHASE3_SYNC_PMAP', 'PHASE3_LAYOUT_PAD'}
B = ROOT / 'build'
HWGL12, G, F = (B / f'ps5core-{n}-final/lkl-core-ps5.blob' for n in ('hwgl12', 'hwgl13g', 'hwgl13f'))


class Pad(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=B)
        cls.out = Path(cls.tmp.name)
        bml.stage_source(bml.DEFAULT_SOURCE, cls.out)
        bml.apply_patches(cls.out / 'src', CHAIN)
        cls.src = cls.out / 'src'

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def build(self, name, knobs=KNOBS, mutate=None):
        d = self.out / name
        (d / 'include').mkdir(parents=True, exist_ok=True)
        re_text = (self.src / 'loader_reinit1060.inc').read_text()
        gate = function_body(preprocess(re_text, knobs), 'rp_nx_to_x_pages')
        (d / 'gate.inc').write_text(gate)
        seg = (self.src / 'loader_segment_perms1060.inc').read_text()
        if mutate:
            seg = mutate(seg)
        (d / 'loader_segment_perms1060.inc').write_text(seg)
        exe = d / 'pad.bin'
        r = subprocess.run(['cc', '-std=gnu11', '-D_GNU_SOURCE', *['-D' + k for k in sorted(knobs)], '-Wall', '-Wextra', '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-unused-variable',
                            '-I' + str(d), '-I' + str(self.src / 'include'), '-I' + str(self.src), '-o', str(exe), str(ROOT / 'tests/ps5_loader_pad_host.c'), str(self.src / 'phase2_router1060.c'),
                            str(self.src / 'phase3_module1060.c'), str(self.src / 'firmware_profile1060.c')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return exe

    def run_exe(self, exe, old, new, bad, pad):
        return subprocess.run([str(exe), str(old), str(new), str(bad), str(pad)], capture_output=True, text=True)

    @unittest.skipUnless(HWGL12.is_file() and G.is_file(), 'frozen blobs not present')
    def test_hwgl13g_passes_the_gate_with_152_pad_pages_kept_nx(self):
        r = self.run_exe(self.build('pad'), HWGL12, G, 0, 152)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('pad-host: PASS', r.stdout)
        self.assertIn('real_code_nx_to_x=0', r.stdout)

    @unittest.skipUnless(HWGL12.is_file() and F.is_file(), 'frozen blobs not present')
    def test_hwgl13f_still_refused_two_pages_carry_real_code(self):
        r = self.run_exe(self.build('pad'), HWGL12, F, 2, 150)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('real_code_nx_to_x=2', r.stdout)

    @unittest.skipUnless(HWGL12.is_file() and G.is_file(), 'frozen blobs not present')
    def test_without_the_zero_check_the_gate_would_refuse_and_the_test_notices(self):
        mut = self.build('mut', mutate=lambda s: s.replace('static int loader_segment_page_is_zero(const phase3_blob_view_t *view, uint64_t index)\n{', 'static int loader_segment_page_is_zero(const phase3_blob_view_t *view, uint64_t index)\n{\n  return 0;', 1))
        r = self.run_exe(mut, HWGL12, G, 0, 152)
        self.assertNotEqual(r.returncode, 0)

    def test_knob_off_has_no_rule(self):
        text = preprocess((self.src / 'loader_reinit1060.inc').read_text(), KNOBS - {'PHASE3_LAYOUT_PAD'})
        self.assertNotIn('loader_segment_page_is_zero', text)
        self.assertNotIn('layout-pad-nx', text)
        hdr = preprocess((self.src / 'include/loader_reinit1060.h').read_text(), KNOBS - {'PHASE3_LAYOUT_PAD'})
        self.assertNotIn('pad_zero', hdr)

    def test_marker_and_binding(self):
        text = (self.src / 'loader_reinit1060.inc').read_text()
        self.assertIn('layout-pad-nx', text)
        gate = text.index('unsigned bad = rp_nx_to_x_pages')
        self.assertLess(gate, text.index('status = reinit_run(&ops, &env)'))           # the gate runs before FINI / any write
        self.assertIn(', loader_segment_page_is_zero', text)                            # the retarget gets the same rule


if __name__ == '__main__':
    unittest.main()
