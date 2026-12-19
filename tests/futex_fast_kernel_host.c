/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CONFIG_LKL_SMP 1
#define CONFIG_SMP 1
#define CONFIG_AUDITSYSCALL 1
#ifndef NO_MMU
#define CONFIG_MMU 1
#endif
#ifndef NO_FUTEX
#define CONFIG_FUTEX 1
#endif
#define __arg_placeholder_1 0,
#define __take_second(a, b, ...) b
#define __enabled(x) ___enabled(__arg_placeholder_##x)
#define ___enabled(x) __take_second(x 1, 0)
#define IS_ENABLED(x) __enabled(x)
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x,v) __atomic_store_n(&(x), v, __ATOMIC_RELAXED)
#define atomic_read(x) READ_ONCE((x)->counter)
#define atomic64_read(x) READ_ONCE(*(x))
#define smp_mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define notrace
#define __no_profile
#define __no_kcsan
#define __no_sanitize_coverage
#define PAGE_MASK (~4095UL)
#define NSEC_PER_MSEC 1000000L
#define LKL_EXT_MAGIC 0x4c4b4c54U
#define LKL_EXT_USER_TASK_SIZE 0x00007ffffffff000UL
#define LKL_EXT_LIVE 4
#define PF_EXITING 1
#define SECCOMP_MODE_DISABLED 0
#define JOBCTL_PENDING_MASK 1
#define _TIF_SYSCALL_TRACE (1UL<<0)
#define _TIF_SECCOMP (1UL<<1)
#define _TIF_SYSCALL_TRACEPOINT (1UL<<2)
#define _TIF_SIGPENDING (1UL<<3)
#define _TIF_NOTIFY_SIGNAL (1UL<<4)
#define _TIF_NOTIFY_RESUME (1UL<<5)
#define _TIF_NEED_RESCHED (1UL<<6)
#define _TIF_RESTORE_SIGMASK (1UL<<7)
#define LKL_FAST_FUTEX_OK 0
#define LKL_FAST_FUTEX_POLICY 1
#define LKL_FAST_FUTEX_ACCT 4
#define LKL_FAST_FUTEX_NONEMPTY 5
#define LKL_FAST_FUTEX_ARGS 6
#define LKL_FAST_FUTEX_BUSY 7
#define SCHED_DEADLINE 6
#define SCHED_NORMAL 0
#define SCHED_FIFO 1
static bool slot_free;
static unsigned slot_probes;
static void (*on_slot)(void);
static bool lkl_cpu_slot_free_quiet(void)
{
    slot_probes++;
    if (on_slot)
        on_slot();
    return slot_free;
}

typedef uint32_t u32;
typedef uint64_t u64;
enum { CPUCLOCK_PROF, CPUCLOCK_VIRT, CPUCLOCK_SCHED };
struct mm_struct { int unused; };
struct posix_cputimers {
    struct { u64 nextevt; } bases[3];
    bool timers_active;
};
struct signal_struct { struct posix_cputimers posix_cputimers; };
struct task_struct {
    int policy;
    struct mm_struct *mm;
    struct signal_struct *signal;
    struct posix_cputimers posix_cputimers;
    struct { unsigned long flags; } ti;
    int exit_state, flags, ptrace, jobctl;
    struct { int mode; } seccomp;
    void *task_works, *audit_context;
    struct { bool ia32_process; int lifecycle_pending; long pending_user_ns, pending_kernel_ns; } thread;
};
#define task_thread_info(t) (&(t)->ti)
struct lkl_external_task {
    unsigned magic;
    struct task_struct *task;
    unsigned long owner;
    int state, signal_stopped, wait_cancel_pending;
    u64 user_ns_pending;
};
struct lkl_task_binding { struct lkl_external_task *external; bool mapping_transaction; };
static struct lkl_task_binding *tls;
static unsigned long self = 10;
static struct lkl_task_binding *current_binding(void) { return tls; }
static unsigned long thread_self(void) { return self; }
static const struct { unsigned long (*thread_self)(void); } ops = { thread_self }, *lkl_ops = &ops;

