#!/usr/bin/env python3
"""Host test of the function-level timers: core/host/host_ft.c (site table, histogram, max/max_tsc, concurrency, overflow) and core/target/ps5/ps5_ft_stats.c (the `ps5: ft` lines)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/host', '-Icore/target/ps5']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter']


class FnTimers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=ROOT / 'build')
        cls.real = Path(cls.tmp.name) / 'real'
        cls.mock = Path(cls.tmp.name) / 'mock'
        subprocess.run(CC + INC + ['-pthread', 'tests/core_ft_host.c', 'core/host/host_ft.c', 'core/target/ps5/ps5_ft_stats.c', '-o', str(cls.real)], check=True, cwd=ROOT)
        subprocess.run(CC + INC + ['-DFT_STATS_MOCK=1', 'tests/core_ft_host.c', 'core/target/ps5/ps5_ft_stats.c', '-o', str(cls.mock)], check=True, cwd=ROOT)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_mode(self, exe, *args):
        done = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn(' 0 failures', done.stdout)

    def test_sites(self):
        self.run_mode(self.real, 'sites')

    def test_histogram_and_max_tsc(self):
        self.run_mode(self.real, 'hist')

    def test_concurrent_adds(self):
        self.run_mode(self.real, 'conc')

    def test_overflow(self):
        self.run_mode(self.real, 'overflow')

    def test_stats_lines(self):
        self.run_mode(self.mock)

    def test_blob_flags_compile(self):
        for src in ('core/host/host_ft.c', 'core/target/ps5/ps5_ft_stats.c'):
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-mmx', '-mno-sse',
                            '-mno-sse2', '-mno-avx', '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', *INC, '-c', src, '-o', '/dev/null'], check=True, cwd=ROOT)

    def test_blob_object_has_no_libc_calls(self):
        obj = Path(self.tmp.name) / 'o.o'
        for src in ('core/host/host_ft.c', 'core/target/ps5/ps5_ft_stats.c'):
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx',
                            '-msoft-float', *INC, '-c', src, '-o', str(obj)], check=True, cwd=ROOT)
            nm = subprocess.run(['nm', '-u', str(obj)], capture_output=True, text=True, check=True).stdout.split()
            self.assertLessEqual(set(n for n in nm if n != 'U'), {'lkl_ft_snapshot', 'lkl_printf'}, src)


if __name__ == '__main__':
    unittest.main()
