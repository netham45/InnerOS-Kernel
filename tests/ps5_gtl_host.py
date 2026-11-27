#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_gtl.c: the default-off scanout frame timeline (stage stamps, merged flushes, window and summary lines)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/bridge', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_HOST_TEST', '-DLKL_DEV_TEST', '-DLKL_CORE_TEST=1',
      '-DLKL_TARGET_GPU_TIMELINE=1']


class GtlHost(unittest.TestCase):
    def test_timeline(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 't'
            r = subprocess.run(CC + INC + [str(ROOT / 'tests/ps5_gtl_host.c'), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('ps5_gtl_host: ok', r.stdout)

    def test_off_compiles_to_nothing(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            obj = Path(tmp) / 'o.o'
            r = subprocess.run([c for c in CC if c != '-DLKL_TARGET_GPU_TIMELINE=1'] + INC + ['-c', str(ROOT / 'core/target/ps5/ps5_gtl.c'), '-o', str(obj)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertNotIn('ps5_gtl_event', subprocess.run(['nm', str(obj)], capture_output=True, text=True).stdout)


if __name__ == '__main__':
    unittest.main()
