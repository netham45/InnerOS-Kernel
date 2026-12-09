#!/usr/bin/env python3
"""Focused PF per-thread CPU decoding and frame attribution tests."""
import importlib.util
from pathlib import Path
import sys
import unittest


ANALYZER = Path(__file__).resolve().parents[1] / 'ps5/pf/pf_analyze.py'
spec = importlib.util.spec_from_file_location('pf_analyze', ANALYZER)
pf = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = pf
spec.loader.exec_module(pf)


class ThreadCPUFrameTests(unittest.TestCase):
    def test_roles_match_core_emitter_ids(self):
        header = (ANALYZER.parents[2] / 'core/include/lkl_pf.h').read_text()
        self.assertIn('LKL_PF_ROLE_GUEST_ENDPOINT = 256', header)
        self.assertIn('LKL_PF_NATIVE_GPU_WORKER = 257', header)
        self.assertEqual(set(range(256, 264)) - pf.THREAD_ROLES.keys(), set())

    def test_layer_tid_identity_and_frame_edge_estimates(self):
        rows = [
            pf.Record('comp', 'THR_CPU', 7, 0, 10_000_000, 42, 1, 4_000_000, 900),
            pf.Record('gpud', 'THR_CPU', 7, 0, 10_000_000, 42, 5, 6_000_000, 800),
            pf.Record('core', 'THR_CPU', 7, 0, 10_000_000, 42, 256, 2_000_000, 700),
            pf.Record('comp', 'THR_CPU', 7, 7_000_000, 7_000_000, 91, 2, 1_000_000, 0),
            pf.Record('core', 'THR_CPU', 7, 0, 10_000_000, 92, 256, pf.U64, 500),
        ]
        win = pf.Window(7, records=rows)
        index = pf.WindowIndex(win)
        frame = pf.Frame(7, 1, 5_000_000, 15_000_000, None)
        report = pf.host_frame(frame, index, ({}, {}, {}, {}), {})['reported_threads']
        self.assertEqual(set(report), {'comp:42', 'gpud:42', 'core:42'})
        self.assertEqual([report[f'{layer}:42']['cpu_ms'] for layer in ('comp', 'gpud', 'core')],
                         [2.0, 3.0, 1.0])
        self.assertEqual(report['core:42']['observed_ms'], 5.0)
        self.assertIn('estimated', report['comp:42']['basis'])

    def test_snapshot_capacity_and_missing_baseline_are_visible(self):
        rows = [
            pf.Record('core', 'THR_CPU_COVERAGE', 7, 0, 120_000_000,
                      0, 4100, 4101, (4 << 32) | 5),
            pf.Record('core', 'THR_CPU', 7, 0, 120_000_000,
                      86, 256, pf.U64, 600),
        ]
        coverage = pf.host_telemetry(rows)['endpoint_thread_cpu_coverage']
        self.assertEqual(coverage, dict(start_total=4100, end_total=4101,
                                        start_truncated=4, end_truncated=5,
                                        missing_start_baseline=1))


if __name__ == '__main__':
    unittest.main()
