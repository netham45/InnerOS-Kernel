#!/usr/bin/env python3
"""Host test of the default-off LKL_PRI_BORN creation observer of core/target/ps5/ps5_pri.c (histogram of creator -> new-thread tuples, concurrent creators, overflow, no writes) and the default build (no observer, no line)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-pthread']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'


def run(extra):
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
        exe = Path(tmp) / 't'
        r = subprocess.run(CC + extra + ['-Itests'] + INC + [str(ROOT / 'tests/ps5_pri_born_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        assert r.returncode == 0, r.stderr
        golden = Path(tmp) / 'golden.bin'
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
        return subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})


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
            (d / 'ps5_pri.c').write_text(src.replace(a, 'split_born_increment();'))
            exe = d / 't'
            r = subprocess.run(CC + ['-DLKL_PRI_BORN=1', '-DPS5_PRI_BORN_MUTANT', '-Itests', '-I' + str(d)] + INC + [str(ROOT / 'tests/ps5_pri_born_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            golden = d / 'golden.bin'
            subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn('born_calls == 6u + 8000u', result.stderr)


if __name__ == '__main__':
    unittest.main()