union futex_key {
    struct { union { struct mm_struct *mm; u64 __tmp; }; unsigned long address; unsigned offset; } private;
    struct { u64 ptr; unsigned long word; unsigned offset; } both;
};
#define FUTEX_KEY_INIT (union futex_key) { .both = { .ptr = 0 } }
struct futex_hash_bucket { struct { int counter; } waiters; };
static struct futex_hash_bucket futex_queues[16];
static unsigned long futex_hashsize = 16;
static union futex_key probed;
static unsigned probes;
static void (*on_probe)(void);
static u32 jhash2(const u32 *data, u32 size, u32 offset)
{
    const union futex_key *key = (const union futex_key *)data;
    uintptr_t mm = (uintptr_t)key->private.mm;

    assert(size == offsetof(union futex_key, both.offset) / 4);
    probed = *key;
    probes++;
    if (on_probe)
        on_probe();
    return (mm >> 2) ^ (key->private.address >> 12) ^ (offset >> 2);
}

#include "futex_fast_extract.h"

#ifdef LKL_FUTEX_FAST_SUPPORTED
static struct mm_struct mm[3];
static struct signal_struct sig;
static struct task_struct t[2];
static struct lkl_external_task h[2];
static struct lkl_task_binding b[2];
static const unsigned long va = 0x1024;

static void expect(struct lkl_external_task *handle, unsigned long addr, int rc, unsigned n)
{
    u64 value = 0x1234;
    unsigned before = probes;
    assert(lkl_external_task_fast_futex_wake(handle, addr, &value) == rc);
    assert(value == (rc ? 0x1234 : 0));
    assert(probes - before == n);
}

/* the wait gate: the same admission, never a bucket probe */
static void expect_wait(struct lkl_external_task *handle, unsigned long addr, int rc)
{
    unsigned before = probes;
    assert(lkl_external_task_fast_futex_wait(handle, addr) == rc);
    assert(probes == before);
}

/* the yield gate: the same native admission, no address, plus the deadline policy and the free-quiet-slot probe (`slots` calls of it) */
static void expect_yield(struct lkl_external_task *handle, int rc, unsigned slots)
{
    unsigned before = slot_probes, p = probes;
    assert(lkl_external_task_fast_yield(handle) == rc);
    assert(slot_probes - before == slots);
    assert(probes == p);                                        /* never a futex bucket */
}
static void slot_pending(void) { h[0].user_ns_pending = 1; }
static void slot_ptrace(void) { t[0].ptrace = 1; }

static void set_ptrace(void) { t[0].ptrace = 1; }
static void set_pending(void) { h[0].user_ns_pending = 1; }
static void arm_group_timer(void) { sig.posix_cputimers.timers_active = true; }

