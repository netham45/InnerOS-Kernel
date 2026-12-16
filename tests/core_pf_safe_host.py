#!/usr/bin/env python3
"""Host-only source assertions and executable BOOT/frontend PF allow-list tests."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REC = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()
SEM = (ROOT / 'core/host/host_sem.c').read_text()
BOOT = (ROOT / 'core/entry/boot.c').read_text()
RECIPE = (ROOT / 'ps5/app/ps5wl_boot_core.c').read_text()
LOG = (ROOT / 'core/host/host_log_layout.h').read_text()


def constant(source, name):
    return int(re.search(r'^#define ' + name + r' (\d+)u?\b', source, re.M).group(1))


def function(source, name):
    start = re.search(r'(?m)^static int ' + name + r'\(', source).start()
    opening = source.index('{', start)
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if not depth:
                return source[start:pos + 1]
    raise AssertionError(f'unterminated {name}')

def public_int_function(source, name):
    start = re.search(r'(?m)^int\n' + name + r'\(', source).start()
    opening = source.index('{', start)
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if not depth:
                return source[start:pos + 1]
    raise AssertionError(f'unterminated {name}')



records = constant(REC, 'PF_RECORDS')
banks = constant(REC, 'PF_BANKS')
tasks = constant(REC, 'PF_TASKS')
paths = constant(REC, 'PF_PATHS')
lines = constant(ROOT.joinpath('core/include/lkl_pf.h').read_text(), 'PF_MAX_LINES')
log_entries = constant(LOG, 'LKL_PF_LOG_ENTRIES')
assert banks * records * 48 <= 2 * 1024 * 1024  # old: 2 * 131072 * 48 = 12,582,912
assert records >= 8192  # a 125 ms window carries 8-15k records under load
assert log_entries * 128 <= 256 * 1024  # old PF log: 2 MiB
assert 'pf_stream(bank, 0)' in REC and 'pf_stream(bank, 1)' in REC
assert 'pf_claim_ring(&bank->records' in REC
assert 'lkl_pf_target_td(H_LOAD(&h->td))' not in SEM
assert 'H_LOAD(&h->pf_target)' in SEM and 'lkl_pf_current_target()' in SEM
assert 'priority != 767u' in ROOT.joinpath('core/target/ps5/ps5_pri.c').read_text()
assert 'sizeof(pf) + sizeof(dump) + sizeof(cpu_snapshot)' in REC
# Conservative static storage bound includes snapshots, path tables, resolver,
# native thread clocks, sampler PC metadata, and the dedicated PF transport.
closed = tasks + 1 + lines
static_bound = (banks * (records * 48 + lines * 48 + records + 0x70a * 4 +
                         paths * (4096 + 16) + 3 * tasks * 16 + 1024) +
                closed * 48 + 2 * tasks * 168 +
                2 * (records + closed) * 12 +
                3 * (records + closed) * 4 + lines * 4 +
                8192 * 48 + lines * 24 + log_entries * 128 + 128 * 1024)
assert static_bound < 8 * 1024 * 1024, static_bound

fixture = '''
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define LKL_EINVAL EINVAL
#define PF_CORE_REC 1u
#define PF_CORE_PROF 2u
#define PF_CORE_COORD 4u
#define PF_CORE_HOSTWAIT 8u
#define PF_CORE_GASP 16u
''' + function(BOOT, 'pf_parse_cmdline') + '\n' + function(RECIPE, 'core_pf_arg') + '\n' + function(RECIPE, 'core_pf_targets_arg') + r'''
#define PF_COUNT_MASK ((UINT64_C(1) << 31) - 1)
#define PF_EPOCH(w) (((uint64_t)(w) + 1) << 32)
#define LKL_PF_CORE_REC 1u
#define LKL_PF_CORE_PROF 2u
static unsigned enabled;
struct pf_bank { struct { uint64_t tickets; } records; };
static struct pf_bank bank;
static int pf_sample_window(uint64_t t, uint64_t *w) { *w = t; return !!t; }
static struct pf_bank *pf_bank_for(uint64_t w) { (void)w; return &bank; }
static int lkl_pf_core_enabled(unsigned bit) { return !!(enabled & bit); }
''' + public_int_function(REC, 'lkl_pf_on') + r'''
int main(void)
{
    unsigned mask;
    char buf[64];
    assert(!pf_parse_cmdline("quiet foo=1", &mask) && mask == 31);
    assert(!pf_parse_cmdline("pf=", &mask) && mask == 0);
    assert(!pf_parse_cmdline("quiet pf=core_rec,core_coord x=1", &mask) && mask == 5);
    assert(!pf_parse_cmdline("pf=core_prof,core_prof", &mask) && mask == 2);
    assert(!pf_parse_cmdline("pf=core_rec,core_coord,core_hostwait", &mask) && mask == 13);
    assert(!pf_parse_cmdline("pf=core_hostwait", &mask) && mask == 8);
    assert(pf_parse_cmdline("pf=core_hostwai", &mask) == EINVAL);
    assert(pf_parse_cmdline("pf=core_hostwaits", &mask) == EINVAL);
    assert(pf_parse_cmdline("pf=core_rec,", &mask) == EINVAL);
    assert(pf_parse_cmdline("pf=core_unknown", &mask) == EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), NULL) == 0);
    assert(core_pf_arg(buf, sizeof(buf), "core_recc") == -EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), "core_rec,,gpud") == -EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), "gpud,") == -EINVAL);
    assert(core_pf_arg(buf, sizeof(buf), "") == 4 && !strcmp(buf, " pf="));
    assert(core_pf_arg(buf, sizeof(buf), "radv,core_coord,gpud,core_rec,venus") == 23);
    assert(!strcmp(buf, " pf=core_rec,core_coord"));
    assert(!pf_parse_cmdline(buf, &mask) && mask == 5);
    assert(core_pf_arg(buf, sizeof(buf), "core_hostwait,core_rec,gpud") == 26);
    assert(!strcmp(buf, " pf=core_rec,core_hostwait"));
    assert(!pf_parse_cmdline(buf, &mask) && mask == 9);
    assert(core_pf_arg(buf, sizeof(buf), "gasp,hcpu,core_coord") == 19 && !strcmp(buf, " pf=core_coord,gasp"));   /* gasp is both a frontend toggle and the core's hb/vitals/crash thread: forwarded */
    assert(core_pf_arg(buf, sizeof(buf), "gasp,comp,gpud,radv,venus,hcpu") == 8 && !strcmp(buf, " pf=gasp"));   /* gasp alone: no window layer on any side */
    assert(!pf_parse_cmdline(buf, &mask) && mask == 16);
    assert(!pf_parse_cmdline("pf=core_coord,gasp", &mask) && mask == 20);
    assert(pf_parse_cmdline("pf=gasps", &mask) == EINVAL && pf_parse_cmdline("pf=gas", &mask) == EINVAL && pf_parse_cmdline("pf=gasp,", &mask) == EINVAL);
    assert(core_pf_targets_arg(buf, sizeof(buf), NULL) == 0);
    assert(core_pf_targets_arg(buf, sizeof(buf), "Borderlands4.exe,wineserver") == 39);
    assert(!strcmp(buf, " pf_targets=Borderlands4.exe,wineserver"));
    assert(core_pf_targets_arg(buf, sizeof(buf), "a b") == -EINVAL);
    assert(core_pf_targets_arg(buf, 8, "Borderlands4.exe") == -E2BIG);
    /* pf_targets= is not the core pf= option */
    assert(!pf_parse_cmdline("pf_targets=Borderlands4.exe", &mask) && mask == 31);
    bank.records.tickets = PF_EPOCH(7);
    enabled = LKL_PF_CORE_REC;
    assert(lkl_pf_on(7));
    enabled = LKL_PF_CORE_PROF;
    assert(lkl_pf_on(7));
    enabled = 0;
    assert(!lkl_pf_on(7));
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='core-pf-safe-') as directory:
    source = Path(directory) / 'pf.c'
    binary = Path(directory) / 'pf'
    source.write_text(fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

# Compile the real host owner-lookup path against a poison-after-exit native
# model. A stale td is deliberately non-dereferenceable; only tdfind can
# return a live, PROC_LOCK-protected thread. Reuse the pointer with new tids
# to exercise both disappearance and ABA churn.
HOST_TLS = ROOT.joinpath('core/host/host_tls.c').read_text()
HOST_THREAD = ROOT.joinpath('core/host/host_thread.c').read_text()


def routine(source, name):
    start = re.search(r'(?m)^(?:static )?(?:u32|int|void \*|void)\n' + name + r'\(', source).start()
    opening = source.index('{', start)
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if depth == 0:
                return source[start:pos + 1]
    raise AssertionError(f'unterminated {name}')


poison_fixture = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef uint32_t u32;
#define H_LOAD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define HK(n) (host_ki->n)
struct mock_proc { char pad[16]; uintptr_t lock; };
struct mock_td { u32 tid, state; struct mock_proc *proc; };
struct host_rec { struct host_rec *next; void *td; u32 tid; };
struct kabi {
    size_t thread_td_proc, thread_td_tid, thread_td_state;
    size_t proc_p_mtx, mtx_mtx_lock;
};
struct kimports {
    void *(*tdfind)(int, int);
    void (*mtx_unlock_flags_)(void *, int, const char *, int);
};
static struct kabi offsets = {
    offsetof(struct mock_td, proc), offsetof(struct mock_td, tid),
    offsetof(struct mock_td, state), offsetof(struct mock_proc, lock), 0
};
static struct kimports imports;
static struct kabi *host_kabi = &offsets;
static struct kimports *host_ki = &imports;
static struct host_rec rec;
static struct mock_proc process;
static struct mock_td native;
static int locked, unlocks, poisoned;
static struct host_rec *rec_tab[1];
static unsigned rec_hash(void *td) { (void)td; return 0; }
static void *mock_find(int tid, int pid) {
    assert(pid == -1 && !locked);
    if (poisoned || (u32)tid != native.tid)
        return NULL;
    locked = 1;
    return &native;
}
static void mock_unlock(void *word, int flags, const char *file, int line) {
    (void)flags; (void)file; (void)line;
    assert(word == &process.lock && locked);
    locked = 0;
    unlocks++;
}
''' + routine(HOST_TLS, 'host_rec_tid_for_td') + '\n' + \
    'void lkl_host_thread_unpin(void *proc);\n' + \
    routine(HOST_THREAD, 'lkl_host_thread_pin') + '\n' + \
    routine(HOST_THREAD, 'lkl_host_thread_unpin') + '\n' + \
    routine(HOST_THREAD, 'lkl_host_thread_runstate') + r'''
int main(void) {
    imports.tdfind = mock_find;
    imports.mtx_unlock_flags_ = mock_unlock;
    rec_tab[0] = &rec;
    native.proc = &process;
    native.state = 4;
    for (unsigned i = 1; i <= 10000; ++i) {
        /* The sampler sees a pointer from a lease before the thread exits.
         * Never dereference this poisoned address unless mock_find pins it. */
        void *old = (void *)(uintptr_t)(0x100000 + i * 16);
        rec.tid = i;
        rec.td = old;
        native.tid = i;
        poisoned = 1;
        assert(lkl_host_thread_runstate(old) == -1 && !locked);
        poisoned = 0;
        assert(lkl_host_thread_runstate(old) == -1 && !locked);
        /* The registry token alone is not sufficient: td identity mismatch. */
        rec.td = &native;
        assert(lkl_host_thread_runstate(&native) == 4 && !locked);
        rec.td = NULL;
        assert(lkl_host_thread_runstate(&native) == -1 && !locked);
    }
    assert(unlocks == 20000);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='core-pf-poison-') as directory:
    source = Path(directory) / 'poison.c'
    binary = Path(directory) / 'poison'
    source.write_text(poison_fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
# Exercise the real PF grant dispatcher against a poisoned foreign td. The
# waiter publishes its own target bit before the releaser touches the queue.
sem_fixture = r'''
#include <assert.h>
#include <stdint.h>
typedef uint32_t u32;
#include <stddef.h>
typedef uint64_t u64;
typedef uint64_t lkl_u64;
#define LKL_PF 1
#define PF_SEM_GRANT 42
#define SEM_COUNT_MASK 0xffffffffull
#define SEM_WAITER (1ull << 32)
#define LKL_TARGET_PROF_SEMUP 0
#define LKL_PROF_UP_WAKE0 0
#define H_LOAD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define H_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define LKL_FT_END(name, t) ((void)(t))
#define lkl_prof(event, sem, state) ((void)0)
struct host_rec {
    struct host_rec *wnext, *wprev;
    void *td;
    u32 tid, granted, pf_target;
    u64 wd_grant_tsc, wd_wake_tsc;
    void *wd_wake_td;
    u32 wd_wake_n;
};
static u64 host_tsc(void) { return 7; }
static void *host_curthread(void) { return (void *)0; }
struct lkl_sem {
    u64 state;
    struct host_rec *qhead, *qtail;
    int pf_token;
};
static unsigned records, wakes;
static int h_cas64(u64 *ptr, u64 *expected, u64 next) {
    return __atomic_compare_exchange_n(ptr, expected, next, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static u64 lkl_pf_now_ns(void) { return 123; }
static u32 lkl_pf_btid(void) { return 9; }
static lkl_u64 lkl_ft_tsc(void) { return 0; }
static void lkl_pf_rec(u32 kind, u32 tid, u64 t0, u64 t1,
                       uintptr_t sem, u32 btid, u32 extra) {
    (void)sem; (void)extra;
    assert(kind == PF_SEM_GRANT && tid && t0 == 123 && t1 == 123 && btid == 9);
    records++;
}
static void host_wb_wakeup_chan(void *chan) {
    (void)chan;
    wakes++;
}
''' + routine(SEM, 'sem_dequeue') + '\n' + \
    routine(SEM, 'sem_dispatch') + r'''
int main(void) {
    struct lkl_sem sem = { .pf_token = 1 };
    struct host_rec waiter = { 0 };
    for (unsigned i = 1; i <= 10000; ++i) {
        waiter.td = (void *)(uintptr_t)(0x100000 + i * 16);
        waiter.tid = i;
        waiter.pf_target = i & 1;
        waiter.granted = 0;
        sem.state = SEM_WAITER + 1;
        sem.qhead = sem.qtail = &waiter;
        sem_dispatch(&sem);
        assert(waiter.granted && !sem.qhead && !sem.qtail);
        assert(sem.state == 0 && records == (i + 1) / 2 && wakes == i);
    }
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='core-pf-sem-') as directory:
    source = Path(directory) / 'sem.c'
    binary = Path(directory) / 'sem'
    source.write_text(sem_fixture)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print(f'core_pf_safe_host: passed (producer={banks * records * 48}, static_bound={static_bound}, poisoned=10000)')
