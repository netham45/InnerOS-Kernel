#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ledger.c: the default-off boot ledger (window, period, line bounds) and that a default build carries no ledger symbol."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/bridge', '-Icore/net', '-Icore/vec', '-Icore/mm', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_HOST_TEST', '-DLKL_DEV_TEST', '-DLKL_CORE_TEST=1']


class LedgerHost(unittest.TestCase):
    def test_ledger(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'ledger'
            r = subprocess.run(CC + ['-DLKL_TARGET_BOOT_LEDGER=1'] + INC + [str(ROOT / 'tests/ps5_ledger_host.c'), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('ps5_ledger_host: ok', r.stdout)

    def test_default_build_has_no_ledger(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            obj = Path(tmp) / 'ledger.o'
            r = subprocess.run(CC + INC + ['-c', str(ROOT / 'core/target/ps5/ps5_ledger.c'), '-o', str(obj)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertNotIn('lkl_target_boot_ledger', subprocess.run(['nm', str(obj)], capture_output=True, text=True).stdout)


if __name__ == '__main__':
    unittest.main()