static void exercise(void)
{
    union futex_key key;
    struct futex_hash_bucket *shared, *other;

    for (unsigned i = 0; i < 3; ++i) {
        sig.posix_cputimers.bases[i].nextevt = UINT64_MAX;
        for (unsigned j = 0; j < 2; ++j)
            t[j].posix_cputimers.bases[i].nextevt = UINT64_MAX;
    }
    for (unsigned i = 0; i < 2; ++i) {
        t[i].mm = &mm[0];
        t[i].signal = &sig;
        h[i] = (struct lkl_external_task){ .magic=LKL_EXT_MAGIC, .task=&t[i], .owner=self, .state=LKL_EXT_LIVE };
        b[i].external = &h[i];
    }
    tls = &b[0];
    expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0);  /* flag defaults off */
    lkl_external_futex_fast_enable(1);
    expect((void *)1, va, LKL_FAST_FUTEX_POLICY, 0);
    b[0].mapping_transaction = true;
    expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0);
    b[0].mapping_transaction = false;
    tls = NULL;
    expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0);
    tls = &b[0];

    expect(&h[0], va, LKL_FAST_FUTEX_OK, 1);  /* no mapping required */
    assert(probed.private.mm == &mm[0] && probed.private.address == 0x1000 && probed.both.offset == 0x24);
    futex_private_key(&key, &mm[0], va);
    shared = futex_hash(&key);
    shared->waiters.counter = 1;
    expect(&h[0], va, LKL_FAST_FUTEX_NONEMPTY, 1);
    tls = &b[1];
    expect(&h[1], va, LKL_FAST_FUTEX_NONEMPTY, 1);  /* CLONE_VM/vfork */
    t[1].mm = &mm[1];
    futex_private_key(&key, &mm[1], va);
    other = futex_hash(&key);
    assert(other != shared);
    expect(&h[1], va, LKL_FAST_FUTEX_OK, 1);  /* fork */
    t[1].mm = &mm[2];
    expect(&h[1], va, LKL_FAST_FUTEX_OK, 1);  /* vfork child exec */
    assert(probed.private.mm == &mm[2]);
    t[1].mm = NULL;
    expect(&h[1], va, LKL_FAST_FUTEX_POLICY, 0);  /* exit */
    shared->waiters.counter = 0;

    tls = &b[0];
    ++self;
    expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0);  /* no takeover while owned */
    h[0].owner = self;
    expect(&h[0], va, LKL_FAST_FUTEX_OK, 1);  /* adopted owner */
    h[0].state = 0;
    expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0);
    h[0] = (struct lkl_external_task){ .magic=LKL_EXT_MAGIC, .task=&t[1], .owner=self, .state=LKL_EXT_LIVE };
    t[1].mm = &mm[0];  /* handle and mm storage reused, no cached key */
    expect(&h[0], va, LKL_FAST_FUTEX_OK, 1);
    assert(probed.private.mm == &mm[0]);
    h[0].task = &t[0];

    expect(&h[0], va + 1, LKL_FAST_FUTEX_ARGS, 0);
    expect(&h[0], LKL_EXT_USER_TASK_SIZE, LKL_FAST_FUTEX_ARGS, 0);
    expect(&h[0], LKL_EXT_USER_TASK_SIZE - 4, LKL_FAST_FUTEX_OK, 1);
    expect(&h[0], ~3UL, LKL_FAST_FUTEX_ARGS, 0);
    expect(&h[0], 0xffffe000, LKL_FAST_FUTEX_OK, 1);  /* ELF64 even via int80 */
    t[0].thread.ia32_process = true;
    expect(&h[0], 0xffffe000, LKL_FAST_FUTEX_ARGS, 0);
    expect(&h[0], 0xffffdffc, LKL_FAST_FUTEX_OK, 1);

    for (unsigned long f = 1; f <= _TIF_RESTORE_SIGMASK; f <<= 1) {
        t[0].ti.flags = f;
        expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0);
    }
    t[0].ti.flags = 0;
#define VETO(field, value) do { (field) = (value); expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 0); (field) = 0; } while (0)
    VETO(t[0].flags, PF_EXITING);
    VETO(t[0].exit_state, 1);
    VETO(t[0].seccomp.mode, 2);
    VETO(t[0].ptrace, 1);
    VETO(t[0].jobctl, JOBCTL_PENDING_MASK);
    VETO(t[0].task_works, &t[0]);
    VETO(t[0].audit_context, &t[0]);
    VETO(t[0].thread.lifecycle_pending, 1);
    VETO(h[0].signal_stopped, 1);
    VETO(h[0].wait_cancel_pending, 1);
