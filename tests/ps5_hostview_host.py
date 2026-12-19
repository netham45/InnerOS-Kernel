#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_hostview.c (the user's view of the file tree for the PS5 host file backend): the controller's root / jail root vnodes and credentials under a
calling thread on a mock kernel; reference balance, nesting, refusals (busy list lock, no controller, shared table, full table) and a multi-thread stress; plain and TSAN."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Icore/target/ps5', '-Icore/include', '-Ikernel/arch/lkl/include']


class HostView(unittest.TestCase):
    def build_run(self, extra):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'hv'
            r = subprocess.run(CC + extra + ['tests/ps5_hostview_host.c', 'core/target/ps5/ps5_hostview.c', '-lpthread', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run((['setarch', '-R'] if 'thread' in ' '.join(extra) else []) + [str(exe)], capture_output=True, text=True)       # TSAN dislikes some ASLR layouts
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_hostview_host: ok', r.stdout)

    def test_plain(self):
        self.build_run([])

    def test_tsan(self):
        self.build_run(['-fsanitize=thread'])

    def test_asan(self):
        self.build_run(['-fsanitize=address,undefined'])


if __name__ == '__main__':
    unittest.main()
