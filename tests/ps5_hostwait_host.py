#!/usr/bin/env python3
"""Host test of the blk host-call wait sampler (core/target/ps5/ps5_hostwait.c): fake struct thread / pcb / kernel-stack memory, the frame walk, bounds rejection, histogram lines, the lock-free
publish protocol and the sampler thread body (tests/ps5_hostwait_host.c); and that the file builds with the PS5 blob's freestanding flags, with and without PF."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
BLOB = ['-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wmissing-prototypes', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-mmx', '-mno-sse',
        '-mno-sse2', '-mno-avx', '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1']


class HostWait(unittest.TestCase):
    def test_host(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 't'
            subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-Wmissing-prototypes', '-DLKL_TARGET_PS5=1',
                            '-DLKL_PF=1', '-Itests', *INC, 'tests/ps5_hostwait_host.c', 'core/target/ps5/ps5_fw.c', '-lpthread', '-o', str(exe)], check=True, cwd=ROOT)
            golden = Path(tmp) / 'golden.bin'
            subprocess.run([sys.executable, 'tools/ps5-fw-table-gen.py', '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
            done = subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            sys.stdout.write(done.stdout)
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            self.assertIn(' 0 failures', done.stdout)

    def test_blob_flags_compile_pf(self):
        subprocess.run(['gcc', *BLOB, '-DLKL_PF=1', *INC, '-c', 'core/target/ps5/ps5_hostwait.c', '-o', '/dev/null'], check=True, cwd=ROOT)

    def test_blob_flags_compile_no_pf(self):
        subprocess.run(['gcc', *BLOB, *INC, '-c', 'core/target/ps5/ps5_hostwait.c', '-o', '/dev/null'], check=True, cwd=ROOT)


if __name__ == '__main__':
    unittest.main()