#undef VETO
    on_probe = set_ptrace;
    expect(&h[0], va, LKL_FAST_FUTEX_POLICY, 1);
    t[0].ptrace = 0;
    on_probe = set_pending;
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 1);
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 0);
    h[0].user_ns_pending = 0;
    on_probe = arm_group_timer;
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 1);
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 0);
    on_probe = NULL;
    sig.posix_cputimers.timers_active = false;
    sig.posix_cputimers.bases[CPUCLOCK_PROF].nextevt = 100;
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 0);
    sig.posix_cputimers.bases[CPUCLOCK_PROF].nextevt = UINT64_MAX;
    t[0].posix_cputimers.bases[CPUCLOCK_SCHED].nextevt = 100;
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 0);
    t[0].posix_cputimers.bases[CPUCLOCK_SCHED].nextevt = UINT64_MAX;
    t[0].thread.pending_user_ns = NSEC_PER_MSEC / 2;
    t[0].thread.pending_kernel_ns = NSEC_PER_MSEC / 2 - 1;
    expect(&h[0], va, LKL_FAST_FUTEX_OK, 1);
    ++t[0].thread.pending_kernel_ns;
    expect(&h[0], va, LKL_FAST_FUTEX_ACCT, 0);

    /* ---- the wait gate (PS5_FUTEX_WAKE_FAST.md: the core reads the word and answers -EAGAIN) ---- */
    t[0].thread.pending_user_ns = 0;
    t[0].thread.pending_kernel_ns = 0;
    t[0].thread.ia32_process = false;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_OK);
    futex_private_key(&key, &mm[0], va);
    shared = futex_hash(&key);
    shared->waiters.counter = 1;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_OK);                 /* a waiter in the bucket does not matter to a wait ... */
    expect(&h[0], va, LKL_FAST_FUTEX_NONEMPTY, 1);             /* ... and still refuses the wake */
    shared->waiters.counter = 0;
    expect_wait(&h[0], va + 1, LKL_FAST_FUTEX_ARGS);           /* unaligned, outside the limit */
    expect_wait(&h[0], LKL_EXT_USER_TASK_SIZE, LKL_FAST_FUTEX_ARGS);
    expect_wait(&h[0], LKL_EXT_USER_TASK_SIZE - 4, LKL_FAST_FUTEX_OK);
    expect_wait(&h[0], ~3UL, LKL_FAST_FUTEX_ARGS);
    expect_wait((void *)1, va, LKL_FAST_FUTEX_POLICY);         /* not a handle */
    tls = NULL;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);             /* not the bound owner */
    tls = &b[0];
    b[0].mapping_transaction = true;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);
    b[0].mapping_transaction = false;
    t[0].ptrace = 1;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);             /* Linux policy */
    t[0].ptrace = 0;
    t[0].seccomp.mode = 2;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);
    t[0].seccomp.mode = 0;
    t[0].ti.flags = _TIF_RESTORE_SIGMASK;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);
    t[0].ti.flags = 0;
    t[0].mm = NULL;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);             /* exit */
    t[0].mm = &mm[0];
    h[0].user_ns_pending = 1;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_ACCT);               /* uncharged native time */
    h[0].user_ns_pending = 0;
    on_probe = NULL;
    t[0].thread.pending_user_ns = NSEC_PER_MSEC;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_ACCT);
    t[0].thread.pending_user_ns = 0;
    sig.posix_cputimers.timers_active = true;
    expect_wait(&h[0], va, LKL_FAST_FUTEX_ACCT);
    sig.posix_cputimers.timers_active = false;
    lkl_external_futex_fast_enable(0);
    expect_wait(&h[0], va, LKL_FAST_FUTEX_POLICY);             /* knob off */
    lkl_external_futex_fast_enable(1);
    expect_wait(&h[0], va, LKL_FAST_FUTEX_OK);

    /* ---- the yield gate (PS5_FUTEX_WAKE_FAST.md: nothing else runnable = 0 without the lease) ---- */
    slot_free = false;
    expect_yield(&h[0], LKL_FAST_FUTEX_BUSY, 1);               /* no free quiet CPU slot: the ordinary entry yields to what is runnable */
    slot_free = true;
    expect_yield(&h[0], LKL_FAST_FUTEX_OK, 1);
    t[0].policy = SCHED_FIFO;
    expect_yield(&h[0], LKL_FAST_FUTEX_OK, 1);
    t[0].policy = SCHED_DEADLINE;
    expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 0);             /* yield_task_dl sleeps even when alone */
    t[0].policy = SCHED_NORMAL;
    t[0].thread.ia32_process = true;
    expect_yield(&h[0], LKL_FAST_FUTEX_OK, 1);                 /* no address: any personality */
    t[0].thread.ia32_process = false;
    expect_yield((void *)1, LKL_FAST_FUTEX_POLICY, 0);         /* not a handle */
    tls = NULL;
    expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 0);             /* not the bound owner */
    tls = &b[0];
    b[0].mapping_transaction = true;
    expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 0);
    b[0].mapping_transaction = false;
    for (unsigned long f = 1; f <= _TIF_RESTORE_SIGMASK; f <<= 1) {
        t[0].ti.flags = f;
        expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 0);
    }
    t[0].ti.flags = 0;
