"""core/target/ps5/ps5_ds4.c (the DualShock 4 class change) against a model of Sony's gamepad table."""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = ['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-DPS5_DS4_HOST', '-Icore/include', '-Icore/target/ps5', '-Icore/host', '-Ikernel/arch/lkl/include']


class Ds4(unittest.TestCase):
    def build_run(self, extra):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'ds4'
            r = subprocess.run(CC + extra + ['tests/ps5_ds4_host.c', 'core/target/ps5/ps5_ds4.c', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_ds4_host: ok', r.stdout)

    def test_plain(self):
        self.build_run([])

    def test_asan(self):
        self.build_run(['-fsanitize=address,undefined'])


if __name__ == '__main__':
    unittest.main()
