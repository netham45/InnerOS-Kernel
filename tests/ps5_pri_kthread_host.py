#!/usr/bin/env python3
"""Host test of the default LKL_PRI_KTHREAD policy of core/target/ps5/ps5_pri.c: every LKL kthread (the IRQ pump included) is moved from Sony's kernel priority 68 to the real-time level 680 at its start, a build with no
priority flag has it; its build rules; the release flags put the lease ceiling and the halt boost at the same level (680)."""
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
            r = subprocess.run(CC + ['-Itests'] + INC + [str(ROOT / 'tests/ps5_pri_kthread_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_pri_kthread_host: ok', r.stdout)

    def test_rules(self):
        for flags, msg in ((['-DLKL_PRI_KTHREAD=68'], 'user range'), (['-DLKL_PRI_KTHREAD=255'], 'user range'), (['-DLKL_PRI_KTHREAD=720'], 'better than the guests'),
                           (['-DLKL_PRI_KTHREAD=680', '-DLKL_PRI_ELEVATE=400'], 'mutually exclusive'), (['-DLKL_PRI_KTHREAD=680', '-DLKL_PRI_CLAMP=720'], 'mutually exclusive')):
            r = subprocess.run(CC + flags + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
            self.assertNotEqual(r.returncode, 0, flags)
            self.assertIn(msg, r.stderr)

    def test_default_on(self):
        """no flag at all: the policy is compiled in at the real-time level; the experiments that set kthread priorities themselves switch it off, and so does an explicit 0"""
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        self.assertIn('#define LKL_PRI_REALTIME 680', src)
        self.assertIn('#define LKL_PRI_KTHREAD LKL_PRI_REALTIME', src)
        for flags in (['-DLKL_PRI_ELEVATE=400'], ['-DLKL_PRI_CLAMP=720'], ['-DLKL_PRI_KTHREAD=0']):
            r = subprocess.run(CC + flags + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)

    def test_release_flags_at_realtime(self):
        env = (ROOT / 'ps5/release/core.env').read_text()
        self.assertIn('-DLKL_PRI_CEILING=680', env)
        self.assertIn('-DLKL_PRI_HALT_BOOST=680', env)
        self.assertNotIn('-DLKL_PRI_CEILING=710', env)
        self.assertNotIn('-DLKL_PRI_HALT_BOOST=710', env)
        self.assertNotIn('-DLKL_PRI_KTHREAD', env)        # the default is the policy: no flag, no knob in the release


if __name__ == '__main__':
    unittest.main()
