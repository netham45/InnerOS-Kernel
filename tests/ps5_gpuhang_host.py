#!/usr/bin/env python3
"""Host test of core/target/ps5_diag/ps5_gpuhang.c (the 10.60 GPU hang capture) on a fake kernel image and a fake MMIO register file: the trigger (no dump while the CP moves or the GUI is idle,
one dump after 1.5 s unchanged, re-arm), pointer validation, the wave select/restore order and the line formats."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class GpuHangHost(unittest.TestCase):
    def test_fake_mmio(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='ps5-gpuhang-', dir=str(ROOT / 'build')) as tmp:
            golden = Path(tmp) / 'golden.bin'
            subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check', '--golden-table', str(golden)], check=True, timeout=30)
            binary = Path(tmp) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wmissing-prototypes', '-DPS5_HOST_TEST=1',
                            '-I', str(ROOT / 'core/target/ps5'), '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'), '-I', str(ROOT / 'tests'),
                            str(ROOT / 'tests/ps5_gpuhang_host.c'), str(ROOT / 'core/target/ps5_diag/ps5_gpuhang.c'), str(ROOT / 'core/target/ps5/ps5_fw.c'),
                            '-o', str(binary)], check=True, timeout=120)
            run = subprocess.run([str(binary)], timeout=30, capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(run.returncode, 0, run.stderr[-3000:])
            self.assertIn('ps5_gpuhang_host ok', run.stdout)


if __name__ == '__main__':
    unittest.main()
