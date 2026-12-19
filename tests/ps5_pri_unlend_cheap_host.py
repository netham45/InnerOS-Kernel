#!/usr/bin/env python3
"""Host test of the cheap unlend (core/target/ps5/ps5_pri.c, SMP, ceiling 680): a C transcription of the firmware's sched_unlend_prio / sched_thread_priority / sched_resched (read from the 10.60 and 13.60
images, docs/PS5_UNLEND_CHEAP.md) against the cheap path over 200,000 random scenarios; the end states must be identical.  Mutants: every guard, store and the classification are needed."""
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


def mutants(src):
    p = '        __atomic_fetch_add(&ucs.'
    return [
        ('stopped check removed', '    if (sched_stopped_fn()) {', '    if (0) {'),
        ('state check removed', '    if (*(const volatile unsigned *)(t + PS5_TD_STATE) != ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE)) {', '    if (0) {'),
        ('SMT check removed', '    if (t[ps5_fw(PS5_FW_PS5_OFF_TD_SMT_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT)) {', '    if (0) {'),
        ('stats flag check removed', '    if (*stats_flag != 0) {', '    if (0) {'),
        ('capped thread check removed', '    if (*(const volatile int *)(t + PS5_TD_FLAG5A8) < 0) {', '    if (0) {'),
        ('TDF_NEEDRESCHED not set', '        t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= nr;                 /* TDF_NEEDRESCHED, as the stock path sets it */\n', ''),
        ('pending byte not cleared', '        runq_base[ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING) + (unsigned)cpu] = 0;\n', ''),
        ('cached priority not stored', '        *(volatile unsigned short *)(runq_base + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CACHED_STRIDE)) = np;\n', ''),
        ('cached priority stride ignored', '(unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CACHED_STRIDE)) = np;', '(unsigned long)cpu * 1u) = np;'),
        ('summary word ignored', '(unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) != 0) {', '(unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) != 0 && 0) {'),
        ('summary of CPU 0 read', '(unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) != 0) {', '(unsigned long)0 * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) != 0) {'),
        ('admission result ignored', '        if (!sched_admit_fn(td, cpu, t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)], &flag)) {', '        (void)sched_admit_fn(td, cpu, t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)], &flag);\n        if (0) {'),
        ('admission flag not stored', '        t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] = (unsigned char)((', '        (void)(unsigned char)(('),
        ('TDF_BORROWING not cleared', '    *(volatile unsigned *)(t + PS5_TD_FLAGS) = flags & ~(unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT);', '    *(volatile unsigned *)(t + PS5_TD_FLAGS) = flags;'),
        ('timeshare band ignored', '    if ((base & ~(ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE) - 1u)) == ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE))', '    if (0)'),
        ('raise treated as lowering', '    if (pri == np || pri > np) {', '    if (pri == np) {'),
        ('mode 3 drops an earlier request too', '        if ((mode & 2u) && !had_nr) {', '        if ((mode & 2u) && !(had_nr && 0)) {'),
        ('kill switch ignored', '    if (!(mode & 1u) || sched_resched_fn == NULL || runq_base == NULL)', '    if (sched_resched_fn == NULL || runq_base == NULL)'),
        ('summary fallback does not call the kernel tail', '            sched_resched_fn(td);                                   /* something is queued: the kernel\'s own tail decides (preempt or not) */', '            (void)td;'),
        ('admission fallback does not call the kernel tail', '            sched_resched_fn(td);                                   /* the admission check says this CPU may not keep the thread: the tail switches away */', '            (void)td;'),
        ('hit not counted', '    __atomic_fetch_add(&ucs.hit, 1, __ATOMIC_RELAXED);\n    return 1;', '    return 1;'),
        ('plain not counted', p + 'plain, 1, __ATOMIC_RELAXED);\n', ''),
        ('lend branch not refused', '    if (np >= (unsigned short)PS5_PRI_UNLEND_NONE) {', '    if (0) {'),
    ]


class UnlendCheap(unittest.TestCase):
    def build_run(self, tmp, name, src_text=None):
        test = (ROOT / 'tests/ps5_pri_unlend_cheap_host.c').read_text()
        if src_text is not None:
            p = Path(tmp) / (name + '_pri.c')
            p.write_text(src_text)
            test = test.replace('#include "ps5_pri.c"', '#include "%s"' % p)
        c = Path(tmp) / (name + '.c')
        c.write_text(test)
        exe = Path(tmp) / name
        r = subprocess.run(CC + ['-Itests'] + INC + ['-I' + str(ROOT / 'core/target/ps5'), str(c), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
        self.assertEqual(r.returncode, 0, r.stderr[-800:])
        return subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp), timeout=120)

    def test_equivalence(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            r = self.build_run(tmp, 'clean')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_pri_unlend_cheap_host: ok', r.stdout)

    def test_mutants(self):
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        survivors = []
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            for i, (name, old, new) in enumerate(mutants(src)):
                self.assertEqual(src.count(old), 1, name)
                r = self.build_run(tmp, 'm%d' % i, src.replace(old, new, 1))
                if r.returncode == 0:
                    survivors.append(name)
        self.assertEqual(survivors, [], 'surviving mutants')


if __name__ == '__main__':
    unittest.main()
