#!/usr/bin/env python3
"""Host test of the periodic `ps5: lease:` lines (core/target/ps5/ps5_lease_stats.c) with a mocked kernel accounting."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LeaseStats(unittest.TestCase):
    def test_lines(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 't'
            subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Icore/include', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/bridge', '-Icore/target/ps5',
                            '-Ikernel/arch/lkl/include', 'tests/ps5_lease_stats_host.c', 'core/target/ps5/ps5_lease_stats.c', '-o', str(exe)], check=True, cwd=ROOT)
            done = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stdout)
            self.assertIn(' 0 failures', done.stdout)

    def test_smp_peek_fail(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 't'
            subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-DLKL_SMP=1', '-Icore/include', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/bridge',
                            '-Icore/target/ps5', '-Ikernel/arch/lkl/include', 'tests/ps5_lease_stats_smp_host.c', 'core/target/ps5/ps5_lease_stats.c', '-o', str(exe)], check=True, cwd=ROOT)
            done = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stdout)
            self.assertIn(' 0 failures', done.stdout)

    def test_blob_flags_compile(self):
        subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-mmx', '-mno-sse',
                        '-mno-sse2', '-mno-avx', '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', '-Icore/include', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include',
                        '-c', 'core/target/ps5/ps5_lease_stats.c', '-o', '/dev/null'], check=True, cwd=ROOT)


if __name__ == '__main__':
    unittest.main()
