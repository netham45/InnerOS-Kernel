#!/usr/bin/env python3
"""Host test of the core trail (core/entry/trail.c): carrier, line bounds, overdue, H0 self-dump limits.

    python3 tests/core_trail_host.py
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Icore/proc', '-Icore/mm', '-Icore/vec', '-Icore/frame', '-Ikernel/arch/lkl/include']
CFLAGS = ['gcc', '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-fno-builtin-printf', '-DLKL_CORE_TEST=1', *INC]


class Trail(unittest.TestCase):
    def test_trail(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'core_trail_host'
            done = subprocess.run([*CFLAGS, 'tests/core_trail_host.c', '-o', str(exe)], cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            run = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn(' 0 failures', run.stdout)
            print(run.stdout, end='')


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
