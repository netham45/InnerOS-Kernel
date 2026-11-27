#!/usr/bin/env python3
"""Host test of the missed-wake counters (core/host/host_mw.c) and the periodic `ps5: mw` lines (core/target/ps5/ps5_mw_stats.c): table semantics, concurrency, line lengths and cap.

    python3 tests/core_mw_host.py [--tsan]
"""
from pathlib import Path
import argparse
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TSAN = False
INC = ['-Icore/include', '-Icore/host', '-Icore/target/ps5']


class MissedWake(unittest.TestCase):
    exe = None

    @classmethod
    def setUpClass(cls):
        (ROOT / 'build').mkdir(exist_ok=True)
        cls.tmp = tempfile.TemporaryDirectory(dir=ROOT / 'build')
        cls.exe = Path(cls.tmp.name) / 'core_mw_host'
        cmd = ['gcc', '-std=gnu11', '-O1', '-g', '-pthread', '-Wall', '-Wextra', '-Werror', *INC]
        if TSAN:
            cmd.append('-fsanitize=thread')
        cmd += ['tests/core_mw_host.c', 'core/host/host_mw.c', '-o', str(cls.exe)]
        done = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        assert done.returncode == 0, done.stderr

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_mode(self, mode):
        cmd = ['setarch', '-R', str(self.exe), mode] if TSAN else [str(self.exe), mode]
        done = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=300)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn(' 0 failures', done.stdout)
        print(done.stdout, end='')

    def test_table(self):
        self.run_mode('table')

    def test_stats_lines(self):
        self.run_mode('stats')

    def test_blob_flags_compile(self):
        """The two blob sources compile with the core's freestanding flags (no libc, no FP/SIMD)."""
        for src in ('core/host/host_mw.c', 'core/target/ps5/ps5_mw_stats.c'):
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-mmx',
                            '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', *INC, '-c', src, '-o', '/dev/null'], check=True, cwd=ROOT)


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--tsan', action='store_true')
    a, rest = ap.parse_known_args()
    TSAN = a.tsan
    unittest.main(argv=[sys.argv[0], *rest])
