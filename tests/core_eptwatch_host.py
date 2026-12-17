#!/usr/bin/env python3
"""Host test of the stranded-endpoint watch (core/entry/eptwatch.c): stranded classes, progress rules, report ladder, line format and bound, lifecycle.

    python3 tests/core_eptwatch_host.py
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Ikernel/arch/lkl/include']
CFLAGS = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-fno-builtin-printf', '-DLKL_CORE_TEST=1', *INC]


class EptWatch(unittest.TestCase):
    def build_run(self, extra, name):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / name
            done = subprocess.run([*CFLAGS, *extra, 'tests/core_eptwatch_host.c', '-o', str(exe)], cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            run = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn(' 0 failures', run.stdout)
            print(run.stdout, end='')

    def test_plain(self):
        self.build_run([], 'core_eptwatch_host')


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
