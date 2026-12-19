#!/usr/bin/env python3
"""Host test of the lease ceiling's lock-free decisions and cycle counters (core/target/ps5/ps5_pri.c, SMP, ceiling 680, no rescue): an endpoint already at the ceiling or better is neither locked nor lent, a re-acquire
inside a covered hold takes no lock, `ps5: pri ceiling cycles` counts the locked decisions and ends.  Mutants: each guard is needed."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-DLKL_SMP=1', '-DLKL_PRI_CEILING=680',
      '-DLKL_PRI_KTHREAD=0']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'


def golden(tmp):
    path = Path(tmp) / 'golden.bin'
    if not path.exists():
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(path)], check=True, cwd=ROOT)
    return {**os.environ, 'PS5_FW_GOLDEN_TABLE': str(path)}


class CeilingEarly(unittest.TestCase):
    def build_run(self, tmp, name, src_text=None):
        test = (ROOT / 'tests/ps5_pri_ceiling_early_host.c').read_text()
        if src_text is not None:
            p = Path(tmp) / (name + '_pri.c')
            p.write_text(src_text)
            test = test.replace('#include "ps5_pri.c"', '#include "%s"' % p)
        c = Path(tmp) / (name + '.c')
        c.write_text(test)
        exe = Path(tmp) / name
        r = subprocess.run(CC + ['-Itests'] + INC + ['-I' + str(ROOT / 'core/target/ps5'), str(c), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        self.assertEqual(r.returncode, 0, r.stderr[-600:])
        return subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp))

    def test_policy(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            r = self.build_run(tmp, 'clean')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_pri_ceiling_early_host: ok', r.stdout)

    def test_mutants(self):
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        cases = [
            ('early-out removed (a better endpoint takes its thread lock)', '    if (*(const volatile unsigned short *)((const volatile char *)td + PS5_TD_PRIORITY) <= (unsigned short)LKL_PRI_CEILING) {\n        __atomic_fetch_add(&ce.better',
             '    if (0) {\n        __atomic_fetch_add(&ce.better'),
            ('lock cycles not counted', '        __atomic_fetch_add(&cec.lock_n, 1, __ATOMIC_RELAXED);\n', ''),
            ('end cycles not counted', '            __atomic_fetch_add(&cec.end_n, 1, __ATOMIC_RELAXED);\n', ''),
            ('re-acquire inside a covered hold locks again', '        if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED)) {\n            if (!(__atomic_load_n', '        if (0) {\n            if (!(__atomic_load_n'),
        ]
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            for i, (name, old, new) in enumerate(cases):
                self.assertEqual(src.count(old), 1, name)
                r = self.build_run(tmp, 'm%d' % i, src.replace(old, new, 1))
                self.assertNotEqual(r.returncode, 0, 'mutant survived: ' + name)


if __name__ == '__main__':
    unittest.main()
