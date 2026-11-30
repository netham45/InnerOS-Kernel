#!/usr/bin/env python3
"""Compile the production FreeBSD priority thunk against a small ULE host harness."""
from pathlib import Path
import subprocess
import tempfile

from _src import read_source

ROOT = Path(__file__).resolve().parents[1]
SRC = read_source(ROOT, 'kmod/lkl_loader/lkl_tables.c')
BEGIN = SRC.index('static unsigned\nnative_guest_user_prio(')
END = SRC.index('/*\n * Test-only native observer', BEGIN)
THUNK = SRC[BEGIN:END]

PRELUDE = r'''
#include <stdio.h>
#include <stdlib.h>
#define PRI_TIMESHARE 3
#define PRI_MIN_TIMESHARE 56
#define PRI_MAX_TIMESHARE 223
#define TDF_BORROWING 1u
#define nitems(a) (sizeof(a) / sizeof((a)[0]))
typedef unsigned char u_char;
typedef unsigned lwpid_t;
typedef int pid_t;
struct lkl_host_priority { unsigned requested, applied, native_base_user_pri; };
struct proc { int pid; };
struct thread {
    struct proc *td_proc;
    unsigned td_tid, td_pri_class, td_flags, td_priority, td_user_pri;
    unsigned td_base_user_pri, td_lend_user_pri;
};
static struct thread *live;
static unsigned proc_depth, lock_depth, sched_calls, lend_calls, user_calls;
static struct lkl_host_priority *race;
static unsigned race_value;
static struct thread *tdfind(unsigned tid, int pid)
{
    if (live == NULL || live->td_tid != tid || live->td_proc->pid != pid)
        return NULL;
    if (proc_depth++) abort();
    return live;
}
static void proc_unlock(struct proc *p) { (void)p; if (--proc_depth) abort(); }
#define PROC_UNLOCK(p) proc_unlock(p)
static void thread_lock(struct thread *td)
{
    (void)td;
    if (!proc_depth || lock_depth++) abort();
    if (race) {
        __atomic_store_n(&race->requested, race_value, __ATOMIC_RELEASE);
        race = NULL;
    }
}
static void thread_unlock(struct thread *td) { (void)td; if (--lock_depth || !proc_depth) abort(); }
static void sched_prio(struct thread *td, u_char pri)
{
    if (!lock_depth) abort();
    sched_calls++;
    td->td_priority = pri;
}
static void sched_user_prio(struct thread *td, u_char pri)
{
    if (!lock_depth) abort();
    user_calls++;
    td->td_base_user_pri = pri;
    if (td->td_lend_user_pri > pri) td->td_user_pri = pri;
}
static void sched_lend_user_prio(struct thread *td, u_char pri)
{
    if (!lock_depth) abort();
    lend_calls++;
    td->td_lend_user_pri = pri;
    td->td_user_pri = pri < td->td_base_user_pri ? pri : td->td_base_user_pri;
    if (td->td_priority > td->td_user_pri) sched_prio(td, td->td_user_pri);
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
'''

MAIN = r'''
int main(void)
{
    struct proc process = { .pid = 41 };
    struct thread td = { .td_proc = &process, .td_tid = 42,
        .td_pri_class = PRI_TIMESHARE, .td_priority = 120,
        .td_user_pri = 120, .td_base_user_pri = 120, .td_lend_user_pri = 223 };
    struct lkl_host_priority p = { .requested = 220 };
    unsigned calls;

    live = &td;

    CHECK(native_guest_user_prio(1) == 56 && native_guest_user_prio(101) == 56);
    CHECK(native_guest_user_prio(200) == 56 && native_guest_user_prio(219) == 94);
    CHECK(native_guest_user_prio(221) == 154 && native_guest_user_prio(239) == 192);
    CHECK(native_guest_user_prio(240) == 223);
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 220);
    CHECK(td.td_priority == 120 && p.applied == 220);
    calls = lend_calls;
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 220 && lend_calls == calls);

    p.requested = 2; /* Linux FIFO1 / PI: native ULE TIMESHARe, not realtime */
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 2);
    CHECK(td.td_pri_class == PRI_TIMESHARE && td.td_priority == 56);
    CHECK(td.td_lend_user_pri == 56 && p.applied == 2);
    p.requested = 220;
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 220);
    CHECK(td.td_priority == 120 && td.td_lend_user_pri == 223);
    p.requested = 239; /* positive nice is best effort until next ULE tick */
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 239);
    CHECK(td.td_priority == 192 && user_calls == 1 && p.native_base_user_pri == 120);
    p.requested = 240;
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 240 && td.td_pri_class == 3);
    CHECK(td.td_priority == 223 && p.native_base_user_pri == 120);
    p.requested = 220; /* leaving positive nice / idle restores the native base */
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 220);
    CHECK(td.td_priority == 120 && td.td_base_user_pri == 120 &&
        p.native_base_user_pri == 0);

    /* A newer PI boost lands after the caller snapshot but before td_lock. */
    p.requested = 239;
    race = &p;
    race_value = 101;
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 101);
    CHECK(td.td_priority == 56 && p.applied == 101 && race == NULL);

    /* A native turnstile's inherited priority must not be deboosted. */
    td.td_flags = TDF_BORROWING;
    td.td_priority = 40;
    p.requested = 220;
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 220);
    CHECK(td.td_priority == 40 && td.td_lend_user_pri == 223);
    /* Native SIGKILL can bypass vec EXIT, leaving a stale endpoint. */
    p.requested = 2;
    live = NULL;
    CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 0 && p.applied == 220);
    live = &td;
    CHECK(native_guest_priority_apply(&td, 43, 41, &p) == 0);
    CHECK(native_guest_priority_apply(&td, 42, 43, &p) == 0);
    {
        struct thread recycled = td;
        live = &recycled;
        CHECK(native_guest_priority_apply(&td, 42, 41, &p) == 0);
    }
    CHECK(proc_depth == 0 && lock_depth == 0 && sched_calls != 0);
    puts("ok FreeBSD ULE priority thunk: changed-only, RT/PI, nice, idle, race, borrowed, native exit/reuse");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / 'priority.c'
    exe = Path(tmp) / 'priority'
    source.write_text(PRELUDE + THUNK + MAIN)
    build = subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                            str(source), '-o', str(exe)], capture_output=True, text=True)
    if build.returncode:
        raise SystemExit(build.stderr)
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    if run.returncode:
        raise SystemExit(run.stderr)
    print(run.stdout.strip())
