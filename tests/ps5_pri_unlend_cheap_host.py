#!/usr/bin/env python3
"""Host test of the cheap unlend (core/target/ps5/ps5_pri.c, SMP, ceiling 680): a C transcription of the firmware's sched_unlend_prio / sched_thread_priority / sched_resched (read from the 10.60 and 13.60
images, docs/PS5_UNLEND_CHEAP.md) against the cheap path over 200,000 random scenarios, and every x86-TSO interleaving of the release with another CPU's enqueue.  The same preemptions, the same end
state, and no reschedule request but a pending one.  And the priority of a thread that sleeps in a call and wakes ahead of the computing ones.  Mutants: every guard, store, the fence, the order of the reads and the classification are needed."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST', '-DLKL_SMP=1', '-DLKL_PRI_CEILING=680',
      '-DLKL_PRI_GUEST=740', '-DLKL_PRI_KTHREAD=0']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'


def golden(tmp):
    path = Path(tmp) / 'golden.bin'
    if not path.exists():
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(path)], check=True, cwd=ROOT)
    return {**os.environ, 'PS5_FW_GOLDEN_TABLE': str(path)}


def mutants(src):
    lock = '    if (!runq_settled()) {                                          /* an enqueue may be half done */'
    cached = '    PS5_RQ_STORE16(runq_base + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CACHED_STRIDE), np);\n'
    fifo = '    if ((*(const volatile unsigned short *)(t + PS5_TD_PRI_CLASS) & (PS5_CLASS_RT_FIFO ^ PS5_CLASS_RT_RR)) != 0 && (runq_word(blk, np) & runq_bit(np)) != 0)'
    nr = '        t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= (unsigned char)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);\n    return 1;'
    # the decision from the lock check to the bitmap reads, and the same with the reads moved before the lock check
    chain = src[src.index(lock):src.index('        PRI_ADD(ucs.fb_better')]
    early = ('    summary = PS5_RQ_LOAD64(blk);\n    const unsigned long long word = runq_word(blk, np);\n' +
             chain.replace('(summary = PS5_RQ_LOAD64(blk)) != 0 &&', 'summary != 0 &&').replace('(runq_word(blk, np) & (runq_bit(np) - 1u))', '(word & (runq_bit(np) - 1u))'))
    return [
        ('stopped check removed', '    if (sched_stopped_fn()) {', '    if (0) {'),
        ('state check removed', '    if (*(const volatile unsigned *)(t + PS5_TD_STATE) != ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE)) {', '    if (0) {'),
        ('SMT check removed', '    if (t[ps5_fw(PS5_FW_PS5_OFF_TD_SMT_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT)) {', '    if (0) {'),
        ('stats flag check removed', '    if (*stats_flag != 0) {', '    if (0) {'),
        ('capped thread check removed', '    if (*(const volatile int *)(t + PS5_TD_FLAG5A8) < 0) {', '    if (0) {'),
        ('the stock request set again', '    *(volatile unsigned short *)(t + PS5_TD_PRIORITY) = np;\n    /* sched_resched(td)', '    *(volatile unsigned short *)(t + PS5_TD_PRIORITY) = np;\n    t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= (unsigned char)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);\n    /* sched_resched(td)'),
        ('a pending request dropped', fifo, '    t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] &= (unsigned char)~ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);\n' + fifo),
        ('a FIFO thread with an equal queued does not yield', nr, '        (void)0;\n    return 1;'),
        ('every class yields to an equal', fifo, '    if ((runq_word(blk, np) & runq_bit(np)) != 0)'),
        ('pending byte not cleared', '    PS5_RQ_STORE8(runq_base + ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING) + (unsigned)cpu, 0);\n', ''),
        ('cached priority not stored', cached, ''),
        ('cached priority stride ignored', '(unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CACHED_STRIDE), np);', '(unsigned long)cpu * 1u, np);'),
        ('no fence', '    PS5_RQ_FENCE();\n', ''),
        ('priority stored after the fence', cached + '    PS5_RQ_FENCE();\n', '    PS5_RQ_FENCE();\n' + cached),
        ('run queue lock ignored', lock, '    if (0) {'),
        ('the holder taken for gone', '    return 0;\n}\n\n/* td is the current thread with its thread lock held.', '    return 1;\n}\n\n/* td is the current thread with its thread lock held.'),
        ('bitmaps read before the lock word', chain, early),
        ('lock held does not call the kernel tail', '        PRI_ADD(ucs.fb_locked, 1);\n        sched_resched_fn(td);', '        PRI_ADD(ucs.fb_locked, 1);'),
        ('better groups ignored', '((summary & ((1ull << (np >> ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT))) - 1u)) != 0 ||', '(0 ||'),
        ('better priorities in the group ignored', '|| (runq_word(blk, np) & (runq_bit(np) - 1u)) != 0)) {', '|| 0)) {'),
        ('an equal priority counted as better', '(runq_word(blk, np) & (runq_bit(np) - 1u)) != 0)) {', '(runq_word(blk, np) & ((runq_bit(np) << 1) - 1u)) != 0)) {'),
        ('anything queued goes to the kernel', '    } else if ((summary = PS5_RQ_LOAD64(blk)) != 0 &&', '    } else if ((summary = PS5_RQ_LOAD64(blk)) != 0 ||'),
        ('summary of CPU 0 read', '    blk = runq_base + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);', '    blk = runq_base;'),
        ('admission result ignored', '    } else if (!sched_admit_fn(td, cpu, t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)], &flag)) {', '    } else if (!sched_admit_fn(td, cpu, t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)], &flag) && 0) {'),
        ('admission flag not stored', '        t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] = (unsigned char)((', '        (void)(unsigned char)(('),
        ('yield not recorded', "kt->pri_yield = (((const volatile unsigned char *)td)[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT)) != 0;", 'kt->pri_yield = 0;'),
        ('release outside the thread lock', '        ki->thread_lock_flags_(td, 0, "lkl", 0);\n#ifdef LKL_SMP\n        if (sleeps && ', '#ifdef LKL_SMP\n        if (sleeps && '),
        ('TDF_BORROWING not cleared', '    *(volatile unsigned *)(t + PS5_TD_FLAGS) = flags & ~(unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT);', '    *(volatile unsigned *)(t + PS5_TD_FLAGS) = flags;'),
        ('timeshare band ignored', '    if ((base & ~(ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE) - 1u)) == ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE))', '    if (0)'),
        ('raise treated as lowering', '    if (pri == np || pri > np) {', '    if (pri == np) {'),
        ('kill switch ignored', '    if (mode == 0 || sched_resched_fn == NULL || runq_base == NULL)', '    if (sched_resched_fn == NULL || runq_base == NULL)'),
        ('better fallback does not call the kernel tail', '        sched_resched_fn(td);                                   /* something better is queued', '        (void)td;                                               /* something better is queued'),
        ('admission fallback does not call the kernel tail', '        sched_resched_fn(td);                                   /* the admission check says', '        (void)td;                                               /* the admission check says'),
        ('hit not counted', '        __atomic_fetch_add(summary != 0 ? &PRI_COUNT(ucs.queued) : &PRI_COUNT(ucs.hit), 1, __ATOMIC_RELAXED);\n', ''),
        ('plain not counted', '        PRI_ADD(ucs.plain, 1);\n', ''),
        ('a sleeper gives the whole lend back', '        if (sleeps && wake_lend(td, kt, sleeps == PS5_PRI_SITE_BLOCKED)) {', '        if (0 && sleeps && wake_lend(td, kt, sleeps == PS5_PRI_SITE_BLOCKED)) {'),
        ('every release lowers instead of ending', '        if (sleeps && wake_lend(td, kt, sleeps == PS5_PRI_SITE_BLOCKED)) {', '        if (wake_lend(td, kt, 1)) {'),
        ('the wake lend not ended', ' || (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED) & PRI_SLEPT_WAKE))', ')'),
        ('a woken holder still marked as asleep', '                __atomic_store_n(&kt->pri_slept, PRI_SLEPT_LENT, __ATOMIC_RELEASE);', '                (void)0;'),
        ('a real-time thread sleeps at the wake level', ' || *(const volatile unsigned short *)(t + PS5_TD_BASE_PRI) != LKL_PRI_GUEST)', ')'),
        ('the wake guard ignored', '    if (!lkl_wake_first(', '    if (0 && !lkl_wake_first('),
        ('the wake kill switch ignored', '    if (__atomic_load_n(&wake_mode, __ATOMIC_RELAXED) == 0 || runq_base == NULL ||', '    if (runq_base == NULL ||'),
        ('the line of CPU 0 read', '    blk = runq_base + (unsigned long)here * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);\n    if (!lkl_wake_first', '    blk = runq_base;\n    if (!lkl_wake_first'),
        ('any thread that sleeps wakes first', 'wake_lend(td, kt, sleeps == PS5_PRI_SITE_BLOCKED)', 'wake_lend(td, kt, 1)'),
        ('a sleep of another kind counted as running', 'site == PS5_PRI_SITE_RELEASED ? 0 : site', 'site == PS5_PRI_SITE_BLOCKED ? site : 0'),
        ('what it ran is not counted', 'kt->pri_woke != 0 ? now - kt->pri_woke : 0', '0'),
        ('one account for the lines of all CPUs', 'lkl_wake_first(&wake_line[here % LKL_BOOT_MAX_CPUS].l', 'lkl_wake_first(&wake_line[0].l'),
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
