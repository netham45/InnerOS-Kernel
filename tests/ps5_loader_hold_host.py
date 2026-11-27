#!/usr/bin/env python3
"""Host proof for PHASE3_REINIT_HOLD / _HOLD_ONLY (ps5/loader-patches/standalone-99h-reinit-hold.patch): in the staged, patched loader source the hold branch of p3_reinit sits AFTER the
dead-attachment recovery and the blob validation and BEFORE anything that bootstraps, flips a leaf, rewrites a landing, calls FINI or enters the temporary route; knob off leaves the source
untouched; HOLD_ONLY refuses instead of falling through."""
from pathlib import Path
import re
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
         '99z-fresh-path-acks', '99h-reinit-hold'])  # the build applies patches in SORTED name order
BASE = {'PHASE3_ACK_CHANNEL', 'PHASE3_REINIT', 'PHASE3_SYNC_PMAP', 'PHASE3_TEMP_TRACE', 'PHASE3_SESSION_MODE', 'PHASE3_SESSION_LOOP', 'PHASE3_CORE_MODE'}
# everything in p3_reinit that touches kernel state beyond the recovery, or needs the bootstrap
FORBIDDEN_AFTER_HOLD = ['loader_prepare_exec_page', 'reinit_run(', 'temporary_route_open', 'build_visibility_handler', 'resolve_kernel_pmap', 'core_ring_readout_tagged']
# (reinit_run is the only caller of FINI, the landing writer, the leaf writer and the all-CPU sync: they are function pointers in the ops table declared at the top of p3_reinit)


class Hold(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=ROOT / 'build')
        out = Path(cls.tmp.name)
        bml.stage_source(bml.DEFAULT_SOURCE, out)
        bml.apply_patches(out / 'src', CHAIN)
        cls.src = (out / 'src' / 'loader_reinit1060.inc').read_text()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_hold_precedes_every_mutating_or_bootstrapping_step(self):
        body = function_body(preprocess(self.src, BASE | {'PHASE3_REINIT_HOLD'}), 'p3_reinit')
        hold = body.index('reinit-hold-same-blob')
        self.assertLess(body.index('unquarantine-result'), body.index('reinit-hold-global'))     # the dead-attachment recovery runs first
        self.assertLess(body.index('phase3_blob_validate'), body.index('reinit-hold-global'))
        for word in FORBIDDEN_AFTER_HOLD:
            at = body.find(word)
            self.assertTrue(at == -1 or at > hold, word)                                          # whatever of these p3_reinit uses comes after the hold's return
        self.assertGreater(body.find('loader_prepare_exec_page'), hold)
        self.assertGreater(body.find('reinit_run('), hold)
        hold_block = body[body.index('reinit-hold-global'):body.index('return REINIT_OK', hold) + len('return REINIT_OK')]
        self.assertIn('return REINIT_OK', hold_block)
        for word in FORBIDDEN_AFTER_HOLD:
            self.assertNotIn(word, hold_block, word)
        # the same-blob predicate checks digest, ACTIVE, idle, no attachment, router LIVE, nothing quarantined
        for need in ('!memcmp(md, bd', 'PHASE2_ROUTER_LIVE', '!g.attachment_count', '!g.inflight', 'PHASE3_MODULE_ACTIVE', '!hm.attached_proc', 'PHASE2_ATTACHMENT_EMPTY'):
            self.assertIn(need, hold_block)

    def test_hold_only_refuses_instead_of_falling_through(self):
        on = function_body(preprocess(self.src, BASE | {'PHASE3_REINIT_HOLD', 'PHASE3_REINIT_HOLD_ONLY'}), 'p3_reinit')
        self.assertRegex(on, r'return \(void\)p3phase\(client, "reinit-refused", 10, unreadable \? 1 : 2\), REINIT_REFUSED;')
        self.assertLess(on.index('"reinit-refused", 10'), on.index('loader_prepare_exec_page'))
        plain = function_body(preprocess(self.src, BASE | {'PHASE3_REINIT_HOLD'}), 'p3_reinit')
        self.assertNotIn('"reinit-refused", 10', plain)                                           # HOLD alone continues into a normal re-init when the blob differs

    def test_knob_off_has_no_hold_code(self):
        off = preprocess(self.src, BASE)
        self.assertNotIn('reinit-hold', off)


if __name__ == '__main__':
    unittest.main()
