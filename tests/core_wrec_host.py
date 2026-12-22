#!/usr/bin/env python3
"""Host test of the per-thread wait recorder (core/vec/vec_wrec.h, core/entry/wrec.c) and its mutants.

    python3 tests/core_wrec_host.py

The real sources are compiled with tests/core_wrec_host.c (the table and the accessors are the test's own; core/vec/test/vec_host.c t_wrec drives the real dispatcher).  Then each mutant of
them must fail the test: the coldest record not the one evicted (the hottest is), a record evicted while the pool still has free ones, the top threads ranked shortest first or by all the time
in entries instead of the busy time, the window's figures not subtracted (since boot), the rows not against the previous window, a futex WAKE counted as a wait, epoll_wait not a voluntary
wait, a wait of any length idle, a voluntary wait a stall of the ring, an ia32 futex / ioctl / poll that is not recognised (a 32-bit game's calls are 1024 + number, arguments in ebx / ecx),
the in-flight entry not cleared, a row replaced by a shorter one, the line queue not paced, the printer ignoring the calibration, and for the count rows (every syscall by number, of any length): the
calls not counted, a fault counted as one, the counter that takes over a number not inheriting the count it replaces or replacing the most called one, the rows ranked by time instead of count, in ms;
and for the entry in flight: not credited to the window, credited whole instead of its part in the window, its credit not carried across windows nor taken back when it ends, a wait credited as busy time,
a parked read not idle.
"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Icore/proc', '-Icore/mm', '-Icore/frame', '-Ikernel/arch/lkl/include']
CFLAGS = ['gcc', '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-fno-builtin-printf', '-DLKL_CORE_TEST=1']

MUTANTS = [
    ('core/vec/vec_wrec.h', 'if (w->total < least) {', 'if (w->total > least || least == ~0ull) {', 'the hottest record is evicted'),
    ('core/entry/wrec.c', 'wr.top[i - 1u].d < d;', 'wr.top[i - 1u].d > d;', 'the top threads are the shortest'),
    ('core/entry/wrec.c', 'wr.prev_tid[slot] == cur.tid && cur.total >= wr.prev_total[slot] && cur.wait_total >= wr.prev_wait[slot]', '0', 'the window is since boot'),
    ('core/entry/wrec.c', 'd = d_in > d_wait ? d_in - d_wait : 0;', 'd = d_in;', 'the threads are ranked by all their time in entries'),
    ('core/vec/vec_wrec.h', 'for (i = 0; i < LKL_WREC_SLOTS; i++) {\n        lkl_u64 cur;', 'for (i = 0; i < LKL_WREC_PROBES; i++) {\n        lkl_u64 cur;', 'a record is evicted while the pool has free ones'),
    ('core/vec/vec_wrec.h', 'case 7: case 23: case 34: case 35: case 61: case 128: case 130: case 230: case 232:', 'case 7: case 23: case 34: case 35: case 61: case 128: case 130: case 230:', 'epoll_wait is not a voluntary wait'),
    ('core/vec/vec_wrec.h', 'int known_wait = wrec_is_wait(kind, nr, a1);', 'int known_wait = dur >= LKL_WREC_ROW_TSC && wrec_is_wait(kind, nr, a1);', 'a very short wait is busy time'),
    ('core/vec/vec_wrec.h', 'int known_wait = wrec_is_wait(kind, nr, a1);', 'int known_wait = dur >= (1ull << 26) && wrec_is_wait(kind, nr, a1);', 'a wait shorter than 42 ms is busy time'),
    ('core/entry/wrec.c', 'if (tg <= 1u || tg == wr.top[i].rec.tid)', 'if (1)', 'the main thread of a ranked thread is not listed'),
    ('core/entry/wrec.c', '        if (dup)\n            continue;\n', '', 'a main thread is listed twice'),
    ('core/entry/wrec.c', '(unsigned long long)(tp->d_in / khz < win_ms ? win_ms - tp->d_in / khz : 0)', '(unsigned long long)win_ms', 'usr_ms ignores the time in entries'),
    ('core/vec/vec_wrec.h', 'if (dur >= LKL_WREC_SLOW_TSC && !known_wait) {', 'if (dur >= LKL_WREC_SLOW_TSC) {', 'a voluntary wait is a stall of the ring'),
    ('core/vec/vec_wrec.h', '    if (wrec_nr_is_futex(nr))\n        return wrec_futex_waits((lkl_u32)a1);\n    switch (nr) {', '    if (wrec_nr_is_futex(nr))\n        return 1;\n    switch (nr) {', 'a futex wake is idle time'),
    ('core/vec/vec_wrec.h', ' || nr == LKL_WREC_NR_IA32 + LKL_WREC_NR_IA32_FUTEX ||', ' ||', 'an ia32 futex is not a futex'),
    ('core/vec/vec_wrec.h', 'return nr == LKL_WREC_NR_IOCTL || nr == LKL_WREC_NR_IA32 + LKL_WREC_NR_IA32_IOCTL;', 'return nr == LKL_WREC_NR_IOCTL;', 'an ia32 ioctl is not an ioctl'),
    ('core/vec/vec_wrec.h', 'case LKL_WREC_NR_IA32 + 168:', 'case LKL_WREC_NR_IA32 + 169:', 'an ia32 poll is not a voluntary wait'),
    ('core/entry/wrec.c', 'if (prev != (const struct lkl_wrec_row *)0) {', 'if (0) {', 'rows are not against the previous window'),
    ('core/vec/vec_wrec.h', 'return op == 0u || op == 6u || op == 9u || op == 11u || op == 13u;', 'return op == 0u || op == 1u || op == 6u || op == 9u || op == 11u || op == 13u;', 'a futex wake is a wait'),
    ('core/vec/vec_wrec.h', '    __atomic_store_n(&w->cur_start, 0, __ATOMIC_RELAXED);\n    w->n++;', '    w->n++;', 'the in-flight entry is not cleared'),
    ('core/vec/vec_wrec.h', 'if (dur > r->total) {', 'if (1) {', 'a shorter key replaces a longer row'),
    ('core/vec/vec_wrec.h', '    if (kind == LKL_WREC_K_SYSCALL)\n        wrec_cnt(w, nr, dur);', '    if (0)\n        wrec_cnt(w, nr, dur);', 'the calls are not counted by number'),
    ('core/vec/vec_wrec.h', '    if (kind == LKL_WREC_K_SYSCALL)\n        wrec_cnt(w, nr, dur);', '    wrec_cnt(w, nr, dur);', 'a fault is counted as a syscall'),
    ('core/vec/vec_wrec.h', 'return res < 0 ? LKL_WREC_FXC_OTHER : res == 0 ? LKL_WREC_FXC_WAKE0 : LKL_WREC_FXC_WAKE1;', 'return LKL_WREC_FXC_WAKE0;', 'a wake that woke someone is counted as one that woke nobody'),
    ('core/vec/vec_wrec.h', 'res == 0 ? LKL_WREC_FXC_WAIT0 : res == -11 ? LKL_WREC_FXC_EAGAIN :', 'res == 0 ? LKL_WREC_FXC_WAIT0 :', 'a wait that found the word changed is an error'),
    ('core/entry/wrec.c', '(unsigned long long)(run / 1000000ull)', '(unsigned long long)(c->user_ns / 1000000ull + 1ull)', 'run_ms is off'),
    ('core/vec/vec_wrec.h', 'w->user_ns += (lkl_u64)(lkl_u32)d * tick_ns;', 'w->user_ns += (lkl_u64)now * tick_ns;', 'the user time is the tick counter, not the ticks since the previous entry'),
    ('core/vec/vec_wrec.h', 'if (w->n != 0 && d > 0 && d < 1000000)', 'if (w->n != 0)', 'a reading behind the baseline adds a wrapped difference'),
    ('core/vec/vec_wrec.h', '    r->key = nr;\n    r->n++;\n    r->total += dur;\n    r->max = dur;', '    r->key = nr;\n    r->n = 1;\n    r->total += dur;\n    r->max = dur;', 'the counter taken over does not inherit the count'),
    ('core/vec/vec_wrec.h', '    r->key = nr;\n    r->n++;\n    r->total += dur;\n    r->max = dur;', '    r->key = nr;\n    r->n++;\n    r->total = dur;\n    r->max = dur;', 'the counter taken over does not inherit the time'),
    ('core/vec/vec_wrec.h', 'if (r->n < w->cnt[least].n)', 'if (r->n > w->cnt[least].n)', 'the most called number is the one replaced'),
    ('core/entry/wrec.c', 'rank = by_n ? (lkl_u64)dn : dt;', 'rank = dt;', 'the count rows are ranked by time'),
    ('core/entry/wrec.c', '(unsigned long long)(pick[k].dt * 1000ull / khz)', '(unsigned long long)(pick[k].dt / khz)', 'the count rows are in ms, not us'),
    ('core/entry/wrec.c', '        if (s != 0 && tsc > s) {', '        if (0) {', 'the entry in flight is not credited to the window'),
    ('core/entry/wrec.c', 'from = s > win_start ? s : win_start;', 'from = s > win_start ? s : s;', 'the entry in flight is credited whole every window'),
    ('core/entry/wrec.c', 'if (cont && wr.fl_start[slot] != 0 && wr.fl_start[slot] != s) {', 'if (0) {', 'the credit of an entry that ended is not taken back'),
    ('core/entry/wrec.c', 'if (wr.fl_wait[slot])\n                d_wait -=', 'if (0)\n                d_wait -=', 'the wait credit of an entry that ended is not taken back'),
    ('core/entry/wrec.c', 'carry = (cont && wr.fl_start[slot] == s ? wr.fl_carry[slot] : 0) + in_fl;', 'carry = in_fl;', 'the credit of an entry in flight is not carried across windows'),
    ('core/entry/wrec.c', '            if (w)\n                d_wait += in_fl;', '            if (0)\n                d_wait += in_fl;', 'a wait in flight is busy time'),
    ('core/entry/wrec.c', ' || (tsc - s >= LKL_WREC_PARK_TSC && wrec_is_park(cur.cur_kind, cur.cur_nr))', '', 'a read parked in flight is busy time'),
    ('core/entry/wrec.c', 'for (n = 0; n < WR_PER_TICK && wr.qn != 0; n++) {', 'for (n = 0; wr.qn != 0; n++) {', 'the queue is not paced'),
    ('core/entry/wrec.c', '    if (tsc_khz == 0)\n        return;', '    if (tsc_khz == 0)\n        tsc_khz = 1;', 'the printer ignores the calibration'),
    ('core/vec/vec_wrec.h', 'if (dur >= LKL_WREC_SLOW_TSC && !known_wait) {', 'if (dur > LKL_WREC_SLOW_TSC && !known_wait) {', 'an entry of exactly the stall length is not an event'),
    ('core/vec/vec_wrec.h', 'int waiting = known_wait || (dur >= LKL_WREC_PARK_TSC && wrec_is_park(kind, nr));', 'int waiting = known_wait;', 'a parked read is busy time'),
    ('core/vec/vec_wrec.h', 'int waiting = known_wait || (dur >= LKL_WREC_PARK_TSC && wrec_is_park(kind, nr));', 'int waiting = known_wait || (dur > LKL_WREC_PARK_TSC && wrec_is_park(kind, nr));', 'a read of exactly the parked length is busy time'),
    ('core/vec/vec_wrec.h', 'if (dur >= LKL_WREC_SLOW_TSC && !known_wait) {', 'if (dur >= LKL_WREC_SLOW_TSC && !waiting) {', 'a parked read is no stall of the ring'),
    ('core/vec/vec_wrec.h', 'nr == 0 || nr == 19 || nr == LKL_WREC_NR_IA32 + 3', 'nr == 0 || nr == 16 || nr == 19 || nr == LKL_WREC_NR_IA32 + 3', 'a long ioctl is parked'),
    ('core/vec/vec_wrec.h', 'case 243: case 288: case 299:', 'case 243: case 299:', 'accept4 is not a voluntary wait'),
    ('core/vec/vec_wrec.h', '== (last >> LKL_WREC_CCX_SHIFT) ? 1u : 2u', '== (last >> LKL_WREC_CCX_SHIFT) ? 2u : 1u', 'the CCX classes are swapped'),
    ('core/vec/vec_wrec.h', '#define LKL_WREC_CCX_SHIFT  3u', '#define LKL_WREC_CCX_SHIFT  2u', 'a CCX of four CPUs'),
    ('core/vec/vec_wrec.h', '    w->left_tsc = 0;\n    w->cpu = cpu + 1u;', '    w->cpu = cpu + 1u;', 'a nested entry ends a user interval'),
    ('core/vec/vec_wrec.h', 'w->vmig += w->vcpu != 0 && w->vcpu != vcpu + 1u;', 'w->vmig += w->vcpu != vcpu + 1u;', 'the first vCPU seen is a change'),
    ('core/entry/wrec.c', '            vmig -= p->vmig;\n', '', 'the vCPU changes are since the start'),
    ('core/entry/wrec.c', '                    ut[q] -= p->ui_t[q];\n', '', 'the user intervals are since the start'),
]


def build_and_run(tmp, name, mutate=None):
    d = Path(tmp) / name
    for rel in ('core/entry/wrec.c', 'core/entry/wrec.h', 'core/vec/vec_wrec.h', 'tests/core_wrec_host.c'):
        (d / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(ROOT / rel, d / rel)
    if mutate:
        rel, old, new, label = mutate
        text = (d / rel).read_text()
        if old not in text:
            raise AssertionError(f'mutant "{label}": the text it changes is not in {rel} (the mutant is stale)')
        (d / rel).write_text(text.replace(old, new, 1))
    exe = d / 'core_wrec_host'
    inc = [f'-I{d / "core/vec"}', f'-I{d / "core/entry"}'] + INC + ['-Icore/vec']
    done = subprocess.run([*CFLAGS, *inc, str(d / 'tests/core_wrec_host.c'), '-o', str(exe)], cwd=ROOT, capture_output=True, text=True)
    if done.returncode:
        return 'compile', done.stderr
    run = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=60)
    return ('ok' if run.returncode == 0 and ' 0 failures' in run.stdout else 'fail'), run.stdout + run.stderr


class Wrec(unittest.TestCase):
    def test_wrec(self):
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            status, text = build_and_run(tmp, 'real')
            print(text, end='')
            self.assertEqual(status, 'ok', text)
            survived = []
            for m in MUTANTS:
                status, text = build_and_run(tmp, re.sub(r'\W+', '-', m[3]), m)
                print(f'mutant "{m[3]}": {"KILLED" if status != "ok" else "SURVIVED"} ({status})')
                if status == 'compile':
                    self.fail(f'mutant "{m[3]}" does not compile: {text[:600]}')
                if status == 'ok':
                    survived.append(m[3])
            self.assertEqual(survived, [], 'surviving mutants')


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
