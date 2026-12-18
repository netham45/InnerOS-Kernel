#!/usr/bin/env python3
"""Host test of the default-off LKL_PRI_KTHREAD policy of core/target/ps5/ps5_pri.c (every LKL kthread but the IRQ pump set to 705 at its start, worse than Sony's 68 kthreads and 700 user threads, better than the 710
lease ceiling); its build rules; a default build has no such policy."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'


class PriKthread(unittest.TestCase):
    def test_policy(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            golden = Path(tmp) / 'golden.bin'
            subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(golden)], check=True, cwd=ROOT)
            exe = Path(tmp) / 'kthread'
            r = subprocess.run(CC + ['-DLKL_PRI_KTHREAD=705', '-Itests'] + INC + [str(ROOT / 'tests/ps5_pri_kthread_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_pri_kthread_host: ok', r.stdout)

    def test_rules(self):
        for flags, msg in ((['-DLKL_PRI_KTHREAD=700'], 'must be worse than 700'), (['-DLKL_PRI_KTHREAD=710'], 'better than 710'), (['-DLKL_PRI_KTHREAD=705', '-DLKL_PRI_ELEVATE=400'], 'mutually exclusive'),
                           (['-DLKL_PRI_KTHREAD=705', '-DLKL_PRI_CLAMP=720'], 'mutually exclusive')):
            r = subprocess.run(CC + flags + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn(msg, r.stderr)

    def test_default_off(self):
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        self.assertIn('#define LKL_PRI_KTHREAD 0', src)


if __name__ == '__main__':
    unittest.main()
