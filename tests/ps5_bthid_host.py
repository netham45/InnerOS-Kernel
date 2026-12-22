#!/usr/bin/env python3
"""core/target/ps5/ps5_bthid.c (the controllers Sony's kernel drops, read for the guest) against a model of Sony's Bluetooth stack."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Icore/target/ps5', '-Icore/include', '-Icore/host',
      '-Ikernel/arch/lkl/include']


class BtHid(unittest.TestCase):
    def build_run(self, extra):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'bthid'
            r = subprocess.run(CC + extra + ['tests/ps5_bthid_host.c', 'core/target/ps5/ps5_bthid.c', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_bthid_host: ok', r.stdout)

    def test_plain(self):
        self.build_run([])

    def test_asan(self):
        self.build_run(['-fsanitize=address,undefined'])


if __name__ == '__main__':
    unittest.main()
