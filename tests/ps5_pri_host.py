#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_pri.c (thread priority snapshot + the default-off LKL_PRI_ELEVATE policy) with a mutation check of the policy."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-DLKL_PRI_ELEVATE=400']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'

def golden(tmp):
    path = Path(tmp) / 'golden.bin'
    if not path.exists():
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(path)], check=True, cwd=ROOT)
    return {**os.environ, 'PS5_FW_GOLDEN_TABLE': str(path)}

MUTANTS = [
    ('negative 0x5a8 not refused', 'if (p.flag < 0) {', 'if (0) {'),
    ('already-better threads boosted', 'if (p.pri <= (unsigned)LKL_PRI_ELEVATE) {', 'if (0) {'),
    ('bind reads kernel text', '    ki = imp;\n    lkl_printf("ps5: pri bind text', '    ki = imp; if (*(volatile unsigned char *)text_base) state = "x";\n    lkl_printf("ps5: pri bind text'),
    ('entry uses sched_prio, not lend', '        sched_lend_fn(td, (unsigned)LKL_PRI_ELEVATE);', '        sched_prio_fn(td, (unsigned)LKL_PRI_ELEVATE);'),
    ('leave does not unlend',
     '    if (role == LKL_PRI_ROLE_LEAVE) {\n        ki->thread_lock_flags_(td, 0, "lkl", 0);\n        sched_unlend_fn(td, PS5_PRI_UNLEND_NONE);',
     '    if (role == LKL_PRI_ROLE_LEAVE) {\n        ki->thread_lock_flags_(td, 0, "lkl", 0);'),
    ('leave without the thread lock', '    if (role == LKL_PRI_ROLE_LEAVE) {\n        ki->thread_lock_flags_(td, 0, "lkl", 0);', '    if (role == LKL_PRI_ROLE_LEAVE) {'),
    ('kernel lend not respected', 'if (r && (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT))) {', 'if (0) {'),
    ('entry does not report the lend', '    return r;\n}', '    return 0;\n}'),
    ('entry / kthread boost without the thread lock', '    ki->thread_lock_flags_(td, 0, "lkl", 0);\n    if (r)', '    if (r)'),
    ('entry unlock of a stale lock word', 'ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);     /* td_lock', 'ki->mtx_unlock_spin_flags_((void *)0x1000, 0, "lkl", 0);     /* td_lock'),
    ('leave unlock of a stale lock word', '        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);\n        dt', '        ki->mtx_unlock_spin_flags_((void *)0x1000, 0, "lkl", 0);\n        dt'),
    ('unlock the mutex instead of its lock word', 'return (void *)((unsigned char *)*(void *volatile *)td + PS5_MTX_LOCK_OFF);', 'return *(void *volatile *)td;'),
    ('role split lost', 'const unsigned r = role == LKL_PRI_ROLE_ENTRY;', 'const unsigned r = 1;'),
    ('missing imports not checked', 'if (imp == NULL || imp->thread_lock_flags_ == NULL || imp->mtx_unlock_spin_flags_ == NULL) {', 'if (0) {'),
    ('owner overflow uncounted', '        own_other++;\n', ''),
    ('kthread cap dropped', 'if (s->thr_shown < 24u) {', 'if (1) {'),
]


def build(src_text, tmp, name):
    d = Path(tmp) / name
    d.mkdir()
    (d / 'ps5_pri.c').write_text(src_text)
    exe = d / 't'
    r = subprocess.run(CC + ['-I' + str(d), '-Itests'] + INC + [str(ROOT / 'tests/ps5_pri_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
    return r, exe


class Pri(unittest.TestCase):
    def test_pri(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            r, exe = build((ROOT / 'core/target/ps5/ps5_pri.c').read_text(), tmp, 'real')
            self.assertEqual(r.returncode, 0, r.stderr)
            done = subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp))
            self.assertEqual(done.returncode, 0, done.stdout)
            self.assertIn(' 0 failures', done.stdout)

    def test_mutants(self):
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            for i, (name, old, new) in enumerate(MUTANTS):
                self.assertEqual(src.count(old), 1, name)
                r, exe = build(src.replace(old, new, 1), tmp, 'm%d' % i)
                if r.returncode != 0:
                    self.fail('mutant %s does not build: %s' % (name, r.stderr[-300:]))
                done = subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp))
                self.assertNotEqual(done.returncode, 0, 'mutant survived: ' + name)

    def test_blob_flags_compile(self):
        for knob in ('0', '400'):
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC', '-mno-red-zone', '-mno-sse', '-mno-mmx', '-mno-avx',
                            '-msoft-float', '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', '-DLKL_PRI_ELEVATE=' + knob, *INC, '-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], check=True, cwd=ROOT)


if __name__ == '__main__':
    unittest.main()
