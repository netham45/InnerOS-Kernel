#!/usr/bin/env python3
"""Host test of core/target/ps5_diag/ps5_panicdiag.c (the TEMPORARY 10.60 panic diagnostic) on a fake kernel text: install verifies stock bytes first and reads back,
a mismatch or mixed state writes nothing, install is idempotent, remove restores stock exactly, the reader reports panicstr once it is set.  When ~/ps5_kernel/kernel_1060.bin is present
the stock bytes the C test assumes (and every stripped-function hole the stubs use) are also checked against the real image."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'
STOCK = {0x80333f: 'e86ce4ffff0f0b', 0xaff5e0: '554889e5beff0000005de9', 0x802be0: '554889e541574156535089f3e8', 0x42ce46: 'e855838600',
         0x802ffe: 'e85dfa2300', 0x8030c2: 'e85957adff', 0x8030cc: 'e8bf56adff'}


class PanicDiagHost(unittest.TestCase):
    def test_fake_kernel(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='ps5-panicdiag-', dir=str(ROOT / 'build')) as tmp:
            golden = Path(tmp) / 'golden.bin'
            subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check', '--golden-table', str(golden)], check=True, timeout=30)
            binary = Path(tmp) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wmissing-prototypes', '-DPS5_HOST_TEST=1',
                            '-I', str(ROOT / 'core/target/ps5'), '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'), '-I', str(ROOT / 'tests'),
                            str(ROOT / 'tests/ps5_panicdiag_host.c'), str(ROOT / 'core/target/ps5_diag/ps5_panicdiag.c'), str(ROOT / 'core/target/ps5/ps5_fw.c'),
                            '-o', str(binary)], check=True, timeout=120)
            run = subprocess.run([str(binary)], timeout=30, capture_output=True, text=True, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})
            self.assertEqual(run.returncode, 0, run.stderr[-3000:])
            self.assertIn('ps5_panicdiag_host ok', run.stdout)

    @unittest.skipUnless(KERNEL.exists(), 'no kernel image')
    def test_stock_bytes_match_the_image(self):
        img = KERNEL.read_bytes()
        for off, hexbytes in STOCK.items():
            self.assertEqual(img[off:off + len(hexbytes) // 2].hex(), hexbytes, hex(off))
        self.assertEqual(img[0x24030:0x244b0], b"\xcc" * 0x480, 'landing pad hole')


if __name__ == '__main__':
    unittest.main()
