#!/usr/bin/env python3
"""Host test of the default-off LKL_PRI_CLAMP policy of core/target/ps5/ps5_pri.c (guest endpoint threads better than the clamp are set back; refusals; kthreads untouched) + a default build has no policy."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'


class PriClamp(unittest.TestCase):
    def test_clamp(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'clamp'
            r = subprocess.run(CC + ['-DLKL_PRI_CLAMP=720', '-Itests'] + INC + [str(ROOT / 'tests/ps5_pri_clamp_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            golden = Path(tmp) / 'golden.bin'
            subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
            r = subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_pri_clamp_host: ok', r.stdout)

    def test_exclusive_with_elevate(self):
        r = subprocess.run(CC + ['-DLKL_PRI_CLAMP=720', '-DLKL_PRI_ELEVATE=400'] + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('mutually exclusive', r.stderr)

    def test_default_build_has_no_policy(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            obj = Path(tmp) / 'pri.o'
            r = subprocess.run(CC + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', str(obj)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            syms = subprocess.run(['nm', str(obj)], capture_output=True, text=True).stdout
            self.assertNotIn('sched_user_fn', syms)


if __name__ == '__main__':
    unittest.main()