#define YVETO(field, value) do { (field) = (value); expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 0); (field) = 0; } while (0)
    YVETO(t[0].flags, PF_EXITING);
    YVETO(t[0].exit_state, 1);
    YVETO(t[0].seccomp.mode, 2);
    YVETO(t[0].ptrace, 1);
    YVETO(t[0].jobctl, JOBCTL_PENDING_MASK);
    YVETO(t[0].task_works, &t[0]);
    YVETO(t[0].audit_context, &t[0]);
    YVETO(t[0].thread.lifecycle_pending, 1);
    YVETO(h[0].signal_stopped, 1);
    YVETO(h[0].wait_cancel_pending, 1);
#undef YVETO
    h[0].user_ns_pending = 1;
    expect_yield(&h[0], LKL_FAST_FUTEX_ACCT, 0);               /* uncharged native time: the slot is not even asked */
    h[0].user_ns_pending = 0;
    t[0].thread.pending_user_ns = NSEC_PER_MSEC;
    expect_yield(&h[0], LKL_FAST_FUTEX_ACCT, 0);
    t[0].thread.pending_user_ns = 0;
    sig.posix_cputimers.timers_active = true;
    expect_yield(&h[0], LKL_FAST_FUTEX_ACCT, 0);
    sig.posix_cputimers.timers_active = false;
    /* a kick or native time that appears while the slot is probed wins over the answer */
    on_slot = slot_pending;
    expect_yield(&h[0], LKL_FAST_FUTEX_ACCT, 1);
    h[0].user_ns_pending = 0;
    on_slot = slot_ptrace;
    expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 1);
    t[0].ptrace = 0;
    on_slot = NULL;
    lkl_external_futex_fast_enable(0);
    expect_yield(&h[0], LKL_FAST_FUTEX_POLICY, 0);             /* knob off */
    lkl_external_futex_fast_enable(1);
    expect_yield(&h[0], LKL_FAST_FUTEX_OK, 1);
}
#endif

int main(void)
{
#if defined(NO_MMU) || defined(NO_FUTEX) || defined(CONFIG_FAIL_FUTEX) || defined(CONFIG_KCSAN)
    u64 value = 0x1234;
    assert(!lkl_external_futex_fast_supported());
    lkl_external_futex_fast_enable(1);
    assert(lkl_external_task_fast_futex_wake((void *)1, 0, &value) == LKL_FAST_FUTEX_POLICY);
    assert(lkl_external_task_fast_futex_wait((void *)1, 0) == LKL_FAST_FUTEX_POLICY);
    assert(lkl_external_task_fast_yield((void *)1) == LKL_FAST_FUTEX_POLICY);
    assert(value == 0x1234 && probes == 0);
#else
    assert(lkl_external_futex_fast_supported());
    exercise();
#endif
    puts("futex kernel leaf gates: PASS");
    return 0;
}
