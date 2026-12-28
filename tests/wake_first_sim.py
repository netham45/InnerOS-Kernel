#!/usr/bin/env python3
"""Do woken guest threads run at once, and does no computing one starve (core/include/lkl_wake_first.h)?  Runs tests/wake_first_sim.c; its two mutants, never and always first, must fail."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class WakeFirst(unittest.TestCase):
    def test_rule(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'sim'
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Icore/include', 'tests/wake_first_sim.c', '-o', exe], check=True, cwd=ROOT)
            for rule, fails in (('rule', None), ('never', 'FAIL: woken threads wait'), ('always', 'FAIL: a computing thread starves')):
                run = subprocess.run([exe, rule], capture_output=True, text=True)
                print(run.stdout)
                self.assertEqual(run.returncode, 1 if fails else 0, rule)
                self.assertIn(fails or 'wake_first_sim: ok', run.stdout)


if __name__ == '__main__':
    unittest.main()
