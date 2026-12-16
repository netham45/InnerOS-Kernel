#!/usr/bin/env python3
"""Host test of the virtqueue stagnation logic (core/dev/dev_vq_watch.h).

    python3 tests/core_vqwatch_host.py
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VqWatch(unittest.TestCase):
    def test_logic(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'core_vqwatch_host'
            done = subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', 'tests/core_vqwatch_host.c', '-o', str(exe)],
                                  cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            run = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn(' 0 failures', run.stdout)
            print(run.stdout, end='')


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
