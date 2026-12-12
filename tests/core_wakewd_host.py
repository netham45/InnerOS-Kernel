#!/usr/bin/env python3
"""Host test of the wake watchdog thread (core/entry/wakewd.c): lifecycle, calibration, per-tick budget, line format and bound, PF record, heartbeat.

    python3 tests/core_wakewd_host.py
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Ikernel/arch/lkl/include']
CFLAGS = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-fno-builtin-printf', '-DLKL_CORE_TEST=1', *INC]


class WakeWd(unittest.TestCase):
    def build_run(self, extra, name):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / name
            done = subprocess.run([*CFLAGS, *extra, 'tests/core_wakewd_host.c', '-o', str(exe)], cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            run = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn(' 0 failures', run.stdout)
            print(run.stdout, end='')

    def test_plain(self):
        self.build_run([], 'core_wakewd_host')

    def test_pf(self):
        self.build_run(['-DLKL_PF=1', '-DLKL_TARGET_PS5=1', '-Icore/target/ps5'], 'core_wakewd_host_pf')


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
