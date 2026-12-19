#!/usr/bin/env python3
"""Host test of the default-off LKL_PRI_GUEST (born priority) and LKL_PRI_RESCUE (starved lease holder lent a priority) policies of core/target/ps5/ps5_pri.c; mutual exclusion; a default build has neither."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/dev', '-Icore/host', '-Icore/entry', '-Icore/mm', '-Icore/vec', '-Icore/bridge', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']
CC = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_TARGET_PS5=1', '-DPS5_PRI_HOST']
FW = ROOT / 'core/target/ps5/ps5_fw.c'
GEN = ROOT / 'tools/ps5-fw-table-gen.py'

def golden(tmp):
    path = Path(tmp) / 'golden.bin'
    if not path.exists():
        subprocess.run([sys.executable, str(GEN), '--check', '--golden-table', str(path)], check=True, cwd=ROOT)
    return {**os.environ, 'PS5_FW_GOLDEN_TABLE': str(path)}


class PriGuest(unittest.TestCase):
    def build_run(self, flags, name):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / name
            r = subprocess.run(CC + ['-DLKL_PRI_KTHREAD=0'] + flags + ['-Itests'] + INC + [str(ROOT / 'tests/ps5_pri_guest_host.c'), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)       # these tests are of the guest / rescue / ceiling / halt policies alone; the default kthread policy has tests/ps5_pri_kthread_host.py
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('ps5_pri_guest_host: ok', r.stdout)

    def test_guest(self):
        self.build_run(['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], 'guest')

    def test_guest_rr(self):
        self.build_run(['-DLKL_PRI_GUEST=740', '-DLKL_PRI_GUEST_RR=1', '-DRR_TEST'], 'rr')

    def test_rr_needs_guest(self):
        r = subprocess.run(CC + ['-DLKL_PRI_GUEST_RR=1'] + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('needs LKL_PRI_GUEST', r.stderr)

    def test_halt_boost(self):
        self.build_run(['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], 'haltboost')

    def test_halt_boost_rules(self):
        for flags, msg in ((['-DLKL_PRI_HALT_BOOST=68'], 'user range'), (['-DLKL_PRI_HALT_BOOST=720'], 'better than the guests'), (['-DLKL_PRI_HALT_BOOST=680', '-DLKL_PRI_ELEVATE=400'], 'mutually exclusive'), (['-DLKL_PRI_HALT_BOOST=680', '-DLKL_PRI_CLAMP=720'], 'mutually exclusive')):
            r = subprocess.run(CC + flags + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn(msg, r.stderr)

    def test_rescue(self):
        self.build_run(['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], 'rescue')

    def test_ceiling(self):
        self.build_run(['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], 'ceiling')

    def test_ceiling_with_rescue(self):
        self.build_run(['-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DBOTH_TEST', '-DRESCUE_TEST'], 'both')

    def test_smp_overlapping_rescues(self):
        self.build_run(['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710',
                        '-DSMP_RESCUE_TEST'], 'smp-rescue')

    def test_mutants(self):
        """each guard of the two policies is needed: a build without it must fail the host test"""
        src = (ROOT / 'core/target/ps5/ps5_pri.c').read_text()
        cases = [
            ('guest: user priority not stored', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '            *(volatile unsigned short *)(b + PS5_TD_USER_PRI) = (unsigned short)LKL_PRI_GUEST;\n', ''),
            ('guest: capped thread not refused', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '        if (n.flag < 0) {', '        if (0) {'),
            ('guest: a worse thread is improved', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '} else if (n.base >= (unsigned)LKL_PRI_GUEST && n.user >= (unsigned)LKL_PRI_GUEST && n.pri >= (unsigned)LKL_PRI_GUEST) {', '} else if (0) {'),
            ('guest: nice band not flat', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '            if (map[i].share && !ps5_guest_nice_strict())', '            if (0)'),
            ('guest: SCHED_IDLE band not flat', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '        { 240, 240, 765, 765, 1 },', '        { 240, 240, 765, 765, 0 },'),
            ('guest: real-time band flattened', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '        { 1, 101, 719, 711, 0 },', '        { 1, 101, 719, 711, 1 },'),
            ('guest: ps5_nice_prio switch ignored', ['-DLKL_PRI_GUEST=740', '-DGUEST_TEST'], '            if (map[i].share && !ps5_guest_nice_strict())', '            if (map[i].share)'),
            ('rescue: lend never ended', ['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], '            sched_unlend_fn(td, (unsigned)PS5_PRI_UNLEND_NONE);\n            __atomic_store_n(&rescued, NULL', '            __atomic_store_n(&rescued, NULL'),
            ('rescue: no state re-check under the thread lock', ['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], '    if ((st == PS5_RUNSTATE_CAN_RUN || st == PS5_RUNSTATE_RUNQ) &&\n        vec_ktask_registered(td)) {', '    if ((void)st, vec_ktask_registered(td)) {'),
            ('rescue: lends on the first Q tick', ['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], '    if (++rq.run < LKL_PRI_RESCUE_TICKS ||', '    if (++rq.run < 1 ||'),
            ('rescue: more than one lend at a time', ['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], '    if (__atomic_load_n(&rescued, __ATOMIC_ACQUIRE) != NULL) {   /* one lend', '    if (0) {   /* one lend'),
            ('rr: class never stored', ['-DLKL_PRI_GUEST=740', '-DLKL_PRI_GUEST_RR=1', '-DRR_TEST'], '            *(volatile unsigned short *)(b + PS5_TD_PRI_CLASS) = (unsigned short)PS5_CLASS_RT_RR;\n', ''),
            ('rr: any class is converted', ['-DLKL_PRI_GUEST=740', '-DLKL_PRI_GUEST_RR=1', '-DRR_TEST'], '        if (n.cls == PS5_CLASS_RT_FIFO) {', '        if (1) {'),
            ('rr: only threads that took the priority path get the class', ['-DLKL_PRI_GUEST=740', '-DLKL_PRI_GUEST_RR=1', '-DRR_TEST'], '        if (n.cls == PS5_CLASS_RT_FIFO) {', '        if (n.cls == PS5_CLASS_RT_FIFO && n.base < (unsigned)LKL_PRI_GUEST) {'),
            ('rr: the priority is lowered with the class', ['-DLKL_PRI_GUEST=740', '-DLKL_PRI_GUEST_RR=1', '-DRR_TEST'], '            *(volatile unsigned short *)(b + PS5_TD_PRI_CLASS) = (unsigned short)PS5_CLASS_RT_RR;\n', '            *(volatile unsigned short *)(b + PS5_TD_PRI_CLASS) = (unsigned short)PS5_CLASS_RT_RR;\n            *(volatile unsigned short *)(b + PS5_TD_PRIORITY) = 600;\n'),
            ('halt: a better thread is lent', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], '        } else if (p.pri <= (unsigned)LKL_PRI_HALT_BOOST) { /* already as good', '        } else if (0) { /* already as good'),
            ('halt: a capped thread is lent', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], '        if ((unsigned)p.flag >> 31) {                       /* sched_lend_prio would cap it at 255: never over-boost */\n            __atomic_fetch_add(&hb.refused', '        if (0) {\n            __atomic_fetch_add(&hb.refused'),
            ('halt: a kernel-lent thread is lent', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], '        } else if (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)) { /* the kernel lends to it already */', '        } else if (0) {'),
            ('halt: only the first thread', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], '        td = *(void *volatile *)((unsigned char *)td + PS5_TD_PLIST_NEXT);', '        td = NULL;'),
            ('halt: unbounded walk', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], 'while (td != NULL && n < PS5_HALT_BOOST_MAX) {', 'while (td != NULL && n < 100000u) {'),
            ('halt: thread not locked', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], '            ki->thread_lock_flags_(td, 0, "lkl", 0);\n#endif\n            sched_lend_fn(td, (unsigned)LKL_PRI_HALT_BOOST);', '#endif\n            sched_lend_fn(td, (unsigned)LKL_PRI_HALT_BOOST);'),
            ('halt: role ignored', ['-DLKL_PRI_HALT_BOOST=710', '-DHALT_TEST'], '    if (role == LKL_PRI_ROLE_DYING) {\n        halt_boost(td);', '    if (0) {\n        halt_boost(td);'),
            ('rescue: no owner re-check before the thread lock', ['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], '    if (!vec_ktask_registered(td) || ps5_prof_owner_now() != td) {', '    if (0) {'),
            ('rescue: no pinned state check before the thread lock', ['-DLKL_PRI_RESCUE=710', '-DRESCUE_TEST'], '    if (st != PS5_RUNSTATE_CAN_RUN && st != PS5_RUNSTATE_RUNQ) {', '    if (0) {'),
            ('ceiling: never ended at LEAVE', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '        sched_unlend_fn(td, (unsigned)PS5_PRI_UNLEND_NONE);\n        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);\n        __atomic_store_n(&kt->pri_slept, 0u', '        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);\n        __atomic_store_n(&kt->pri_slept, 0u'),
            ('ceiling: a better thread is lent (locked guard)', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '    if (p.pri <= (unsigned)LKL_PRI_CEILING) {', '    if (0) {'),
            ('ceiling: a capped thread is lent', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '    if ((unsigned)p.flag >> 31) {                           /* sched_lend_prio would cap it at 255: never over-boost */', '    if (0) {'),
            ('ceiling: a kernel-lent thread is skipped (the old rule)', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '        __atomic_fetch_add(&ce.over, 1, __ATOMIC_RELAXED);\n    }', '        __atomic_fetch_add(&ce.borrowed, 1, __ATOMIC_RELAXED);\n        return;\n    }'),
            ('ceiling: a non-endpoint thread is lent', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '    if (kt == NULL) {                                       /* not an endpoint thread', '    if (0) {                                       /* not an endpoint thread'),
            ('ceiling: LEAK not counted as leaked', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '    __atomic_fetch_add(leaked ? &ce.leaked : &ce.ended, 1, __ATOMIC_RELAXED);', '    __atomic_fetch_add(&ce.ended, 1, __ATOMIC_RELAXED);'),
            ('ceiling: leak not attributed to its site', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '            __atomic_fetch_add(&ce.leak_site[site], 1, __ATOMIC_RELAXED);', '            __atomic_fetch_add(&ce.leak_site[site * 0u], 1, __ATOMIC_RELAXED);'),
            ('ceiling: leaker not recorded', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '            if (slot < CE_LEAKS) {', '            if (slot > 99u) {'),
            ('ceiling: site not recorded', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '(unsigned)(site >= 1 && site <= 3 ? site : 0) | 4u', '4u'),
            ('ceiling: lend without the flag', ['-DLKL_PRI_CEILING=710', '-DCEILING_TEST'], '    __atomic_store_n(&kt->pri_slept, (unsigned)(site >= 1 && site <= 3 ? site : 0) | 4u, __ATOMIC_RELEASE);', '    (void)site;'),
            ('ceiling smp: acquisition does not lend', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '    if (site == PS5_PRI_SITE_ACQUIRED) {', '    if (site == PS5_PRI_SITE_ACQUIRED + 100) {'),
            ('ceiling smp: release does not restore', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '            ceiling_end(td, 0);                             /* returns without', '            (void)td;                             /* returns without'),
            ('ceiling smp: acquisition of a lent thread is not lock-free', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '        if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED)) {\n            if (!(__atomic_load_n', '        if (0) {\n            if (!(__atomic_load_n'),
            ('ceiling smp: a lent holder at the ceiling is locked again', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '*(const volatile unsigned short *)((const volatile char *)td + PS5_TD_PRIORITY) <= (unsigned short)LKL_PRI_CEILING)\n', '0)\n'),
            ('ceiling smp: a holder whose lend the kernel undid is not lent again', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '            relent = 1;\n', '            return;\n'),
            ('ceiling smp: a kernel-lent holder is skipped (the old rule)', ['-DLKL_SMP=1', '-DLKL_PRI_CEILING=710', '-DLKL_PRI_RESCUE=710', '-DSMP_RESCUE_TEST'], '        __atomic_fetch_add(&ce.over, 1, __ATOMIC_RELAXED);\n    }', '        __atomic_fetch_add(&ce.borrowed, 1, __ATOMIC_RELAXED);\n        goto unlock;\n    }'),
        ]
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            for i, (name, flags, old, new) in enumerate(cases):
                self.assertEqual(src.count(old), 1, name)
                mut = Path(tmp) / ('m%d.c' % i)
                test = (ROOT / 'tests/ps5_pri_guest_host.c').read_text().replace('#include "ps5_pri.c"', '#include "%s"' % (Path(tmp) / ('p%d.c' % i)))
                (Path(tmp) / ('p%d.c' % i)).write_text(src.replace(old, new, 1))
                mut.write_text(test)
                exe = Path(tmp) / ('m%d' % i)
                r = subprocess.run(CC + ['-DLKL_PRI_KTHREAD=0'] + flags + ['-Itests'] + INC + ['-I' + str(ROOT / 'core/target/ps5'), str(mut), str(FW), '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
                self.assertEqual(r.returncode, 0, name + ': ' + r.stderr[-400:])
                done = subprocess.run([str(exe)], capture_output=True, text=True, env=golden(tmp))
                self.assertNotEqual(done.returncode, 0, 'mutant survived: ' + name)

    def test_exclusive(self):
        for other in ('-DLKL_PRI_ELEVATE=400', '-DLKL_PRI_CLAMP=720'):
            r = subprocess.run(CC + ['-DLKL_PRI_RESCUE=710', other] + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', '/dev/null'], capture_output=True, text=True, cwd=ROOT)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('mutually exclusive', r.stderr)

    def test_default_build_has_neither(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            obj = Path(tmp) / 'pri.o'
            r = subprocess.run(CC + INC + ['-c', 'core/target/ps5/ps5_pri.c', '-o', str(obj)], capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr)
            syms = subprocess.run(['nm', str(obj)], capture_output=True, text=True).stdout
            self.assertNotIn('rescued', syms)
            self.assertNotIn('sched_user_fn', syms)


if __name__ == '__main__':
    unittest.main()
