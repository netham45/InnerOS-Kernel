#!/usr/bin/env python3
"""Host test of the always-on per-syscall stage profile: the kernel header (kernel/arch/lkl/include/asm/sysprof.h) compiled alone, and its byte-for-byte parity with the core's mirror.  The report in the
core (`ps5: sysprof`, ps5_prof.c) is tested by tests/ps5_prof_host.py."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']


class Sysprof(unittest.TestCase):
    def test_header_and_mirror(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'sysprof'
            r = subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DLKL_TARGET_PS5=1', *INC, 'tests/lkl_sysprof_host.c', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('lkl_sysprof_host: ok', r.stdout)


if __name__ == '__main__':
    unittest.main()
