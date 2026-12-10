#!/usr/bin/env python3
"""Host test of the PS5 profile (core/target/ps5/ps5_prof.c): classification/folding with a mocked lease, window lines, dump line lengths with worst-case counters and the ring budget."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']


class Prof(unittest.TestCase):
    def run_prof(self, *variant):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 't'
            subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DLKL_PROF_GROUPS=63', '-DLKL_SWTRACE=1', '-DLKL_EPT_PROBE=1', *variant, '-Itests', *INC, 'tests/ps5_prof_host.c', 'core/target/ps5/ps5_fw.c', '-o', str(exe)], check=True, cwd=ROOT)
            golden = Path(tmp) / 'golden.bin'
            subprocess.run([sys.executable, 'tools/ps5-fw-table-gen.py', '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
            done = subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(done.returncode, 0, done.stdout)
            self.assertIn(' 0 failures', done.stdout)

    def test_prof(self):
        self.run_prof()

    def test_prof_smp(self):
        self.run_prof('-DLKL_SMP=1')

    def test_prof_pf(self):
        self.run_prof('-DLKL_PF=1')

    def test_prof_pf_smp(self):
        self.run_prof('-DLKL_PF=1', '-DLKL_SMP=1')

    def test_blob_flags_compile(self):
        subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx',
                        '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', '-DLKL_PROF_GROUPS=63', '-DLKL_SWTRACE=1', '-DLKL_EPT_PROBE=1', *INC, '-c', 'core/target/ps5/ps5_prof.c', '-o', '/dev/null'], check=True, cwd=ROOT)


if __name__ == '__main__':
    unittest.main()
