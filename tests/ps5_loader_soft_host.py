#!/usr/bin/env python3
"""Host gates for PHASE3_REINIT_SOFT (ps5/loader-patches/standalone-99zs-reinit-soft.patch): the C test drives the REAL reinit_run_soft() of the staged, patched loader against a fake kernel
(tripwires on every landing/leaf op, a kill sweep, refusal/quarantine scenarios), mutation checks remove each safety rule, and the production binding is checked structurally."""
from pathlib import Path
import re
import shutil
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
                '99z-fresh-path-acks', '99zs-reinit-soft'])
BASE = {'PHASE3_ACK_CHANNEL', 'PHASE3_REINIT', 'PHASE3_SYNC_PMAP', 'PHASE3_TEMP_TRACE', 'PHASE3_SESSION_MODE', 'PHASE3_SESSION_LOOP', 'PHASE3_CORE_MODE', 'PHASE3_SEGMENT_PERMISSIONS'}


class Soft(unittest.TestCase):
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
        inc = self.src / 'include'
        extra = []
        if header_text is not None:
            d = self.out / name
            (d / 'include').mkdir(parents=True, exist_ok=True)
            (d / 'include/loader_reinit1060.h').write_text(header_text)
            extra = ['-I' + str(d / 'include')]
        exe = self.out / name
        exe = self.out / (name + '.bin')
        r = subprocess.run(['cc', '-std=gnu11', '-D_GNU_SOURCE', '-DPHASE3_REINIT', '-DPHASE3_REINIT_SOFT', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter', *extra, '-I' + str(inc),
                            '-o', str(exe), str(ROOT / 'tests/ps5_loader_soft_host.c'), str(self.src / 'phase2_router1060.c'), str(self.src / 'phase3_module1060.c'),
                            str(self.src / 'firmware_profile1060.c')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return exe

    def test_scenarios_tripwires_and_kill_sweep(self):
        r = subprocess.run([str(self.build('soft'))], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('soft-host: PASS', r.stdout)

    def test_the_tests_fail_when_a_safety_rule_is_removed(self):
        header = (self.src / 'include/loader_reinit1060.h').read_text()
        soft = header[header.index('static int reinit_run_soft'):]
        mutations = {
            'no drain': ('if (reinit_drain(o, e)) {\n      reinit_quarantine(o, e, &g, &m, "reinit-drain-failed");', 'if (0) {\n      reinit_quarantine(o, e, &g, &m, "reinit-drain-failed");'),
            'any FINI result accepted': ('accepted = issued && !fini.carry && fini.rax == PHASE3_FINI_RESULT;\n    if (!accepted) {\n      if (!issued || (fini.carry && fini.rax == PHASE3_EBUSY)) {\n        if (phase3_module_transition(&m, PHASE3_MODULE_FINALIZING, PHASE3_MODULE_ACTIVE)',
                                         'accepted = 1;\n    if (!accepted) {\n      if (!issued || (fini.carry && fini.rax == PHASE3_EBUSY)) {\n        if (phase3_module_transition(&m, PHASE3_MODULE_FINALIZING, PHASE3_MODULE_ACTIVE)'),
            'page check removed': ('if (!page_rw(o->ctx, image + s->image_offset + at)) {', 'if (0) {'),
            'executable segment rewritten': ('    if (!(s->permissions & PHASE3_SEG_W))\n      continue;\n    for (uint64_t at = 0; at < s->memory_size;) {', '    if (0)\n      continue;\n    for (uint64_t at = 0; at < s->memory_size;) {'),
            'digest not compared': (' || memcmp(m.digest, blob->header.digest, sizeof(m.digest))) {\n    o->mark(o->ctx, "reinit-soft-refused"', ') {\n    o->mark(o->ctx, "reinit-soft-refused"'),
            'PREPARED call counters ignored': ('m.state != PHASE3_MODULE_PREPARED || m.init_calls || m.hello_calls || m.reserved', 'm.state != PHASE3_MODULE_PREPARED'),
            'landings called': ('o->mark(o->ctx, "reinit-finalized", m.state, 0);\n  for', 'o->mark(o->ctx, "reinit-finalized", m.state, 0);\n  (void)o->landings(o->ctx, 0);\n  for'),
            'bss not zeroed': ('      if (reinit_put(o, image + s->image_offset + at, zero, count))\n        return REINIT_IMAGE_FAILED;\n      at += count;', '      at += count;'),
        }
        for name, (old, new) in mutations.items():
            self.assertIn(old, soft, name)
            binary = self.build('soft-mutant', header.replace(old, new, 1))
            done = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertNotEqual(done.returncode, 0, f'mutation survived: {name}')

    def test_production_binding(self):
        src = (self.src / 'loader_reinit1060.inc').read_text()
        on = function_body(preprocess(src, BASE | {'PHASE3_REINIT_SOFT', 'PHASE3_REINIT_SOFT_ONLY'}), 'p3_reinit')
        soft = on.index('reinit_run_soft(')
        self.assertIn('reinit_ops_t sops = {&rp, rp_read, rp_write, rp_call_fini, NULL, NULL, rp_pause, rp_mark};', on)      # no landing/leaf op exists in the soft ops
        for forbidden in ('loader_prepare_exec_page', 'temporary_route_open', 'rp_sync('):
            at = on.find(forbidden)
            self.assertTrue(at == -1 or at > on.index('return 0;', soft), forbidden)                                           # nothing of the normal path runs before the soft path returns
        self.assertLess(on.index('"reinit-begin"'), soft)
        self.assertLess(soft, on.index('loader_prepare_exec_page'))                                                            # the bootstrap comes after: soft never reaches it
        self.assertIn('"reinit-refused", 13, 2', on)                                                                           # SOFT_ONLY: a different blob is refused
        self.assertNotIn('"reinit-refused", 13, 2', function_body(preprocess(src, BASE | {'PHASE3_REINIT_SOFT'}), 'p3_reinit'))
        rw = function_body(preprocess(src, BASE | {'PHASE3_REINIT_SOFT'}), 'rp_page_rw')
        for need in ('levels == 4', 'FW1060_PAGE_PRESENT', 'FW1060_PAGE_WRITABLE', 'FW1060_PAGE_NX', 'FW1060_PAGE_XOTEXT'):
            self.assertIn(need, rw)
        self.assertNotIn('reinit_run_soft', preprocess(src, BASE))                                                            # knob off: no soft code


if __name__ == '__main__':
    unittest.main()
