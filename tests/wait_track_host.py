#!/usr/bin/env python3
"""Host test of the runnable-wait tracker (kernel/arch/lkl/kernel/wait_track.c against tests/wait_track_stub): table protocol, probe window, sweep cursor, concurrency.

    python3 tests/wait_track_host.py [--tsan]
"""
from pathlib import Path
import argparse
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TSAN = False


class WaitTrack(unittest.TestCase):
    def run_one(self, extra):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'wait_track_host'
            cmd = ['gcc', '-std=gnu11', '-D_GNU_SOURCE', '-O1', '-g', '-pthread', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                   '-Itests/wait_track_stub', '-Ikernel/arch/lkl/include', *extra, 'tests/wait_track_host.c', '-o', str(exe)]
            done = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            run = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn(' 0 failures', run.stdout)
            print(run.stdout, end='')

    def test_plain(self):
        self.run_one([])

    def test_tsan(self):
        self.run_one(['-fsanitize=thread'])


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
