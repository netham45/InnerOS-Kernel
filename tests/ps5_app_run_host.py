#!/usr/bin/env python3
"""Host-only regression tests for foreground diagnostic exit verdicts."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'ps5'))
from app_run import body_exit_code


class DiagnosticExitTests(unittest.TestCase):
    def test_nonzero_exit_overrides_earlier_pass_marker(self):
        log = '[175195 ms] ml-app-root: LOG| P3F: DONE\n[177244 ms] ml-app-root: Q-L L2f FAIL\n[177244 ms] ml-app-root: EXIT 1\n'
        self.assertEqual(body_exit_code(log), 1)

    def test_zero_exit(self):
        self.assertEqual(body_exit_code('[438564 ms] ml-app-donate: EXIT 0\n'), 0)

    def test_root_probe_restores_log_delimiters_before_verdict(self):
        source = (Path(__file__).resolve().parents[1] / 'ps5/app/ml_app_root_probe.c').read_text()
        scan = source.index('while (*line && lines < 2000)')
        restore = source.index("*eol = '\\n';", scan)
        verdict = source.index('strstr(guest_log, "P3F: DONE")', scan)
        self.assertLess(restore, verdict)

    def test_no_diagnostic_exit_marker(self):
        self.assertIsNone(body_exit_code('[180385 ms] ps5wl-launch-diag: diagnostic result=0 child=98\n'))

    def test_last_exit_marker_wins(self):
        self.assertEqual(body_exit_code('[1 ms] app: EXIT 1\n[2 ms] app: EXIT 0\n'), 0)


if __name__ == '__main__':
    unittest.main()
