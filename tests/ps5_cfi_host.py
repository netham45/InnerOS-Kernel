#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_cfi.c (+ ps5_cfi_route.h) on the fake kernel of tests/ps5_iface_cfi_route_host.py: DMAP slots, kernel_pmap, 4-level page tables, an execute-only (bit 58)
2 MiB leaf holding the landings and readable 4 KiB leaves holding the thunk tables; the fake memory FAULTS (assert) on any read of a leaf the model marks unreadable or write to a read-only page.  Proves: the seven core routes
install together (they share 2 MiB/4 KiB page-table entries) and hand out distinct thunks that are none of the interface module's or loader's, a second route of one id is refused, remove_all restores bytes and
mapping exactly (newest first), refusals change nothing."""
import os
import json
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KERNEL = Path.home() / 'ps5_kernel/kernel_1060.bin'


class CfiHost(unittest.TestCase):
    def test_core_routes(self):
        with tempfile.TemporaryDirectory(prefix='ps5-cfi-', dir=str(ROOT / 'build')) as tmp:
            golden = Path(tmp) / 'golden.bin'
            subprocess.run(['python3', str(ROOT / 'tools/ps5-fw-table-gen.py'), '--check', '--golden-table', str(golden)], check=True, timeout=30)
            binary = Path(tmp) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-I', str(ROOT / 'core/target/ps5'), '-I', str(ROOT / 'core/include'),
                            '-I', str(ROOT / 'core/entry'), '-I', str(ROOT / 'tests'), str(ROOT / 'tests/ps5_cfi_host.c'), str(ROOT / 'core/target/ps5/ps5_cfi.c'), str(ROOT / 'core/target/ps5/ps5_fw.c'), '-o', str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=10, env={**os.environ, 'PS5_FW_GOLDEN_TABLE': str(golden)})

    @unittest.skipUnless(KERNEL.exists(), 'no kernel image')
    def test_specs_match_the_image(self):
        """Every core route spec (read-only against kernel_1060.bin, raw offsets): the thunk lies in its table, is `e9 rel32 cc cc cc` to the spec's landing, and the landing is 32 x int3."""
        records = json.loads((ROOT / 'ps5/fw/registry.json').read_text())['records']
        by_id = {row['id']: row['value'] for row in records}
        specs = [tuple(int(by_id['ps5.cfi.route.core.' + name][field], 16)
                       for field in ('table', 'entries', 'thunk', 'landing'))
                 for name in ('syscall', 'fetch', 'trap', 'retval', 'sendsig', 'dispatch', 'upcall')]
        self.assertEqual(len(specs), 7)
        img = KERNEL.read_bytes()
        for base, entries, thunk, landing in specs:
            rel = int.from_bytes(img[thunk + 1:thunk + 5], 'little', signed=True)
            self.assertTrue(base <= thunk < base + entries * 8 and (thunk - base) % 8 == 0, hex(thunk))
            self.assertTrue(img[thunk] == 0xe9 and img[thunk + 5:thunk + 8] == b'\xcc\xcc\xcc' and thunk + 5 + rel == landing, hex(thunk))
            self.assertEqual(img[landing:landing + 32], b'\xcc' * 32, hex(landing))
        self.assertEqual(len({s[2] for s in specs}), 7)
        self.assertEqual(len({s[3] for s in specs}), 7)

if __name__ == '__main__':
    unittest.main()
