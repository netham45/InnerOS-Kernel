#!/usr/bin/env python3
"""Host test of the default-off LKL_PRI_BORN creation observer of core/target/ps5/ps5_pri.c (histogram of creator -> new-thread tuples, concurrent creators, overflow, no writes) and the default build (no observer, no line)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-pthread']


def run(extra):
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
        exe = Path(tmp) / 't'
        r = subprocess.run(CC + extra + INC + [str(ROOT / 'tests/ps5_pri_born_host.c'), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        assert r.returncode == 0, r.stderr
        return subprocess.run([str(exe)], capture_output=True, text=True)


class PriBorn(unittest.TestCase):
    def test_born_on(self):
        r = run(['-DLKL_PRI_BORN=1'])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ps5_pri_born_host: ok', r.stdout)

    def test_born_default_off(self):
        r = run([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ps5_pri_born_host: ok', r.stdout)

    def test_born_mutant(self):
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        a = '__atomic_add_fetch(&born_calls, 1, __ATOMIC_RELAXED);'
        self.assertIn(a, src)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            d = Path(tmp)
            (d / 'ps5_pri.c').write_text(src.replace(a, 'born_calls++;'))      # a racy counter must be caught by the concurrent run
            exe = d / 't'
            r = subprocess.run(CC + ['-DLKL_PRI_BORN=1', '-I' + str(d)] + INC + [str(ROOT / 'tests/ps5_pri_born_host.c'), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            fails = 0
            for _ in range(5):
                fails += subprocess.run([str(exe)], capture_output=True, text=True).returncode != 0
            self.assertGreater(fails, 0, 'a non-atomic calls counter went unnoticed')


if __name__ == '__main__':
    unittest.main()
