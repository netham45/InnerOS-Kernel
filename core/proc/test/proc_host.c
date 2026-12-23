/*
 * proc_host.c - host test of core/proc: endpoint creation (fork1 only from the lkl kproc's spawn thread),
 * lkl_endpoint_start order, PID 1 / launcher / SPAWN (incl. ENOENT with no FreeBSD process), WAIT, EXIT and the
 * reaper, failure paths, xstate ops, leak checks.
 *
 * The FreeBSD side is a small process simulator (real threads: the spawn kthread, the reaper and one thread
 * per endpoint process that runs lkl_endpoint_start and then serves "user" syscalls through lkl_fetch_syscall_args
 * + lkl_dispatch).  The Linux side is a mock of the lkl_external_task_* / lkl_ext_user_* API that enforces the
 * binding rules.  Built twice (11.4 / 14.4 mock layouts) by run.sh.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lkl_proc.h"
#include "vec_fast.h"
#include "vec_trace.h"
#include "ext_task_if.h"
#include "../vec/ext_user_if.h"
#include "lkl_host.h"
#include "../mm/lkl_mm.h"
#include "mock_bsd.h"
#include "proc_internal.h"
#include "../../entry/eptwatch.h"
#ifdef PROC_TEST_PF_EXIT_RACE
#include "lkl_pf.h"
#endif

static int g_failed, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s == %lld, want %s == %lld\n", __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
void *(*vec_test_curthread)(void);
unsigned long long vec_test_kernel_base;
extern unsigned proc_test_xsave_size;
extern unsigned long long proc_test_xcr0;

/* ---------------------------------------------------------------------------------------- FreeBSD simulator */
static _Thread_local struct thread *t_td;
static void *cur_td(void) { return t_td; }

struct mproc {
    struct proc p; struct thread t; struct trapframe tf; struct pcb pcb; struct sigacts ps; struct vmspace *vm;
    unsigned char fpsave[4096];
    struct mproc *next; pthread_t th; int has_thread;
    int zombie, reaped, exit_rv, peeked, freed;
    void (*fn)(void *, void *); void *arg;
    int pid;
    /* "user mode" command channel */
    pthread_mutex_t m; pthread_cond_t c; int cmd, cmd_nr; unsigned long long cmd_a0, cmd_res; int cmd_done;
    int in_user;
    struct mproc *lead; int is_thread, tdone; void *cred;
};
static struct mproc *g_mprocs;
static pthread_mutex_t g_k_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_k_c = PTHREAD_COND_INITIALIZER;
static int g_next_pid = 100;
static struct mproc *g_recycled_newborn;
static int g_recycle_newborn;            /* 1 = fork, 2 = clone */
static struct proc g_foreign_proc;
static _Atomic int c_lookup_misses;
static _Thread_local int t_in_notifier;
/* Sony's PASID table (docs/ps5_p3/endpoint_readiness.md 5.1; core/target/ps5/ps5_pasid.h) as the core sees it: g_pasid_limit entries (0 = no table), one bound by EVERY vmspace Sony makes (vmspace_fork: the fork1
 * child's copy, vmspace_exec: the exec'd one) and given back by the unbind that lkl_target_vmspace_pasid_drop calls or by pmap_release when the vmspace dies still bound.  A vmspace made with the table full is
 * freed WITHOUT pmap_release and the call answers ENOMEM: the page of Sony's page-table pool its pmap took is LOST (g_pool_leaked), whatever the caller does next; injected vmspace_exec ENOMEMs count too.
 * g_pasid_used counts the bound PASIDs of guest vmspaces and, via g_pasid_used += n, those held by Sony's own processes. */
static _Atomic int g_pasid_limit, g_pasid_used, g_pool_leaked, c_fork_copy_bound;   /* c_fork_copy_bound: fork copies that still held their PASID when the child was handed its start function */
static pthread_mutex_t g_pasid_m = PTHREAD_MUTEX_INITIALIZER;
#define PASID_FLAG(vm) ((vm)->vm_map[175])                      /* the mock vmspace's "still bound to a PASID" byte (vm_map is opaque to the mock) */
static int pasid_bind(struct vmspace *vm)                       /* the tail of vmspace_fork / vmspace_exec: 0, or 12 with the table full */
{
    int rc = 0;

    pthread_mutex_lock(&g_pasid_m);
    if (atomic_load(&g_pasid_limit)) {
        if (atomic_load(&g_pasid_used) >= atomic_load(&g_pasid_limit)) {
            atomic_fetch_add(&g_pool_leaked, 1);
            rc = 12;
        } else {
            atomic_fetch_add(&g_pasid_used, 1);
            PASID_FLAG(vm) = 1;
        }
    }
    pthread_mutex_unlock(&g_pasid_m);
    return rc;
}
static int pasid_release(struct vmspace *vm)                    /* unbind: 1 when a PASID was still bound */
{
    int was = 0;

    pthread_mutex_lock(&g_pasid_m);
    if (vm != NULL && PASID_FLAG(vm)) {
        PASID_FLAG(vm) = 0;
        atomic_fetch_sub(&g_pasid_used, 1);
        was = 1;
    }
    pthread_mutex_unlock(&g_pasid_m);
    return was;
}
int lkl_target_pasid_free(void) { const int lim = atomic_load(&g_pasid_limit); return lim ? lim - atomic_load(&g_pasid_used) : -1; }
unsigned lkl_target_vmspace_pasid_drop(void *vm) { return pasid_release(vm) ? 1u : 0u; }
static void (*g_vm_pause_hook)(void *cookie); static void *g_vm_pause_cookie;      /* run once at the next "lklvm" pause (a creation is waiting for a PASID) */
#ifdef PROC_RETRY_TEST_ONLY
static _Atomic int g_retry_fork1_left;
static _Atomic int g_native_limit, g_native_reap_delay_us, g_native_live_peak;
#endif


static struct proc g_kproc; static struct thread g_anchor_td, g_spawn_td_storage; static struct sigacts g_kps;
static struct sysentvec g_native_vec, g_linux_vec; static struct sysent g_native_table[600], g_linux_table[600];
static struct mtx g_td_mtx;
static pthread_mutex_t g_td_sched_m = PTHREAD_MUTEX_INITIALIZER;

static struct mproc *mp_of_td(void *td)
{
    for (struct mproc *m = g_mprocs; m; m = m->next) if (&m->t == td) return m;
    return NULL;
}
static struct mproc *mp_of_proc(void *p)
{
    for (struct mproc *m = g_mprocs; m; m = m->next) if (&m->p == p) return m;
    return NULL;
}

/* counters / logs */
static _Atomic int c_fork1, c_fork1_bad_parent, c_vmspace_exec, c_map_insert, c_sigaction, c_sched_add, c_thread_lock, c_unlock_spin,
    c_proc_locks, c_exit1, c_wait6, c_fpuget, c_fpuset, c_mm_create, c_mm_destroy, c_stack_alloc, c_stack_free, c_forget,
    c_thr_alloc, c_copy_thread, c_thread_link, c_sched_fork, c_tidhash, c_thr_exit, c_crhold, c_crfree, c_cred_set, c_sleep, c_wakeup, c_pause;
static int g_sig_seen[130]; static int g_sig_bad;
static char g_order[256]; static int g_order_n;
static void ord(char c) { pthread_mutex_lock(&g_k_m); if (g_order_n < 255) g_order[g_order_n++] = c; pthread_mutex_unlock(&g_k_m); }
static struct { uint64_t min, max; } g_vmx;
static struct { void *obj; uint64_t off, start, end; unsigned prot, max; int cow; } g_ins;
static struct lkl_proc_pid1_exit g_pid1; static int g_pid1_calls;
static int g_fail_thr_alloc;
static _Atomic int g_sleep_intr_req;
static void m_wakeup(const void *chan);
static int g_fail_fork1, g_fail_vmspace_exec, g_fail_sigaction_at, g_fail_bind;
static int g_tdstate_at_sched;

/* BSD imports */
/* Fixture memory arena.  The FreeBSD thread/proc/vmspace stand-ins and the mock Linux tasks must keep their identity (an address is never reused, the core
 * compares pointers) and may be touched by the core's reaper/orphan threads long after a scenario ended, so they are NOT freed one by one (m_thread_free /
 * m_vmspace_free only count).  Every such allocation, and every mock LKL stack, is registered here and released in arena_free_all() once the whole fixture is
 * quiescent (no kthread, no simulated user thread).  LeakSanitizer stays enabled with no suppressions: what the CORE leaks (PHOST->mem_alloc objects, stacks the
 * core never frees: the g_mem_out / c_stack_alloc==c_stack_free assertions) is still reported, the fixture's own retention no longer is. */
struct arena_node { void *p; struct arena_node *next; };
static pthread_mutex_t g_arena_m = PTHREAD_MUTEX_INITIALIZER;
static struct arena_node *g_arena;
static void *arena_add(void *p)
{
    struct arena_node *n;

    if (p == NULL) return NULL;
    n = malloc(sizeof(*n)); n->p = p;
    pthread_mutex_lock(&g_arena_m); n->next = g_arena; g_arena = n; pthread_mutex_unlock(&g_arena_m);
    return p;
}
static void *arena_calloc(size_t n) { return arena_add(calloc(1, n)); }
static void arena_free_one(void *p)                          /* an object the fixture frees itself (the mock stack free) */
{
    struct arena_node **pp, *n;

    pthread_mutex_lock(&g_arena_m);
    for (pp = &g_arena; (n = *pp) != NULL; pp = &n->next)
        if (n->p == p) { *pp = n->next; free(n); break; }
    pthread_mutex_unlock(&g_arena_m);
    free(p);
}
static void arena_free_all(void)
{
    pthread_mutex_lock(&g_arena_m);
    while (g_arena != NULL) { struct arena_node *n = g_arena; g_arena = n->next; free(n->p); free(n); }
    pthread_mutex_unlock(&g_arena_m);
}
static _Atomic int g_user_threads;                           /* simulated user threads (child_main) alive */
static void user_thread_done(void *unused) { (void)unused; atomic_fetch_sub(&g_user_threads, 1); }

static _Atomic int g_fork1_block;                            /* test: fork1 sleeps while set (a host with no free pages: vm_wait) */
static int m_fork1(void *tdv, void *frv)
{
    struct thread *td = tdv; struct fork_req *fr = frv;
    atomic_fetch_add(&c_fork1, 1);
    while (atomic_load(&g_fork1_block)) usleep(1000);
    if (td->td_proc != &g_kproc) atomic_fetch_add(&c_fork1_bad_parent, 1);
    CHECK_EQ(fr->fr_flags, (1 << 4) | (1 << 12) | (1 << 17));
    CHECK(fr->fr_procp != NULL && fr->fr_pidp == NULL && fr->fr_pages == 0 && fr->fr_flags2 == 0);
#ifdef PROC_RETRY_TEST_ONLY
    if (atomic_load(&g_retry_fork1_left) > 0 && atomic_fetch_sub(&g_retry_fork1_left, 1) > 0)
        return 12;
#endif
    if (g_fail_fork1) return g_fail_fork1;
    struct mproc *m = arena_calloc(sizeof(*m));
    struct vmspace *vm0 = arena_calloc(sizeof(struct vmspace));
    pthread_mutex_init(&m->m, NULL); pthread_cond_init(&m->c, NULL);
    pthread_mutex_lock(&g_k_m);
#ifdef PROC_RETRY_TEST_ONLY
    if (g_native_limit) {
        int live = 0;
        for (struct mproc *q = g_mprocs; q; q = q->next)
            live += !q->is_thread && !q->reaped;
        if (live >= g_native_limit) {
            pthread_mutex_unlock(&g_k_m);
            return 12;                                     /* transient native address-space exhaustion */
        }
        if (live + 1 > g_native_live_peak)
            g_native_live_peak = live + 1;
    }
#endif
    if (pasid_bind(vm0) != 0) { pthread_mutex_unlock(&g_k_m); return 12; }       /* vmspace_fork found the PASID table full */
    m->pid = g_next_pid++; m->next = g_mprocs; g_mprocs = m;
    pthread_mutex_unlock(&g_k_m);
    m->p.p_sysent = &g_native_vec; m->p.p_sigacts = &m->ps; m->p.p_pid = m->pid; m->ps = g_kps;
    m->t.td_tid = 100000 + m->pid;
    m->t.td_proc = &m->p; m->t.td_frame = &m->tf; m->t.td_pcb = &m->pcb; m->t.td_lock = &g_td_mtx; m->t.td_state = 0;
    m->p.p_threads.tqh_first = &m->t; m->p.p_numthreads = 1; m->lead = m;
    memset(&m->tf, 0xcc, sizeof(m->tf));                    /* a stale frame: nothing may leak from it */
    m->pcb.pcb_save = m->fpsave;
    m->vm = vm0; m->p.p_vmspace = m->vm;
    *fr->fr_procp = &m->p;
    return 0;
}
static void *child_main(void *arg);
static void m_cpu_fork_kthread_handler(void *td, void (*fn)(void *), void *arg)
{
    struct mproc *m = mp_of_td(td);

    m->fn = (void (*)(void *, void *))(void *)fn; m->arg = arg; ord('H');
    if (m->vm != NULL && PASID_FLAG(m->vm))
        atomic_fetch_add(&c_fork_copy_bound, 1);                /* do_fork gives the fork copy's PASID back right after fork1, before the child can run */
}
static void m_thread_lock_flags(void *td, int o, const char *f, int l)
{
    (void)td; (void)o; (void)f; (void)l;
    pthread_mutex_lock(&g_td_sched_m);
    atomic_fetch_add(&c_thread_lock, 1);
}
static void m_unlock_spin(void *lw, int o, const char *f, int l)
{
    (void)lw; (void)o; (void)f; (void)l;
    atomic_fetch_add(&c_unlock_spin, 1);
    pthread_mutex_unlock(&g_td_sched_m);
}

static void m_exit1(void *tdv, int rv, int sig);
static _Atomic int g_dead;                                 /* (defined with the DEAD model below) */
static _Atomic int g_exit1_premature;                      /* test: exit1 publishes the zombie without stopping starting siblings (the old mock; the core must survive it)
 */
static _Atomic int g_thread_start_delay_ms;                /* the NEXT NEW_THREAD child starts its endpoint this many ms after its pthread began */
static void *child_main(void *arg)
{
    struct mproc *m = arg;
    pthread_cleanup_push(user_thread_done, NULL);
    t_td = &m->t;
    if (m->is_thread) {
        int d = atomic_exchange(&g_thread_start_delay_ms, 0);

        if (d) usleep((useconds_t)d * 1000);
    }
    m->fn(m->arg, &m->tf);                                  /* lkl_endpoint_start(arg, frame) */
    /* "return to user mode": serve syscalls until told to stop */
    pthread_mutex_lock(&m->m);
    m->in_user = 1; pthread_cond_broadcast(&m->c);
    pthread_mutex_unlock(&m->m);
    pthread_mutex_lock(&g_k_m); pthread_cond_broadcast(&g_k_c); pthread_mutex_unlock(&g_k_m);       /* exit1 may be waiting for this thread to stop being 'starting' */
    pthread_mutex_lock(&m->m);
    for (;;) {
        while (!m->cmd) pthread_cond_wait(&m->c, &m->m);
        if (m->cmd == 2) break;
        if (m->cmd == 4) {                                   /* exit1 under SIGKILL: thread_single(SINGLE_EXIT), wait for the others, sigexit */
            pthread_mutex_unlock(&m->m);
            ((struct proc *)m->t.td_proc)->p_flag |= 0x400;
            pthread_mutex_lock(&g_k_m); while (m->lead->p.p_numthreads > 1) pthread_cond_wait(&g_k_c, &g_k_m); pthread_mutex_unlock(&g_k_m);
            m_exit1(&m->t, 0, 9);
        }
        if (m->cmd == 5) {                                   /* suicide at the user boundary (thread_suspend_check, P_SINGLE_EXIT) */
            pthread_mutex_unlock(&m->m);
            g_linux_vec.sv_thread_detach(&m->t);
            lkl_core_imports.kern_thr_exit(&m->t);
        }
        if (m->cmd == 3) { pthread_mutex_unlock(&m->m); m_exit1(&m->t, 0, 9); }          /* FreeBSD sigexit in userret: no hook of ours runs */
        m->cmd = 0;
        pthread_mutex_unlock(&m->m);
        struct trapframe *tf = &m->tf;
        if (m->cmd_nr == 9999) {                             /* a user page fault at cmd_a0 (lkl_sv_trap), not a syscall */
            tf->tf_addr = m->cmd_a0; tf->tf_err = 6;
            (void)lkl_sv_trap(&m->t);
        } else {
            tf->tf_rax = (unsigned long long)m->cmd_nr; tf->tf_rdi = m->cmd_a0; tf->tf_rcx = 0x44; tf->tf_rflags = 0x246;
            lkl_fetch_syscall_args(&m->t);
            lkl_dispatch(&m->t, m->t.td_sa.args);           /* may not return (exit_group -> exit1) */
        }
        pthread_mutex_lock(&m->m);
        m->cmd_res = tf->tf_rax; m->cmd_done = 1; pthread_cond_broadcast(&m->c);
    }
    pthread_mutex_unlock(&m->m);
    pthread_cleanup_pop(1);
    return NULL;
}
static void *scheduled_child_main(void *arg)
{
    /* sched_add(SRQ_HOLDTD) cannot let the child run until the creator
     * drops td_lock. */
    pthread_mutex_lock(&g_td_sched_m);
    pthread_mutex_unlock(&g_td_sched_m);
    return child_main(arg);
}

static void m_sched_add(void *td, int flags)
{
    struct mproc *m = mp_of_td(td);
    CHECK_EQ(flags & (int)lkl_core_kabi.k_SRQ_HOLDTD, (int)lkl_core_kabi.k_SRQ_HOLDTD);      /* 14.4 would unlock the thread lock itself otherwise */
    atomic_fetch_add(&c_sched_add, 1);
    g_tdstate_at_sched = m->t.td_state;
    m->has_thread = 1;
    atomic_fetch_add(&g_user_threads, 1);
    pthread_create(&m->th, NULL, scheduled_child_main, m);
    if (m->is_thread) pthread_detach(m->th);
}
/* exit1's publication step (also run by a test helper on behalf of a thread that is busy elsewhere: a FreeBSD kill arrives from outside). */
static void exit1_publish(struct mproc *m, int rv)
{
    struct mproc *L;

    atomic_fetch_add(&c_exit1, 1);
    L = m->lead;
    pthread_mutex_lock(&g_k_m);
    /* FreeBSD exit1 (kern_exit.c): thread_single(SINGLE_EXIT) stops every other thread BEFORE p_state = PRS_ZOMBIE.  A sibling that was just linked and is
     * still running lkl_thread_start has not reached a suspension point, so the process cannot be a zombie (and cannot be reaped, its record cannot be freed)
     * until that thread is past its start (in_user: stopped at the user boundary) or gone (tdone).  Bounded, so a regression is a failed check, not a hang. */
#ifndef PROC_TEST_EXIT1_PREMATURE_MUTANT
    if (!atomic_load(&g_exit1_premature) && !g_dead) {
        struct timespec dl;

        clock_gettime(CLOCK_REALTIME, &dl); dl.tv_sec += 5;
        for (;;) {
            int starting = 0;

            for (struct mproc *q = g_mprocs; q; q = q->next)
                if (q->lead == L && q != m && q->is_thread && q->has_thread && !q->in_user && !q->tdone) starting = 1;
            if (!starting || g_dead) break;
            if (pthread_cond_timedwait(&g_k_c, &g_k_m, &dl) != 0) break;
        }
    }
#endif
    pasid_release(L->vm);                                   /* the process's vmspace dies with it: pmap_release unbinds a PASID that is still bound */
    m->tdone = 1; L->zombie = 1; L->exit_rv = rv; pthread_cond_broadcast(&g_k_c);
    pthread_mutex_unlock(&g_k_m);
}
static void m_exit1(void *tdv, int rv, int sig)
{
    (void)sig;
    exit1_publish(mp_of_td(tdv), rv);
    pthread_exit(NULL);
}
static _Atomic int g_steal_zombie;
static int m_kern_wait6(void *tdv, int idtype, long long id, int *status, int options, void *wr, void *si)
{
    struct thread *td = tdv; (void)wr; (void)si;
    int nowait = (options & 8) != 0;
    atomic_fetch_add(&c_wait6, 1);
    CHECK(td->td_proc == &g_kproc); CHECK_EQ(options & ~8, 16); CHECK(idtype == 7 || idtype == 0);
    CHECK(nowait == (idtype == 7));                         /* WNOWAIT peek on P_ALL, then the real reap by P_PID */
#ifdef PROC_RETRY_TEST_ONLY
    if (idtype == 0 && g_native_reap_delay_us)
        usleep((useconds_t)g_native_reap_delay_us);
#endif
    pthread_mutex_lock(&g_k_m);
    for (;;) {
        int children = 0;
        struct mproc *z = NULL;
        for (struct mproc *m = g_mprocs; m; m = m->next) if (!m->reaped && !m->is_thread) {
            if (idtype == 0 && m->pid != (int)id) continue;
            children++; if (m->zombie && !z) z = m; }
        if (z) {
            td->td_retval[0] = (unsigned long long)z->pid; *status = z->exit_rv << 8;
            if (nowait && atomic_exchange(&g_steal_zombie, 0)) {   /* someone else reaped it: the live list keeps a process whose BSD side is gone */
                z->peeked = 1; z->reaped = 1;
                pthread_mutex_unlock(&g_k_m);
                if (z->has_thread) pthread_join(z->th, NULL);
                for (struct mproc *t = g_mprocs; t; t = t->next) if (t->is_thread && t->lead == z) { while (!t->tdone) usleep(100); }
                return 10;                                  /* (the mock memory stays valid: the sweep still looks at the stale list entry) */
            }
            if (nowait) { z->peeked = 1; pthread_mutex_unlock(&g_k_m); return 0; }
            CHECK(z->peeked);
            z->reaped = 1;
            pthread_mutex_unlock(&g_k_m);
            if (z->has_thread) pthread_join(z->th, NULL);
            for (struct mproc *t = g_mprocs; t; t = t->next) if (t->is_thread && t->lead == z) { while (!t->tdone) usleep(100); }
            z->freed = 1;                                   /* from here on the proc/thread memory would be gone */
            return 0;
        }
        if (!children) { pthread_mutex_unlock(&g_k_m); return 10; }
        pthread_cond_wait(&g_k_c, &g_k_m);
    }
}
static int m_kern_thr_alloc(void *p, int pages, void **newtd)
{
    struct mproc *L = mp_of_proc(p); (void)pages;
    if (g_fail_thr_alloc) return g_fail_thr_alloc;
    atomic_fetch_add(&c_thr_alloc, 1);
    struct mproc *n = arena_calloc(sizeof(*n));
    pthread_mutex_init(&n->m, NULL); pthread_cond_init(&n->c, NULL);
    n->is_thread = 1; n->lead = L; n->t.td_proc = p; n->t.td_frame = &n->tf; n->t.td_pcb = &n->pcb; n->t.td_lock = &g_td_mtx;
    n->pcb.pcb_save = n->fpsave; memset(&n->tf, 0xcc, sizeof(n->tf));
    n->t.td_state = 0;
    memset(&n->t.td_zero_a, 0x5a, sizeof(n->t.td_zero_pad));      /* garbage the core must zero (startzero range) */
    pthread_mutex_lock(&g_k_m);
    n->t.td_tid = 100000 + g_next_pid++;
    n->next = g_mprocs; g_mprocs = n;
    pthread_mutex_unlock(&g_k_m);
    *newtd = &n->t;
    return 0;
}
static void m_thread_cow_get(void *n, void *o) { (void)n; (void)o; ord('c'); }
static void m_thread_cow_free(void *n) { (void)n; }
static void m_thread_free(void *n) { (void)n; }
static void m_cpu_copy_thread(void *n, void *o) { struct mproc *a = mp_of_td(n), *b = mp_of_td(o); atomic_fetch_add(&c_copy_thread, 1); ord('y'); a->tf = b->tf; }
static void m_thread_link(void *n, void *p)
{ (void)n; struct mproc *L = mp_of_proc(p); atomic_fetch_add(&c_thread_link, 1); ord('l'); pthread_mutex_lock(&g_k_m); L->p.p_numthreads++; pthread_mutex_unlock(&g_k_m); }
static void m_sched_fork_thread(void *td, void *ch) { (void)td; (void)ch; atomic_fetch_add(&c_sched_fork, 1); ord('f'); }
static void m_tidhash_add(void *td) { (void)td; atomic_fetch_add(&c_tidhash, 1); ord('t'); }
static pthread_mutex_t *mtx_of(void *base);
static _Atomic int c_thread_single; static int g_fail_thread_single;
static int m_thread_single(void *pv, int mode)
{
    struct mproc *L = mp_of_proc(pv); pthread_mutex_t *pm = mtx_of((char *)&L->p.p_mtx);
    atomic_fetch_add(&c_thread_single, 1); CHECK_EQ(mode, 1);
    if (g_fail_thread_single) return 1;
    if (!(L->p.p_flag & 0x80)) return 0;
    CHECK(pthread_mutex_trylock(pm) != 0);                 /* PROC_LOCK held by the caller, as thread_single requires */
    pthread_mutex_unlock(pm);                              /* the real one sleeps with the proc lock dropped */
    pthread_mutex_lock(&g_k_m);
    while (L->p.p_numthreads > 1) pthread_cond_wait(&g_k_c, &g_k_m);
    pthread_mutex_unlock(&g_k_m);
    pthread_mutex_lock(pm);
    L->p.p_flag &= ~0x80u;                                 /* unthreaded again */
    return 0;
}
static int m_kern_thr_exit(void *tdv)
{
    struct mproc *m = mp_of_td(tdv), *L = m->lead;
    atomic_fetch_add(&c_thr_exit, 1);
    pthread_mutex_lock(&g_k_m);
    if (L->p.p_numthreads > 1) {
        L->p.p_numthreads--; m->tdone = 1; pthread_cond_broadcast(&g_k_c);
        pthread_mutex_unlock(&g_k_m);
        m_wakeup(&L->p.p_numthreads);
        pthread_exit(NULL);
    }
    pthread_mutex_unlock(&g_k_m);
    return 0;
}
static void *m_crhold(void *c) { atomic_fetch_add(&c_crhold, 1); return c; }
static void m_crfree(void *c) { (void)c; atomic_fetch_add(&c_crfree, 1); }
static int m_endpoint_cred_set(void *pv, void *tdv, void *cred)
{ struct mproc *m = mp_of_proc(pv); atomic_fetch_add(&c_cred_set, 1); CHECK(&m->t == tdv); CHECK(m->t.td_state != 2); m->cred = cred; return 0; }
static _Atomic int c_vmx_recursed, c_vm_free;
static void m_vmspace_free(void *vm) { pasid_release(vm); atomic_fetch_add(&c_vm_free, 1); }
static int m_vmspace_exec(void *p, uint64_t mn, uint64_t mx)
{
    struct mproc *m = mp_of_proc(p);
    if (t_td->td_pflags & 0x40000000) atomic_fetch_add(&c_vmx_recursed, 1);     /* INVARIANTS: KASSERT(!(td_pflags & TDP_EXECVMSPC), "vmspace_exec recursed") */
#ifndef PROC_RETRY_TEST_ONLY
    if (p == t_td->td_proc) t_td->td_pflags |= 0x40000000;
#endif
    atomic_fetch_add(&c_vmspace_exec, 1); ord('E'); g_vmx.min = mn; g_vmx.max = mx;
    if (g_fail_vmspace_exec == 12) { atomic_fetch_add(&g_pool_leaked, 1); return 12; }
    if (g_fail_vmspace_exec) return g_fail_vmspace_exec;
#ifdef PROC_RETRY_TEST_ONLY
    if (p == t_td->td_proc) t_td->td_pflags |= 0x40000000;
#endif
    { static void *grave[1024]; static int ng; if (ng < 1024) grave[ng++] = m->vm; (void)grave; }   /* never reuse an address: vmspace identity */
    {
        struct vmspace *nvm = arena_calloc(sizeof(struct vmspace));

        if (pasid_bind(nvm) != 0)
            return 12;                                      /* the table is full: nothing was made */
        m->vm = nvm; m->p.p_vmspace = m->vm;
    }
    return 0;
}
static void m_map_lock(void *map, const char *f, int l) { (void)map; (void)f; (void)l; ord('('); }
static void m_map_unlock(void *map, const char *f, int l) { (void)map; (void)f; (void)l; ord(')'); }
static int m_vm_map_insert(void *map, void *obj, uint64_t off, uint64_t s, uint64_t e, uint8_t prot, uint8_t max, int cow)
{
    (void)map; atomic_fetch_add(&c_map_insert, 1); ord('I');
    g_ins.obj = obj; g_ins.off = off; g_ins.start = s; g_ins.end = e; g_ins.prot = prot; g_ins.max = max; g_ins.cow = cow;
    return 0;
}
static int m_kern_sigaction(void *td, int sig, const void *act, void *oact, int flags)
{
    (void)flags;
    atomic_fetch_add(&c_sigaction, 1);
    if (sig == 1) ord('S');
    if (g_fail_sigaction_at && sig == g_fail_sigaction_at) return 22;
    struct thread *t = td;
    struct proc *p = t->td_proc;
    struct sigacts *ps = p->p_sigacts;
    if ((sig == 20) == (p == &g_kproc)) g_sig_bad++;
    ps->caught[sig / 32] |= 1u << (sig % 32);
    const struct sigaction *a = act;
    if (!a || a->sa_handler == NULL || a->sa_handler == (void *)1 || !(a->sa_flags & 0x10) || a->sa_mask[0] || a->sa_mask[1] ||
        a->sa_mask[2] || a->sa_mask[3] || oact != NULL || sig == 9 || sig == 17 || sig < 1 || sig > 126) g_sig_bad++;
    g_sig_seen[sig]++;
    return 0;
}
static struct { void *base; pthread_mutex_t m; } g_mtxt[4096]; static int g_mtxt_n; static pthread_mutex_t g_mtxt_g = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *mtx_of(void *base)
{
    pthread_mutex_lock(&g_mtxt_g);
    for (int i = 0; i < g_mtxt_n; i++) if (g_mtxt[i].base == base) { pthread_mutex_unlock(&g_mtxt_g); return &g_mtxt[i].m; }
    if (g_mtxt_n == 4096) abort();
    g_mtxt[g_mtxt_n].base = base; pthread_mutex_init(&g_mtxt[g_mtxt_n].m, NULL);
    pthread_mutex_t *r = &g_mtxt[g_mtxt_n++].m;
    pthread_mutex_unlock(&g_mtxt_g);
    return r;
}
/* Test gate: the thread whose td is g_gate_td parks at its next process-lock acquisition (a started thread: thread_body takes the process lock first) until the
 * test clears the gate - a deterministic hold of a starting thread between its start and the point where it reads its process record. */
static void *volatile g_gate_td; static pthread_mutex_t g_gate_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_gate_c = PTHREAD_COND_INITIALIZER;
static atomic_int g_gate_hits;
static void gate_wait(void)
{
    if (g_gate_td == NULL || g_gate_td != (void *)t_td)
        return;
    atomic_fetch_add(&g_gate_hits, 1);
    pthread_mutex_lock(&g_gate_m);
    while (g_gate_td == (void *)t_td) pthread_cond_wait(&g_gate_c, &g_gate_m);
    pthread_mutex_unlock(&g_gate_m);
}
static void gate_set(void *td) { pthread_mutex_lock(&g_gate_m); g_gate_td = td; pthread_mutex_unlock(&g_gate_m); }
static void gate_clear(void) { pthread_mutex_lock(&g_gate_m); g_gate_td = NULL; pthread_cond_broadcast(&g_gate_c); pthread_mutex_unlock(&g_gate_m); }
static void m_mtx_lock(void *lw, int o, const char *f, int l)
{ (void)o; (void)f; (void)l; gate_wait(); atomic_fetch_add(&c_proc_locks, 1); pthread_mutex_lock(mtx_of((char *)lw - offsetof(struct mtx, mtx_lock))); }
static void m_mtx_unlock(void *lw, int o, const char *f, int l)
{ (void)o; (void)f; (void)l; pthread_mutex_unlock(mtx_of((char *)lw - offsetof(struct mtx, mtx_lock))); }
static void *m_tdfind(int tid, int pid)
{
    struct mproc *m;
    struct proc *p = NULL;

    CHECK(!t_in_notifier);
    pthread_mutex_lock(&g_k_m);
    for (m = g_mprocs; m != NULL; m = m->next) {
        p = m->t.td_proc;
        if (!m->reaped && !m->tdone && m->t.td_tid == tid &&
            (pid == -1 || p->p_pid == pid))
            break;
    }
    if (m != NULL && g_recycle_newborn == 1 + m->is_thread) {
        /* The old thread is gone. Make the new occupant's fields canaries
         * for the creator that was just about to resume setup. */
        g_recycle_newborn = 0;
        g_recycled_newborn = m;
        m->t.td_tid += 500000;
        m->t.td_proc = &g_foreign_proc;
        m->t.td_emuldata = (void *)0x4321;
        m->fn = NULL;
        m->arg = NULL;
        if (m->is_thread) {
            m->tdone = 1;
            m->lead->p.p_numthreads--;
        } else {
            m->reaped = 1;
        }
        m = NULL;
    }
    pthread_mutex_unlock(&g_k_m);
    if (m == NULL) {
        atomic_fetch_add(&c_lookup_misses, 1);
        return NULL;
    }
    m_mtx_lock((void *)&p->p_mtx.mtx_lock, 0, NULL, 0);
    return &m->t;
}

static void (*g_kick_alarm_fn)(void *);
static void *g_kick_alarm_arg;
static int g_hold_kick_alarm;
static void m_callout_init(void *co, int mpsafe) { CHECK(co != NULL && mpsafe); }
static int m_callout_stop(void *co, int flags, void (*drain)(void *))
{ CHECK(co != NULL && flags == 1 && drain == NULL); g_kick_alarm_fn = NULL; return 0; }
static int m_callout_reset(void *co, long long sbt, long long pr, void (*fn)(void *), void *arg, int cpu, int flags)
{
    (void)sbt; (void)pr; (void)cpu; (void)flags;
    CHECK(co != NULL && fn != NULL);
    if (g_hold_kick_alarm) {
        g_kick_alarm_fn = fn;
        g_kick_alarm_arg = arg;
    } else {
        fn(arg);
    }
    return 0;
}
static void m_run_kick_alarm(void)
{
    void (*fn)(void *) = g_kick_alarm_fn;

    g_kick_alarm_fn = NULL;
    CHECK(fn != NULL);
    if (fn != NULL)
        fn(g_kick_alarm_arg);
}
static void m_mtx_init(void *lw, const char *n, const char *t, int o) { (void)lw; (void)n; (void)t; (void)o; }
static void m_mtx_destroy(void *lw) { (void)lw; }
/* sleep/wakeup: one global condition; wakeups broadcast (spurious wakeups are legal, callers loop) */
static pthread_mutex_t g_slp_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_slp_c = PTHREAD_COND_INITIALIZER; static unsigned g_slp_epoch;
static void m_wakeup(const void *chan)
{ (void)chan; atomic_fetch_add(&c_wakeup, 1); pthread_mutex_lock(&g_slp_m); g_slp_epoch++; pthread_cond_broadcast(&g_slp_c); pthread_mutex_unlock(&g_slp_m); }
static int m_sleep(const void *chan, void *lo, int pri, const char *wm, long long sbt, long long pr, int fl)
{
    pthread_mutex_t *mx = mtx_of((char *)lo - offsetof(struct mtx, lock_object));
    int rv = 0; unsigned e; struct timespec dl; long long waited_ms = 0, lim_ms = sbt ? (sbt * 1000) >> 32 : 0;
    (void)chan; (void)wm; (void)pr; (void)fl;
    atomic_fetch_add(&c_sleep, 1);
    pthread_mutex_lock(&g_slp_m);
    e = g_slp_epoch;
    pthread_mutex_unlock(mx);                               /* the interlock is dropped only after the sleep is registered */
    while (g_slp_epoch == e) {
        if ((pri & 0x100) && atomic_exchange(&g_sleep_intr_req, 0)) { rv = 4; break; }
        clock_gettime(CLOCK_REALTIME, &dl); dl.tv_nsec += 2000000; if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_slp_c, &g_slp_m, &dl);
        waited_ms += 2;
        if (lim_ms && waited_ms >= lim_ms) { rv = 35; break; }
    }
    pthread_mutex_unlock(&g_slp_m);
    pthread_mutex_lock(mx);
    return rv;
}
static int g_xs_get_err, g_xs_set_err; static void *g_xs_last_addr; static char *g_xs_last_xf; static unsigned long g_xs_last_xfsize;
static int m_fpugetregs(void *td) { (void)td; atomic_fetch_add(&c_fpuget, 1); return g_xs_get_err; }
static int m_fpusetregs(void *td, void *addr, char *xf, unsigned long xfsize)
{ (void)td; atomic_fetch_add(&c_fpuset, 1); g_xs_last_addr = addr; g_xs_last_xf = xf; g_xs_last_xfsize = xfsize; return g_xs_set_err; }
static int m_pause_sbt(const char *w, long long sbt, long long pr, int fl)
{
    (void)pr; (void)fl; atomic_fetch_add(&c_pause, 1);
    if (g_vm_pause_hook && w != NULL && strcmp(w, "lklvm") == 0) { void (*h)(void *) = g_vm_pause_hook; g_vm_pause_hook = NULL; h(g_vm_pause_cookie); }
    usleep((useconds_t)(sbt >> 32 ? 20000 : 1000));
    return 35;
}
static int m_copyin(const void *u, void *k, unsigned long n) { if (!u) return 14; memcpy(k, u, n); return 0; }
static int m_copyinstr(const void *u, void *k, unsigned long n, unsigned long *done)
{ if (!u) return 14; size_t l = strnlen(u, n); if (l == n) return 63; memcpy(k, u, l + 1); if (done) *done = l + 1; return 0; }
static _Atomic int c_sigkill;
static void *g_sig_td[64]; static _Atomic int g_sig_n;           /* every td the core signalled (the dead sweep must pick a live thread of the process, not the endpoint's recorded td) */
static void m_tdsignal(void *td, int sig)
{
    { int k = atomic_fetch_add(&g_sig_n, 1); if (k < 64) g_sig_td[k] = td; }
    struct mproc *m = mp_of_td(td);
    if (m && (m->lead ? m->lead->freed : m->freed)) { g_failed++; fprintf(stderr, "FAIL kick on a freed process\n"); }
    if (sig == 9 && m) {                                    /* FreeBSD SIGKILL: sigexit of the whole process at the user boundary */
        atomic_fetch_add(&c_sigkill, 1);
        for (struct mproc *t = g_mprocs; t; t = t->next)
            if (t->lead == m->lead && !t->tdone) { pthread_mutex_lock(&t->m); t->cmd = 3; pthread_cond_broadcast(&t->c); pthread_mutex_unlock(&t->m); }
    }
}

/* host layer symbols */
static struct proc g_other_proc; static void *g_kproc_override;
void *lkl_host_kproc(void) { return g_kproc_override ? g_kproc_override : (void *)&g_kproc; }
void *lkl_host_anchor_td(void) { return &g_anchor_td; }
void *lkl_host_curthread(void) { return &g_anchor_td; }
static atomic_int t_fail_stack;                            /* LKL_PROC_STEPS test: the next task stack allocation fails */
int lkl_host_stack_alloc(struct lkl_host_stack *s)
{ if (atomic_exchange(&t_fail_stack, 0)) return LKL_ENOMEM; void *p = arena_add(aligned_alloc(4096, 131072)); if (!p) return LKL_ENOMEM; s->base = (lkl_u64)(unsigned long)p; s->size = 131072; s->priv = p; atomic_fetch_add(&c_stack_alloc, 1); return 0; }
void lkl_host_stats(struct lkl_host_stats *o)            /* what proc_step_note snapshots (LKL_PROC_STEPS only): the stacks this test handed out */
{ memset(o, 0, sizeof(*o)); o->ntask_stack = (lkl_u32)(atomic_load(&c_stack_alloc) - atomic_load(&c_stack_free)); o->nkthread = 7; o->nobject = 11; }
static _Thread_local int t_is_kthread;
void lkl_host_thread_forget(void) { atomic_fetch_add(&c_forget, 1); }
#ifdef LKL_SMP
int lkl_host_endpoint_current(struct lkl_td_rec *rec)
{
    CHECK(t_td->td_emuldata == rec && rec->ti == NULL);
    return 0;
}
#endif
static _Atomic(void *) g_forget_dead_last;
static atomic_uint g_forget_dead_tid;
static atomic_int c_forget_dead;
void lkl_host_thread_forget_dead(void *td, lkl_u32 tid) { atomic_store(&g_forget_dead_last, td); atomic_store(&g_forget_dead_tid, tid); atomic_fetch_add(&c_forget_dead, 1); }
void lkl_host_stack_set(unsigned long b, unsigned long s) { (void)b; (void)s; }
/* Entering Linux is the lease acquisition of the real kernel: DEAD is checked THERE, a thread inside an entry frame unwinds to it (longjmp: the Linux body never runs) and a thread without
 * a frame would park for good (c_parked, which every DEAD test asserts stays 0).  Whether DEAD is already published when the call starts is a race the core cannot close (the exits racing
 * DEAD in t_dead_mixed hit it on purpose; the old check counted the call as "Linux after DEAD" and flaked 1 run in ~40 under ASan: lkl_external_task_unbind / lkl_ext_user_syscall entered
 * just as DEAD was published); the kernel resolves it with this unwind, so the mock does too.  What stays a violation (counted, with the first mock named): a FRAMELESS thread entering Linux
 * after DEAD - the core must never call Linux from there (it would park), and the proc layer's reaper/launcher/kill threads run their Linux calls in private frames only. */
static _Atomic int g_dead; static _Atomic int c_linux_after_dead; static const char *_Atomic g_after_dead_fn;
static _Thread_local jmp_buf *t_dead_jb;
#define LINUX_CALL() do { if (g_dead) { if (t_dead_jb) longjmp(*t_dead_jb, 1); atomic_fetch_add(&c_linux_after_dead, 1); g_after_dead_fn = __func__; } } while (0)
int lkl_host_is_dead(void) { return g_dead; }
static char g_log_buf[512];
void lkl_host_log_write(const char *b, int n) { if (n > 0 && n < (int)sizeof(g_log_buf)) { memcpy(g_log_buf, b, (size_t)n); g_log_buf[n] = 0; } }
void lkl_external_task_note_user_ns(void *t, lkl_u64 ns, unsigned int cpu) { (void)t; (void)ns; (void)cpu; }
unsigned int lkl_external_task_vcpu(void *t) { (void)t; return 0; }
int lkl_external_task_sclat_get(void *t, unsigned long long *o) { (void)t; (void)o; return 0; }
int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *, lkl_u32, lkl_s32, struct lkl_host_priority *);
static _Atomic int g_pri_flag_bind, g_pri_leave_n, g_pri_leave_bad;                  /* LKL_PRI_CEILING: a bind wait lends the thread a priority (kt->pri_slept); the start frames must end it */
static void *g_dying_td[64]; static _Atomic int g_dying_n;                         /* LKL_PRI_ROLE_DYING calls of the dead sweep: the first thread of each process about to be SIGKILLed */
static int pri_dying_hook(void *td, int role) { if (role == LKL_PRI_ROLE_DYING) { int i = atomic_fetch_add(&g_dying_n, 1); if (i < 64) g_dying_td[i] = td; } return 0; }
static int pri_leave_hook(void *td, int role) { struct lkl_ktask *kt = ((struct thread *)td)->td_emuldata; if (role == LKL_PRI_ROLE_LEAVE) { atomic_fetch_add(&g_pri_leave_n, 1); if (!kt || !kt->pri_slept) atomic_fetch_add(&g_pri_leave_bad, 1); if (kt) kt->pri_slept = 0; } return 0; }
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
int (*lkl_host_td_sched_read)(void *td, struct lkl_host_td_sched *out);                                 /* the stranded-endpoint watch's scheduler view: NULL here (no target) */
int (*lkl_host_rq_cpu_read)(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *out);
int lkl_external_task_acct_stamps(void *t, void *out) { (void)t; (void)out; return -1; }   /* perf stamps: not available in the mock */
static _Atomic int c_mm_release;
static _Atomic int c_parked;
/* a Linux call that sleeps on the CPU lease: after DEAD it unwinds to the entry frame, or - with no frame - parks for good (the real host layer) */
#define DEAD_POINT() do { if (g_dead) { if (t_dead_jb) longjmp(*t_dead_jb, 1); atomic_fetch_add(&c_parked, 1); for (;;) pause(); } } while (0)
int lkl_host_entry_run(struct lkl_host_entry *e, void (*fn)(void *), void *arg)
{
    jmp_buf jb, *prev = t_dead_jb;
    (void)e;
    if (setjmp(jb) == 0) { t_dead_jb = &jb; fn(arg); t_dead_jb = prev; return LKL_HOST_ENTRY_NORMAL; }
    t_dead_jb = prev;
    return LKL_HOST_ENTRY_DEAD;                              /* unwound by DEAD (a host sleep saw it) */
}
int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg) { (void)top; return fn(arg); }


/* mm module mock: destroy is EBUSY while attached, as the real one; Linux releases on mm teardown (unshared exit/exec) or
 * through lkl_ext_user_detach_vmspace (shared mm) */
struct lkl_vmproj { void *proc; int attached; unsigned long long id, resident; struct vmspace *vm; };
static _Atomic int c_detach; static _Atomic unsigned long long g_mm_ids; static _Atomic unsigned long long g_fresh_resident;
struct lkl_vmproj *lkl_mm_vmproj_create(void *proc)
{ struct lkl_vmproj *v = calloc(1, sizeof(*v)); v->proc = proc; v->vm = mp_of_proc(proc)->vm; v->id = ++g_mm_ids; v->resident = g_fresh_resident; atomic_fetch_add(&c_mm_create, 1); ord('V'); return v; }
int lkl_mm_vmproj_destroy(struct lkl_vmproj *v)
{ if (v->attached) return 16; atomic_fetch_add(&c_mm_destroy, 1); pasid_release(v->vm); free(v); return 0; }
unsigned long long lkl_mm_vmproj_resident(struct lkl_vmproj *v) { return v->resident; }
void lkl_mm_stats(struct lkl_mm_stats *o) { memset(o, 0, sizeof(*o)); o->vmproj_live = (unsigned long long)(c_mm_create - c_mm_destroy); o->attaches = 7; }
unsigned lkl_mm_shortage_backoff(void) { return 0; }        /* core/mm: the fault-entry backoff (vec_trap.c); no host memory model here */
unsigned lkl_mm_vmproj_state(const struct lkl_vmproj *v) { return v->attached ? 1 : 0; }
unsigned long long lkl_mm_vmproj_mm_id(const struct lkl_vmproj *v) { return v->id; }
int lkl_ext_user_detach_vmspace(unsigned long long id, void *op)
{ LINUX_CALL(); struct lkl_vmproj *v = op; atomic_fetch_add(&c_detach, 1); CHECK_EQ(id, v->id); ord('D'); v->attached = 0; return 0; }

static int mock_mm_release(void *opaque, lkl_u64 mm_id)
{ struct lkl_vmproj *v = opaque; atomic_fetch_add(&c_mm_release, 1); CHECK_EQ(mm_id, v->id); v->attached = 0; return 0; }
const struct lkl_mm_ops lkl_mm_ops = { .release = mock_mm_release };

/* host operations */
static _Atomic long g_mem_out;
static atomic_ulong t_fail_mem_size;                       /* LKL_PROC_STEPS test: the next mem_alloc of exactly this size fails */
static atomic_ulong g_last_alloc;                           /* size of the latest mem_alloc, for the snapshot sizing test */
static void *op_mem_alloc(unsigned long n) { if (n == atomic_load(&t_fail_mem_size) && atomic_exchange(&t_fail_mem_size, 0) == n) return NULL; unsigned long *p = malloc(n + 16); if (!p) return NULL; atomic_store(&g_last_alloc, n); atomic_fetch_add(&g_mem_out, 1); return p + 2; }
static void op_mem_free(void *q) { if (!q) return; atomic_fetch_sub(&g_mem_out, 1); free((unsigned long *)q - 2); }
struct msem { pthread_mutex_t m; pthread_cond_t c; int n; };
/* Use-after-free detection for the host objects fini frees: a registry of live mutexes/semaphores; a lock/unlock/up/down on anything else
 * is counted (and skipped) instead of being undefined behaviour.  This is the v13 memguard failure: a reaper locked a freed proc_g.lock. */
static void *g_live_obj[512]; static pthread_mutex_t g_live_m = PTHREAD_MUTEX_INITIALIZER; static atomic_int c_stale_obj;
static void live_add(void *p) { pthread_mutex_lock(&g_live_m); for (int i = 0; i < 512; i++) if (!g_live_obj[i]) { g_live_obj[i] = p; break; } pthread_mutex_unlock(&g_live_m); }
static void live_del(void *p) { pthread_mutex_lock(&g_live_m); for (int i = 0; i < 512; i++) if (g_live_obj[i] == p) g_live_obj[i] = NULL; pthread_mutex_unlock(&g_live_m); }
static int live_has(void *p) { int r = 0; pthread_mutex_lock(&g_live_m); for (int i = 0; i < 512; i++) if (g_live_obj[i] == p) r = 1; pthread_mutex_unlock(&g_live_m); if (!r) atomic_fetch_add(&c_stale_obj, 1); return r; }
/* Test hook: the next sem_down on the semaphore this thread allocated last (the endpoint's `done`: proc_ep_new allocates it just before the creator waits on it)
 * returns at once, as a spurious wake would.  Armed by g_early_wake_next, counted in c_early_wakes. */
static atomic_int g_early_wake_next, c_early_wakes;
/* g_slow_creator_next: after the creator's NORMAL return from the endpoint-done semaphore, the creator is "descheduled" until the child has exited and been reaped
 * (slow_creator_hook, defined with the helpers): the child's pr is freed by the reaper before the creator looks at anything - the real K5 ordering (a service that
 * fails at once).  Counted in c_slow_creators. */
static atomic_int g_slow_creator_next, c_slow_creators;
/* Wait for a CONDITION, not for a duration: the reaper thread reclaims an abandoned endpoint's records after `live` drops, so a count read right after wait_reaped() can still be
 * short under a loaded machine.  Bounded by a wall-clock deadline (20 s), polled every ms; the CHECK that follows then fails only if the condition truly never came. */
#define WAIT_UNTIL(cond) do { struct timespec w0_, w1_; clock_gettime(CLOCK_MONOTONIC, &w0_); \
    for (;;) { if (cond) break; usleep(1000); clock_gettime(CLOCK_MONOTONIC, &w1_); if ((w1_.tv_sec - w0_.tv_sec) * 1000 + (w1_.tv_nsec - w0_.tv_nsec) / 1000000 > 20000) break; } } while (0)

static void slow_creator_hook(void);
static __thread struct lkl_sem *t_last_sem;
static atomic_int t_fail_sem;                              /* LKL_PROC_STEPS test: the next sem_alloc fails */
static struct lkl_sem *op_sem_alloc(int n) { if (atomic_exchange(&t_fail_sem, 0)) return NULL; struct msem *s = op_mem_alloc(sizeof(*s)); pthread_mutex_init(&s->m, NULL); pthread_cond_init(&s->c, NULL); s->n = n; live_add(s); t_last_sem = (void *)s; return (void *)s; }
static void op_sem_free(struct lkl_sem *x) { struct msem *s = (void *)x; live_del(s); pthread_mutex_destroy(&s->m); pthread_cond_destroy(&s->c); op_mem_free(s); }
static void op_sem_up(struct lkl_sem *x) { struct msem *s = (void *)x; if (!live_has(s)) return; pthread_mutex_lock(&s->m); s->n++; pthread_cond_signal(&s->c); pthread_mutex_unlock(&s->m); }
static void op_sem_down(struct lkl_sem *x)
{ struct msem *s = (void *)x; if (!live_has(s)) return;
  if (atomic_load(&g_early_wake_next) && x == t_last_sem && atomic_exchange(&g_early_wake_next, 0)) { atomic_fetch_add(&c_early_wakes, 1); return; }
  pthread_mutex_lock(&s->m);
  while (!s->n) {
      if (g_dead) { pthread_mutex_unlock(&s->m); if (t_dead_jb) longjmp(*t_dead_jb, 1); pthread_exit(NULL); }   /* DEAD: a sleeper unwinds to its entry frame, or out of its kthread */
      struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
      pthread_cond_timedwait(&s->c, &s->m, &ts);
  }
  s->n--; pthread_mutex_unlock(&s->m);
  if (atomic_load(&g_slow_creator_next) && x == t_last_sem && atomic_exchange(&g_slow_creator_next, 0)) { atomic_fetch_add(&c_slow_creators, 1); slow_creator_hook(); }
  }
static struct lkl_mutex *op_mutex_alloc(int r) { (void)r; pthread_mutex_t *m = op_mem_alloc(sizeof(*m)); pthread_mutex_init(m, NULL); live_add(m); return (void *)m; }
static void op_mutex_free(struct lkl_mutex *m) { live_del(m); pthread_mutex_destroy((void *)m); op_mem_free(m); }
/* g_lock_unwind_n > 0: under DEAD a kthread's contended host mutex_lock unwinds (the real host: host_mutex.c mutex_wait2) WITHOUT taking the lock:
 * to its innermost entry frame, or - a kthread with no frame - out of the thread.  Counted down per unwind. */
static _Atomic int g_lock_unwind_n; static atomic_int c_lock_unwinds;
/* g_stack_free_unwind_n > 0: under DEAD a kthread's stack free unwinds INSIDE the pool lock (the real host: host_op_mutex_lock contended -> host_dead_unwind):
 * the stack is dropped from the live accounting (priv cleared first, as the real one) and the thread unwinds to its entry frame / out of the thread. */
static _Atomic int g_stack_free_unwind_n; static atomic_int c_stack_unwinds;
void lkl_host_stack_free(struct lkl_host_stack *s)
{
    void *p = s->priv;
    s->priv = NULL; atomic_fetch_add(&c_stack_free, 1);
    if (g_dead && t_is_kthread && atomic_load(&g_stack_free_unwind_n) > 0 && atomic_fetch_sub(&g_stack_free_unwind_n, 1) > 0) {
        atomic_fetch_add(&c_stack_unwinds, 1);
        if (t_dead_jb) longjmp(*t_dead_jb, 1);
        pthread_exit(NULL);
    }
    arena_free_one(p);
}
static void op_mutex_lock(struct lkl_mutex *m)
{
    if (g_dead && t_is_kthread && atomic_load(&g_lock_unwind_n) > 0 && atomic_fetch_sub(&g_lock_unwind_n, 1) > 0) {
        atomic_fetch_add(&c_lock_unwinds, 1);
        if (t_dead_jb) longjmp(*t_dead_jb, 1);
        pthread_exit(NULL);
    }
    if (live_has(m)) pthread_mutex_lock((void *)m);
}
static void op_mutex_unlock(struct lkl_mutex *m) { if (live_has(m)) pthread_mutex_unlock((void *)m); }
static _Atomic int g_kthreads_live, g_kthreads_created, g_kthreads_joined;
struct tramp { void (*f)(void *); void *a; };
static void tramp_done(void *td) { free(td); atomic_fetch_sub(&g_kthreads_live, 1); }
static void *tramp_main(void *p)
{ struct tramp t = *(struct tramp *)p; free(p); t_is_kthread = 1;
  struct thread *td = calloc(1, sizeof(*td)); td->td_proc = &g_kproc; t_td = td;   /* a kthread of the kproc "lkl" */
  pthread_cleanup_push(tramp_done, td);
  t.f(t.a);
  pthread_cleanup_pop(1); return NULL; }
/* g_create_lag_ms != 0: the NEXT thread runs its body that many ms after it started.  thread_create returns the handle once the thread has
 * STARTED (not when the body is done) - the host's contract since the fix of the v13 HALT use-after-free (host_thread_create_named waits
 * for the first run even under DEAD instead of reporting failure for a thread that starts anyway). */
static _Atomic int g_create_lag_ms;
struct lagged { void (*f)(void *); void *a; int ms; atomic_int *started; };
static void lagged_fn(void *p) { struct lagged l = *(struct lagged *)p; atomic_store(l.started, 1); free(p); usleep((useconds_t)l.ms * 1000); l.f(l.a); }
static lkl_thread_t op_thread_create(void (*f)(void *), void *a)
{ pthread_t th; struct tramp *t = malloc(sizeof(*t)); int lag = atomic_exchange(&g_create_lag_ms, 0); atomic_int started = 0;
  if (lag) { struct lagged *l = malloc(sizeof(*l)); l->f = f; l->a = a; l->ms = lag; l->started = &started; t->f = lagged_fn; t->a = l; } else { t->f = f; t->a = a; }
  atomic_fetch_add(&g_kthreads_live, 1); atomic_fetch_add(&g_kthreads_created, 1);
  if (pthread_create(&th, NULL, tramp_main, t)) { atomic_fetch_sub(&g_kthreads_live, 1); free(t); return 0; }
  if (lag) { while (!atomic_load(&started)) usleep(100); pthread_detach(th); }
  return (lkl_thread_t)th; }
static pthread_mutex_t fini_join_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fini_join_changed = PTHREAD_COND_INITIALIZER;
static int fini_join_hold, fini_join_entered, fini_join_release;
static int op_thread_join(lkl_thread_t t)
{
    pthread_mutex_lock(&fini_join_lock);
    if (fini_join_hold) {
        fini_join_entered = 1;
        pthread_cond_broadcast(&fini_join_changed);
        while (!fini_join_release)
            pthread_cond_wait(&fini_join_changed, &fini_join_lock);
    }
    pthread_mutex_unlock(&fini_join_lock);
    atomic_fetch_add(&g_kthreads_joined, 1);
    return pthread_join((pthread_t)t, NULL);
}
static void op_panic(void) { abort(); }
static struct lkl_host_operations g_hops;
struct lkl_host_operations lkl_core_host_ops;
static lkl_u64 mock_host_time(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (lkl_u64)now.tv_sec * 1000000000ull + (lkl_u64)now.tv_nsec;
}

/* ---------------------------------------------------------------------------------------- Linux side mock */
struct ltask {
    int pid, ppid; int state;                               /* 0 live, 1 zombie, 2 released */
    struct thread *owner; int status; int released;
    int lc_pending, lc_taken, lc_action; struct lkl_et_lifecycle lc;
    int attached, xstate_registered, notifier_set, started;
    void (*notifier)(void *);
    void *notifier_arg;
    struct lkl_vmproj *vp; int shared_mm;
    int kill_flag, exited_ack; struct ltask *leader;
    int committed, rolled_back, detached, is_thread, vfork_child, killed, reg_cpu_ok, kthread, umh_exec; char comm[16]; struct ltask *vchild;
    int handle_released;                                    /* the kernel freed the handle (release_task + lkl_external_task_release) while the core endpoint lives on */
#ifdef LKL_SMP
    lkl_u64 generation;
#endif
    struct ltask *next;
};
static struct ltask *g_ltasks; static int g_next_lpid = 1;
static _Thread_local struct ltask *t_bound;
static pthread_mutex_t g_l_m = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int c_l_abort, c_l_exit_group, c_l_cpu_get, c_l_cpu_put, c_l_vfork_wait, c_l_detach;
static _Thread_local int t_cpu_held;
static void (*g_reap_fn)(void *, void *); static void *g_reap_cookie;
static _Atomic int c_l_exec, c_l_clone, c_l_exit_commit, c_l_wait4, c_l_release, c_l_bind, c_l_unbind, c_l_attach;
static struct ltask *ltask_new(int ppid)
{ struct ltask *t = arena_calloc(sizeof(*t)); pthread_mutex_lock(&g_l_m); t->pid = g_next_lpid++; t->ppid = ppid; t->next = g_ltasks; g_ltasks = t; pthread_mutex_unlock(&g_l_m); return t; }
#ifdef LKL_SMP
static struct ltask *g_recycle_at_ids;
static _Atomic(struct ltask *) g_recycle_at_signal;

lkl_u64 lkl_external_task_handle_generation(void *handle)
{
    struct ltask *t = handle;

    return (lkl_u64)t->pid + t->generation;
}
#endif
static _Atomic int c_qsig, c_blocked, c_pri_catch, c_pri_zero;
int lkl_external_task_queue_signal(void *task, const struct lkl_vec_siginfo *info)
{ LINUX_CALL(); struct ltask *t = task; atomic_fetch_add(&c_qsig, 1); if (info->signo == 9) t->kill_flag = 1; return 0; }
#ifdef LKL_SMP
int lkl_external_task_queue_signal_checked(void *task, lkl_u64 generation,
                                         const struct lkl_vec_siginfo *info)
{
    struct ltask *t = task;

    if (atomic_compare_exchange_strong(&g_recycle_at_signal, &t, NULL))
        t->generation++;
    return generation == lkl_external_task_handle_generation(task) ?
        lkl_external_task_queue_signal(task, info) : -3;
}
#endif
static long mock_exit_now(struct ltask *t, int code)
{
    t->state = 1; t->status = (code & 0xff) << 8; t->lc_pending = 1; t->lc_taken = 0; t->lc_action = 1;
    memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = 1; t->lc.exit_code = code & 0xff; t->lc.pid = t->pid;
    if (t->vp && !t->shared_mm && !t->is_thread) t->vp->attached = 0;
    return 1;
}
int lkl_external_task_claim_init(void **out)
{ LINUX_CALL(); struct ltask *t = ltask_new(0); t->owner = t_td; t_bound = t; *out = t; return 0; }
static _Atomic int g_reap_in_commit;                        /* the next thread bind: Linux autoreaps the thread (release_task -> reap notifier) before the creator registered anything */
static _Atomic int g_dead_at_bind;                          /* the next bind: DEAD arrives first (the launcher drain of the lkl-handle kthread) */
static _Atomic int c_umh_bind_after_dead;
int lkl_external_task_bind(void *h)
{ if (g_dead && strcmp(((struct ltask *)h)->comm, "lkl-umh") == 0) atomic_fetch_add(&c_umh_bind_after_dead, 1);   /* the umh launcher is only ever bound to serve or complete a helper request: never after DEAD */
  if (atomic_exchange(&g_dead_at_bind, 0)) { atomic_store(&g_dead, 1); DEAD_POINT(); } DEAD_POINT(); LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_bind, 1); if (g_fail_bind) return -g_fail_bind;
  if (t->owner || t_bound) return -16;
  t->owner = t_td; t_bound = t;
  if (atomic_load(&g_pri_flag_bind) && t_td->td_emuldata) ((struct lkl_ktask *)t_td->td_emuldata)->pri_slept = 1;
  if (t->is_thread && g_reap_fn && atomic_exchange(&g_reap_in_commit, 0)) g_reap_fn(g_reap_cookie, h);
  return 0; }
static _Atomic int g_dead_at_unbind;                        /* the next unbind: DEAD arrives first (HALT while a sibling thread detaches at the user boundary) */
int lkl_external_task_unbind(void *h)
{ if (atomic_exchange(&g_dead_at_unbind, 0)) { atomic_store(&g_dead, 1); DEAD_POINT(); } LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_unbind, 1); if (t->owner != t_td) return -1; t->owner = NULL; if (t_bound == t) t_bound = NULL; return 0; }
static struct ltask *volatile g_release_at_query;           /* the Linux reap + release of this task lands just before the next snapshot identity query on it */
static struct ltask *volatile g_release_at_ids;             /* ... just before its ids query */
/* The kernel's contract for a reader that is not the owner (handle_registered_cpu_held): a handle that is no longer registered answers -ESRCH.  The PROC_TEST_UAF_MUTANT build
 * models the old kernel, which read the freed handle (a use after free in the kernel, DEAD reason 3 in the core): the mock reports it as a failed check. */
static int mock_stale_handle(struct ltask *t, int ids)
{
    if (!ids && g_release_at_query == t) { g_release_at_query = NULL; t->handle_released = 1; }
    if (ids && g_release_at_ids == t) { g_release_at_ids = NULL; t->handle_released = 1; }
    if (!t->handle_released) return 0;
#ifdef PROC_TEST_UAF_MUTANT
    CHECK(!"the stale handle of a released task was dereferenced");
#endif
    return 1;
}
int lkl_external_task_get_identity(void *h, struct lkl_et_identity *id)
{ if (mock_stale_handle(h, 0)) return -3; LINUX_CALL(); struct ltask *t = h; memset(id, 0, sizeof(*id)); id->pid = t->leader ? t->leader->pid : t->pid; id->tid = t->pid;      /* the kernel: pid = tgid, tid = the task's own id */ id->thread_group_id = t->leader ? t->leader->pid : t->pid; id->parent_pid = t->is_thread ? t->leader->ppid : t->ppid; return 0; }
int lkl_external_task_get_ids(void *h, struct lkl_et_ids *o)
{ if (mock_stale_handle(h, 1)) return -3; LINUX_CALL(); struct ltask *t = h, *l = t->leader ? t->leader : t; memset(o, 0, sizeof(*o)); o->uid = 1000 + l->pid; o->euid = 2000 + l->pid; o->gid = 3000 + l->pid; o->egid = 4000 + l->pid;
  o->mm_id = t->vp ? t->vp->id : (l->vp ? l->vp->id : 0); o->files_id = 0xF0000 + l->pid; o->fs_id = 0xF8000 + l->pid; o->root_sb_id = 0x5B0000;
  o->utime_ns = 7000000ull + t->pid; o->stime_ns = 900ull + t->pid; return 0; }
#ifdef LKL_SMP
int lkl_external_task_get_identity_checked(void *h, lkl_u64 generation, struct lkl_et_identity *id)
{
    return generation == lkl_external_task_handle_generation(h) ?
        lkl_external_task_get_identity(h, id) : -3;
}

int lkl_external_task_get_ids_checked(void *h, lkl_u64 generation, struct lkl_et_ids *o)
{
    struct ltask *t = h;

    if (g_recycle_at_ids == t) {
        g_recycle_at_ids = NULL;
        t->generation++;
    }
    return generation == lkl_external_task_handle_generation(h) ?
        lkl_external_task_get_ids(h, o) : -3;
}
#endif
int lkl_external_task_clone(void *p, lkl_u64 fl, int sig, const char *name, void **out)
{ LINUX_CALL(); struct ltask *par = p; atomic_fetch_add(&c_l_clone, 1); CHECK_EQ(fl, 0); CHECK_EQ(sig, 17); if (par->owner != t_td) return -1;
  *out = ltask_new(par->pid); snprintf(((struct ltask *)*out)->comm, 16, "%s", name); return 0; }
int lkl_external_task_commit(void *h) { LINUX_CALL(); (void)h; return 0; }
int lkl_external_task_set_kthread(void *h) { LINUX_CALL(); ((struct ltask *)h)->kthread = 1; return 0; }
int lkl_external_task_rollback(void *h) { LINUX_CALL(); struct ltask *t = h; t->rolled_back = 1; return 0; }
int lkl_external_task_exit_commit(void *h, int status)
{ LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_exit_commit, 1); if (t->owner != t_td) return -1;
  t->state = 1; t->status = status; t->owner = NULL; if (t_bound == t) t_bound = NULL; return 0; }
int lkl_external_task_wait4(void *p, int pid, int options, struct lkl_et_wait_result *res)
{ LINUX_CALL(); struct ltask *par = p; atomic_fetch_add(&c_l_wait4, 1); (void)options; if (par->owner != t_td) return -1;
  int kids = 0; memset(res, 0, sizeof(*res));
  pthread_mutex_lock(&g_l_m);
  for (struct ltask *t = g_ltasks; t; t = t->next) if (t->ppid == par->pid && t->state != 2 && !t->released) {
      kids++;
      if (t->state == 1 && (pid <= 0 || pid == t->pid)) { t->released = 1; res->wait_status = t->status; pthread_mutex_unlock(&g_l_m);
          if (g_reap_fn) g_reap_fn(g_reap_cookie, t);          /* release_thread() in release_task */
          return t->pid; } }
  pthread_mutex_unlock(&g_l_m);
  return kids ? 0 : -10; }
static _Atomic int c_l_release_busy;
static _Atomic int g_dead_at_release;                       /* the next release: DEAD arrives first (between release_main's is_dead test and the call) */
int lkl_external_task_release(void *h) { if (atomic_exchange(&g_dead_at_release, 0)) { atomic_store(&g_dead, 1); DEAD_POINT(); } LINUX_CALL(); struct ltask *t = h; if (t->owner) { atomic_fetch_add(&c_l_release_busy, 1); return -16; }   /* still bound: EBUSY */
  atomic_fetch_add(&c_l_release, 1); t->state = 2; return 0; }
int lkl_host_wait_ms(lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)w; (void)v; usleep(ms * 1000); return 2; }
static _Atomic int g_dead_at_notifier;                      /* the next notifier call: DEAD arrives first (between the reaper's is_dead test and the call) */
int lkl_external_task_set_signal_notifier(void *h, void (*n)(void *), void *o)
{ if (atomic_exchange(&g_dead_at_notifier, 0)) { atomic_store(&g_dead, 1); DEAD_POINT(); } LINUX_CALL(); struct ltask *t = h; t->notifier_set = n != NULL; t->notifier = n; t->notifier_arg = o; return 0; }
static void (*g_exec_hook)(const char *path);
static _Atomic int c_umh_prepare, c_umh_exec_done; static _Atomic int g_umh_prepare_rc;
static const struct lkl_et_umh_ops *g_umh_ops; static _Atomic int g_umh_regs;
static _Atomic int g_umh_done_n; static int g_umh_rv[32]; static struct lkl_umh_req *g_umh_req[32];
int lkl_ext_user_umip_ldt(void *task) { (void)task; return 0; }
int lkl_ext_user_register_umh_ops(const struct lkl_et_umh_ops *ops) { g_umh_ops = ops; if (ops) atomic_fetch_add(&g_umh_regs, 1); return 0; }
long lkl_ext_user_exec(void *h, const char *path, const char *const argv[], const char *const envp[]);
long lkl_umh_exec(void *h, struct lkl_umh_req *req, const char *const argv[], const char *const envp[])
{                                                                                 /* the kernel's: pre-exec work + exec in the child's context, argv/envp NULL tolerated */
    static const char *const empty[] = { NULL };
    struct ltask *c = h; long x;
    LINUX_CALL(); atomic_fetch_add(&c_umh_prepare, 1);
    if (!t_bound || t_bound != c) return -22;                                       /* the child must be bound by this very thread */
    c->umh_exec = 1;
    x = atomic_load(&g_umh_prepare_rc);
    if (x == 0) x = lkl_ext_user_exec(h, req->path, argv ? argv : empty, envp ? envp : empty);
    c->umh_exec = 0; atomic_fetch_add(&c_umh_exec_done, 1);
    return x;
}
void lkl_umh_done(void *launcher, struct lkl_umh_req *req, int retval)
{ LINUX_CALL(); CHECK(t_bound != NULL && t_bound == launcher);                     /* the umh launcher is bound by the completing thread */
  int n = atomic_load(&g_umh_done_n); if (n < 32) { g_umh_rv[n] = retval; g_umh_req[n] = req; } atomic_fetch_add(&g_umh_done_n, 1); }
long lkl_ext_user_exec(void *h, const char *path, const char *const argv[], const char *const envp[])
{ LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_exec, 1); if (t->owner != t_td) return -1;
  CHECK(argv != NULL && envp != NULL);
  if (g_exec_hook) g_exec_hook(path);                        /* a request_module-style helper request from inside this exec (t_umh) */
  if (!strcmp(path, "/bin/missing") || !strcmp(path, "/sbin/missing")) return -2;
  if (!strcmp(path, "/bin/cantexec")) return -8;
  strncpy(t->comm, strrchr(path, '/') ? strrchr(path, '/') + 1 : path, 15);
  t->lc_pending = 1; t->lc_taken = 0; t->lc_action = 2;
  memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = 2; t->lc.regs.rip = 0x401000 + (unsigned long)t->pid; t->lc.regs.rsp = 0x7ffffffde000ull;
  t->lc.regs.rflags = 0x202 | 0x3000; t->lc.regs.rdi = 1; t->lc.regs.fs_base = 0; t->lc.regs.rax = 0;
  return 2; }
int lkl_ext_user_take_lifecycle(void *h, struct lkl_et_lifecycle *lc)
{ DEAD_POINT(); LINUX_CALL(); struct ltask *t = h; if (!t->lc_pending || t->lc_taken) return -11; *lc = t->lc; t->lc_taken = 1; return 0; }
int lkl_ext_user_lifecycle_started(void *h, int action)
{ DEAD_POINT(); LINUX_CALL(); struct ltask *t = h; ord('L'); if (!t->lc_pending || !t->lc_taken || t->lc_action != action) return -22;
  if (action == 2) { if (t->owner != t_td) return -1; t->started = 1; }
  if (action == 1) t->exited_ack = 1;
  if (action == 3 || action == 4) {                          /* commits the child; the child must be published and bound */
      struct ltask *c = t->lc.child;
      if (!c || !c->owner || !c->attached || !c->xstate_registered || !c->notifier_set) return -22;
      c->committed = 1; }
  t->lc_pending = 0; t->lc_taken = 0; return 0; }
int lkl_external_task_exec_detach(void *h) { LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_detach, 1); if (t->owner != t_td) return -1; if (!t->vfork_child) return -22; t->detached = 1; return 0; }
int lkl_external_task_exit_group(void *h, int st) { LINUX_CALL(); struct ltask *t = h; (void)st; atomic_fetch_add(&c_l_exit_group, 1); t->killed = 1; return 0; }
int lkl_ext_user_vfork_wait(void *h)
{ LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_vfork_wait, 1); if (t->owner != t_td || !t->vchild) return -1;
  for (int i = 0; i < 5000 && !t->vchild->detached && t->vchild->state != 1; i++) {
      int pri = lkl_vec_sleep_priority();                  /* a host sleep inside Linux, like host_wb_sleep */
      DEAD_POINT();
      if (t->kill_flag) return -4;                         /* -EINTR: Linux SIGKILLed the waiting parent */
      if (pri && (t_td->td_siglist[0] & 0x100)) lkl_vec_sleep_interrupted();
      usleep(1000);
  }
  return 0; }
static _Atomic int c_adopt;
static _Atomic int g_dead_at_adopt;                          /* the next adopt/bind of an orphan: DEAD arrives first (HALT while the orphan thread drives a task) */
int lkl_external_task_adopt_orphan(void *h)
{ if (atomic_exchange(&g_dead_at_adopt, 0)) { atomic_store(&g_dead, 1); DEAD_POINT(); } LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_adopt, 1); if (t->state == 1 && t->exited_ack) return -3; if (t_bound) return -16;
  t->owner = t_td; t_bound = t; return 0; }
void lkl_irq_lease_check_enable(_Bool on) { (void)on; }
void lkl_sched_stale_check_enable(_Bool on) { (void)on; }
void lkl_sched_stale_new_get(lkl_u64 *n, int *pid) { *n = 5; *pid = 321; }
/* raw time fast path kernel entry points (vec_fast.c): never reached while the fast table is not enabled */
int lkl_external_task_fast_bind(void *t, struct lkl_fast_bind *o) { (void)t; (void)o; return -11; }
int lkl_external_task_fast_recheck(void *t) { (void)t; return -11; }
int lkl_external_task_fast_ident(void *t, unsigned int nr, unsigned long long *r) { (void)t; (void)nr; (void)r; return 1; }   /* identity table: never reached while it is not enabled */
void lkl_external_ident_enable(int on) { (void)on; }
int lkl_external_task_fast_futex_wake(void *t, unsigned long a, unsigned long long *r) { (void)t; (void)a; (void)r; return 1; }
int lkl_external_task_fast_futex_wait(void *t, unsigned long a) { (void)t; (void)a; return 1; }
int lkl_external_task_fast_yield(void *t) { (void)t; return 1; }
int lkl_host_thread_runstate(void *td)
{
    (void)td;
#ifdef PROC_TEST_PF_EXIT_RACE
    return LKL_TARGET_TDS_RUNNING;
#else
    return 1;
#endif
}
int lkl_host_thread_wait(void *td, struct lkl_host_td_wait *o)
{
    (void)td;
    o->chan = 0x55; o->obj = 0x66; o->armed_tsc = 77; o->kind = 4; o->flags = 0;
    return 0;
}
int lkl_external_task_phase(void *t, unsigned long long *s) { (void)t; if (s) *s = 0; return 4; }          /* proc_core.c lkl_proc_ept_probe (profiler endpoint probe) */
void lkl_external_futex_fast_enable(int on) { (void)on; }
int lkl_external_futex_fast_supported(void) { return 1; }
void lkl_host_ram_stats(struct lkl_host_ram_stats *o) { o->alloc_ns = 11; o->max_ns = 5; o->calls = 3; o->slow = 1; }
void lkl_irq_lease_check_get(lkl_u64 *t, lkl_u64 *c, lkl_u64 *f, unsigned long *a) { *t = 7; *c = 3; *f = 4; *a = 0x1234; }
unsigned lkl_external_count_user_tasks(void)
{ unsigned n = 0; for (struct ltask *q = g_ltasks; q; q = q->next) if (q->state != 2 && !q->released && !q->kthread) n++; return n; }   /* PF_KTHREAD tasks (the launcher) are not user tasks */
int lkl_external_task_get_exe_path(void *h, char *buf, unsigned len)
{ LINUX_CALL(); struct ltask *t = h; int n = snprintf(buf, len, "/mock/exe/%d", t->pid); return n; }
int lkl_external_task_get_comm(void *h, char c[16]) { LINUX_CALL(); struct ltask *t = h; memcpy(c, t->comm, 16); return 0; }
int lkl_ext_user_ia32_task(void *h) { LINUX_CALL(); (void)h; return 0; }
unsigned long lkl_ext_user_vdso32_entry(void *h, unsigned int *cs32) { (void)h; (void)cs32; return 0; }
int lkl_ext_user_lifecycle_abort(void *h)
{ LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_abort, 1); if (!t->lc_pending || !t->lc_taken || t->owner != t_td) return -22;
  if (t->lc.child) { ((struct ltask *)t->lc.child)->rolled_back = 1; }
  t->lc_pending = 0; t->lc_taken = 0; return 0; }
int lkl_external_task_set_reap_notifier(void (*fn)(void *, void *), void *cookie) { g_reap_fn = fn; g_reap_cookie = cookie; return 0; }
int lkl_cpu_get(void) { atomic_fetch_add(&c_l_cpu_get, 1); t_cpu_held = 1; return 0; }
void lkl_cpu_put(void) { atomic_fetch_add(&c_l_cpu_put, 1); t_cpu_held = 0; }
int lkl_ext_user_attach_vmspace(void *h, void *vp)
{ LINUX_CALL(); struct ltask *t = h; atomic_fetch_add(&c_l_attach, 1); ord('A'); if (t->owner != t_td) return -1; t->attached = 1; t->vp = vp; ((struct lkl_vmproj *)vp)->attached = 1; return 0; }
static unsigned g_ldt_max_seen = 0xdead, g_ldt_cs_seen, g_ldt_ss_seen; static int g_ldt_regs;
int lkl_ext_user_register_cputime_ops(const struct lkl_et_cputime_ops *ops) { (void)ops; return 0; }
static const struct lkl_et_membarrier_ops *g_mb_ops; static int g_mb_regs;
static const struct lkl_et_cpu_ops *g_cpu_ops;
int lkl_ext_user_register_cpu_ops(const struct lkl_et_cpu_ops *ops) { g_cpu_ops = ops; return 0; }
int lkl_ext_user_register_membarrier_ops(const struct lkl_et_membarrier_ops *ops) { g_mb_ops = ops; g_mb_regs++; return 0; }
static const struct lkl_et_ldt_ops *g_ldt_ops;
int lkl_ext_user_register_ldt_ops(const struct lkl_et_ldt_ops *ops) {
    g_ldt_ops = ops; g_ldt_max_seen = ops->max_entries; g_ldt_cs_seen = ops->native_cs64;
    g_ldt_ss_seen = ops->native_ss64; g_ldt_regs++; return 0;
}
int lkl_ext_user_register_xstate_ops(void *h, const struct lkl_et_xstate_ops *ops, const struct lkl_native_thread *ctx)
{ LINUX_CALL(); struct ltask *t = h; static struct lkl_et_xstate def; ord('X'); if (t->owner != t_td) return -1; if (!t_cpu_held) return -16;
  memset(&def, 0, sizeof(def)); def.size = 832; def.xfeatures = 7;
  int r = ops->set(ctx, &def); if (r) return r;           /* the kernel installs the default image before publishing */
  t->xstate_registered = 1; return 0; }
long lkl_ext_user_syscall(void *h, struct lkl_vec_regs *r)
{ LINUX_CALL(); struct ltask *t = h; if (t->owner != t_td) return -1;
  switch (r->orig_rax) {
  case 39: r->rax = (unsigned long long)t->pid; return 0;
  case 200:                                                  /* blocks in 'Linux' like a host sleep until a Linux SIGKILL */
      atomic_fetch_add(&c_blocked, 1);
      { int eintr_once = 0;
      for (;;) {
          int pri = lkl_vec_sleep_priority();
          if (pri) atomic_fetch_add(&c_pri_catch, 1); else atomic_fetch_add(&c_pri_zero, 1);
          if (g_dead && t_dead_jb) longjmp(*t_dead_jb, 1);          /* the host sleep woke on DEAD and unwinds to the entry frame */
          if (t->kill_flag) return mock_exit_now(t, 9);
          if (pri && (t_td->td_siglist[0] & 0x100)) lkl_vec_sleep_interrupted();   /* _sleep returned EINTR */
          else if (!eintr_once && (((struct proc *)t_td->td_proc)->p_flag & 0x400)) { eintr_once = 1; lkl_vec_sleep_interrupted(); }   /* P_SINGLE_EXIT: thread_suspend_check(return_instead) */
          usleep(1000);
      } }
  case 201: t_td->td_siglist[0] |= 0x100; r->rax = 0; return 0;   /* a FreeBSD SIGKILL arrives while Linux runs the call */
  case 202: atomic_store(&g_dead, 1);                          /* DEAD fires while this exit is being completed: the lifecycle hook runs after it */
            /* fall through */
  case 60: case 231:
      t->state = 1; t->status = (int)(r->rdi & 0xff) << 8; t->lc_pending = 1; t->lc_taken = 0; t->lc_action = 1;
      memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = 1; t->lc.exit_code = (int)(r->rdi & 0xff); t->lc.pid = t->pid;
      if (t->vp && !t->shared_mm && !t->is_thread) t->vp->attached = 0;      /* mm teardown -> projection release */
      /* the task is EXITED but stays bound to this thread until the endpoint unbinds it (BlobBuild source review) */
      return 1;
  case 56: {                                                 /* clone: rdi = Linux clone flags */
      unsigned long long fl = r->rdi; int thr = (fl & 0x10000) != 0;
      struct ltask *c = ltask_new(thr ? -1 : t->pid);
      c->leader = thr ? (t->leader ? t->leader : t) : NULL; c->is_thread = thr; c->vfork_child = (fl & 0x4000) != 0; if (fl & 0x100) { c->shared_mm = 1; t->shared_mm = 1; } memcpy(c->comm, t->comm, sizeof(c->comm));
      t->lc_pending = 1; t->lc_taken = 0; t->lc_action = thr ? 3 : 4;
      memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = t->lc_action; t->lc.flags = (lkl_u32)fl; t->lc.pid = t->lc.tid = c->pid;
      t->lc.tls = 0x1234000ull + c->pid; t->lc.child = c;
      t->lc.regs.rip = 0x500000 + (unsigned long)c->pid; t->lc.regs.rsp = 0x7ffffff00000ull - 0x1000 * c->pid; t->lc.regs.rflags = 0x202;
      t->lc.regs.fs_base = t->lc.tls; t->lc.regs.rax = 0; t->lc.regs.rdi = 0x77;
      if (c->vfork_child) t->vchild = c;
      r->rax = (unsigned long long)c->pid;
      return t->lc_action; }
  case 250:                                                  /* killed by signal rdi */
      t->state = 1; t->status = (int)(r->rdi & 0x7f); t->lc_pending = 1; t->lc_taken = 0; t->lc_action = 1;
      memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = 1; t->lc.exit_signal = (int)(r->rdi & 0x7f); t->lc.flags = 1; t->lc.pid = t->pid;
      if (t->vp && !t->shared_mm && !t->is_thread) t->vp->attached = 0;
      return 1;
  case 59:                                                   /* execve: in-place exec of this task */
      if (t->vp && !t->shared_mm && !t->is_thread) t->vp->attached = 0;       /* old mm dropped: released unless shared */
      t->lc_pending = 1; t->lc_taken = 0; t->lc_action = 2;
      memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = 2; t->lc.flags = 1; t->lc.regs.rip = 0x600000 + (unsigned long)t->pid;
      t->lc.regs.rsp = 0x7ffffffbe000ull; t->lc.regs.rflags = 0x202; t->lc.regs.rdi = 7; strcpy(t->comm, "execd");
      return 2;
  default: r->rax = (unsigned long long)-38; return 0; }
}
long lkl_ext_user_resume(void *h, struct lkl_vec_regs *r)
{ LINUX_CALL(); struct ltask *t = h; (void)r; if (t->kill_flag && t->state == 0) return mock_exit_now(t, 9); return 0; }
long lkl_ext_user_fault(void *h, int s, int c, lkl_u64 a, lkl_u32 t, lkl_u32 e, struct lkl_vec_regs *r) { LINUX_CALL(); (void)h; (void)s; (void)c; (void)a; (void)t; (void)e; (void)r; return 0; }
long lkl_ext_user_segemu(void *h, const struct lkl_vec_segemu *q, struct lkl_vec_regs *r) { LINUX_CALL(); (void)h; (void)q; (void)r; return LKL_EXT_USER_SEGEMU_DECLINED; }
static int g_fault_kills;                                   /* nonzero: the next page fault is fatal with this Linux signal (like a SIGSEGV that kills the task) */
long lkl_ext_user_page_fault(void *h, lkl_u64 a, lkl_u32 e, struct lkl_vec_regs *r)
{ LINUX_CALL(); struct ltask *t = h; (void)a; (void)e; (void)r;
  if (!g_fault_kills) return 0;
  t->state = 1; t->status = g_fault_kills & 0x7f; t->lc_pending = 1; t->lc_taken = 0; t->lc_action = 1;
  memset(&t->lc, 0, sizeof(t->lc)); t->lc.action = 1; t->lc.exit_signal = g_fault_kills & 0x7f; t->lc.flags = 1; t->lc.pid = t->pid;
  if (t->vp && !t->shared_mm && !t->is_thread) t->vp->attached = 0;
  g_fault_kills = 0;
  return 1; }

/* ---------------------------------------------------------------------------------------- fixture */
static struct thread g_boot_td;
static void on_pid1_exit(const struct lkl_proc_pid1_exit *i) { g_pid1 = *i; g_pid1_calls++; }
static int g_vec_inc, g_vec_dec;
static void vec_inc(void) { g_vec_inc++; }
static void vec_dec(void) { g_vec_dec++; }

extern int proc_test_spares;
static void world_reset(void)
{
    proc_test_spares = 0;                                   /* parked children are the subject of t_prefork only: every other test counts fork1 per creation */
    atomic_store(&g_fork1_block, 0);
    g_order_n = 0; memset(g_order, 0, sizeof(g_order));
    c_vmx_recursed = c_vm_free = 0;
    c_fork1 = c_fork1_bad_parent = c_vmspace_exec = c_map_insert = c_sigaction = c_sched_add = c_thread_lock = c_unlock_spin = 0;
    c_proc_locks = c_exit1 = c_wait6 = c_fpuget = c_fpuset = c_mm_create = c_mm_destroy = c_stack_alloc = c_stack_free = c_forget = 0;
    c_thr_alloc = c_copy_thread = c_thread_link = c_sched_fork = c_tidhash = c_thr_exit = c_crhold = c_crfree = c_cred_set = c_sleep = c_wakeup = c_pause = 0;
    c_qsig = c_blocked = c_pri_catch = c_pri_zero = 0; c_detach = 0; c_l_abort = c_l_exit_group = c_l_cpu_get = c_l_cpu_put = c_l_vfork_wait = c_l_detach = 0;
    g_fail_thr_alloc = g_sleep_intr_req = 0; g_pid1_calls = 0; c_thread_single = 0; g_fail_thread_single = 0; g_reap_fn = NULL; g_reap_cookie = NULL;
#ifdef LKL_SMP
    g_recycle_at_signal = NULL;
#endif
    c_l_exec = c_l_clone = c_l_exit_commit = c_l_wait4 = c_l_release = c_l_bind = c_l_unbind = c_l_attach = 0;
    memset(g_sig_seen, 0, sizeof(g_sig_seen)); g_sig_bad = 0;
    g_fail_fork1 = g_fail_vmspace_exec = g_fail_sigaction_at = g_fail_bind = 0; g_vec_inc = g_vec_dec = 0;
    atomic_store(&g_pasid_limit, 0); atomic_store(&g_pasid_used, 0); atomic_store(&g_pool_leaked, 0); g_vm_pause_hook = NULL;
#ifdef PROC_RETRY_TEST_ONLY
    atomic_store(&g_retry_fork1_left, 0);
    atomic_store(&g_native_limit, 0); atomic_store(&g_native_reap_delay_us, 0); atomic_store(&g_native_live_peak, 0);
#endif
    g_xs_get_err = g_xs_set_err = 0;
    g_mprocs = NULL; g_ltasks = NULL; g_next_lpid = 1;
    g_recycled_newborn = NULL; g_recycle_newborn = 0;
    c_lookup_misses = 0;
    c_umh_prepare = c_umh_exec_done = 0; g_umh_prepare_rc = 0; g_umh_done_n = 0; g_umh_ops = NULL; g_exec_hook = NULL;
    memset(&g_kps, 0, sizeof(g_kps)); g_kps.ps_flag = 1;      /* kproc_create set PS_NOCLDWAIT */
    memset(&g_kproc, 0, sizeof(g_kproc)); g_kproc.p_sigacts = &g_kps;
}

static struct mproc *mproc_by_pid_l(int lpid)               /* endpoint process of a Linux pid: p_pid is the BSD pid */
{
    for (struct mproc *m = g_mprocs; m; m = m->next) {
        struct lkl_endpoint_probe { void *a; } *x = NULL; (void)x;
        if (1) {
            struct lkl_ktask *kt = m->t.td_emuldata;
            if (kt && kt->handle && ((struct ltask *)kt->handle)->pid == lpid) return m;
        }
    }
    return NULL;
}
static void user_cmd(struct mproc *m, int nr, unsigned long long a0, unsigned long long *res)
{
    pthread_mutex_lock(&m->m);
    while (!m->in_user) pthread_cond_wait(&m->c, &m->m);
    m->cmd_nr = nr; m->cmd_a0 = a0; m->cmd_done = 0; m->cmd = 1; pthread_cond_broadcast(&m->c);
    while (!m->cmd_done && !m->zombie && !m->tdone) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 20000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        if (pthread_cond_timedwait(&m->c, &m->m, &ts) && (m->zombie || m->tdone)) break; }
    if (res) *res = m->cmd_res;
    pthread_mutex_unlock(&m->m);
}
static void wait_reaped(unsigned want_live)
{
    for (int i = 0; i < 5000; i++) { struct lkl_proc_stats st; lkl_proc_stats_get(&st); if (st.live == want_live) return; usleep(1000); }
}

static void slow_creator_hook(void)
{
    struct mproc *c = g_mprocs;                             /* the child fork1 just made (newest) */
    struct lkl_proc_stats st;

    user_cmd(c, 231, 0, NULL);                              /* exit_group: the child dies at once ... */
    for (int i = 0; i < 5000; i++) { lkl_proc_stats_get(&st); if (st.live == 1) break; usleep(1000); }
    usleep(100 * 1000);                                     /* ... and its record is reaped and freed (orphan drain) before the creator runs on */
}

static struct lkl_proc_cfg g_cfg;
static void fixture_up(void)
{
    world_reset();
    CHECK_EQ(lkl_proc_init(&g_cfg), 0);
}

static void *g_census_td;
static int mock_rq_cpu(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *o)
{
    if (cpu >= 3)
        return -1;
    memset(o, 0, sizeof(*o));
    o->cur_pri = 700 + cpu;
    o->bits = pri == 740 ? 1ull << (740 & 63) : 0;
    o->cur = cpu == 1 ? (unsigned long long)(unsigned long)g_census_td : 0xffffee0000000000ull + cpu;
    o->outstanding = cpu == 2 ? (unsigned long long)(unsigned long)g_census_td : 0;
    return 0;
}
static int mock_td_sched(void *td, struct lkl_host_td_sched *o)
{
    memset(o, 0, sizeof(*o));
    o->pri = 740;
    o->slice = 3;
    return td == g_census_td ? 0 : -1;
}
static void t_init_and_start(void)
{
    struct mproc *init;
    struct lkl_proc_stats st;
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { "A=B", NULL };
    int lerr = 0;
    fixture_up();
    CHECK_EQ(g_kps.ps_flag & 1, 0);                         /* kproc PS_NOCLDWAIT cleared so zombies reach the reaper */
    CHECK_EQ(lkl_proc_init(&g_cfg), LKL_EALREADY);
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    CHECK_EQ(lerr, 0);
    lkl_proc_stats_get(&st);
    CHECK_EQ(st.fork1_calls, 1); CHECK_EQ(st.fork1_wrong_parent, 0); CHECK_EQ(c_fork1, 1); CHECK_EQ(c_fork1_bad_parent, 0);
    CHECK_EQ(st.endpoints_created, 1); CHECK_EQ(st.endpoints_started, 1); CHECK_EQ(st.live, 1);
    CHECK_EQ(g_vec_inc, 1);
    {   /* the stranded-endpoint watch's sampler: the one live endpoint, its native thread resolved by tdfind, the host wait record attached, the cursor wrapped */
        static struct lkl_ept_stall_sample ss[LKL_EPT_STALL_CAP];
        lkl_u32 cur = 0, got = lkl_proc_stall_sample(&cur, ss, LKL_EPT_STALL_CAP);

        CHECK_EQ(got, 1); CHECK_EQ(cur, 0);
        CHECK(ss[0].ntid != 0 && ss[0].have_wait == 1 && ss[0].wait_kind == 4 && ss[0].wait_chan == 0x55 && ss[0].wait_obj == 0x66 && ss[0].wait_tsc == 77);
        CHECK_EQ(ss[0].phase, 4); CHECK(ss[0].comm[0] != 0);
    }
    CHECK_EQ(c_l_clone, 2);                                 /* the launcher and the usermode-helper launcher */
    { struct ltask *lt; int found = 0, umh = 0;             /* ... both kernel threads to userspace (systemd never signals them) */
      for (lt = g_ltasks; lt; lt = lt->next) {
          if (strcmp(lt->comm, "lkl-launcher") == 0) { found++; CHECK_EQ(lt->kthread, 1); }
          if (strcmp(lt->comm, "lkl-umh") == 0) { umh++; CHECK_EQ(lt->kthread, 1); } }
      CHECK_EQ(found, 1); CHECK_EQ(umh, 1); }
    CHECK(g_umh_ops != NULL && g_umh_ops->launch != NULL);   /* the kernel hands helpers to the core once PID 1 runs */
    CHECK_EQ(c_l_exec, 1);
    init = g_mprocs;
    {   /* the CPU census of a stranded report: CPU 1 runs our init endpoint (probed), CPU 2 was chosen for it, CPU 0 runs something that is not ours; no model hook = nothing */
        static struct lkl_ept_census_cpu cc[LKL_HOST_RQ_CPUS];
        lkl_u32 n;

        g_census_td = &init->t;
        CHECK_EQ(lkl_proc_cpu_census(740, cc, LKL_HOST_RQ_CPUS), 0);
        lkl_host_rq_cpu_read = mock_rq_cpu;
        lkl_host_td_sched_read = mock_td_sched;
        n = lkl_proc_cpu_census(740, cc, LKL_HOST_RQ_CPUS);
        CHECK_EQ(n, 3);
        CHECK_EQ(cc[0].cpu, 0); CHECK_EQ(cc[0].occ_pid, 0); CHECK_EQ(cc[0].sel_pid, 0); CHECK_EQ(cc[0].have_occ_probe, 0);
        CHECK_EQ(cc[1].cpu, 1); CHECK_EQ(cc[1].rq.cur_pri, 701);
        CHECK(cc[1].occ_pid != 0 && cc[1].occ_ntid != 0 && cc[1].occ_comm[0] != 0 && cc[1].have_occ_probe == 1 && cc[1].occ.slice == 3 && cc[1].occ.pri == 740);
        CHECK_EQ(cc[1].sel_pid, 0);
        CHECK(cc[2].sel_pid != 0 && cc[2].sel_ntid == cc[1].occ_ntid && cc[2].occ_pid == 0);
        CHECK_EQ(cc[2].rq.bits, 1ull << (740 & 63));
        n = lkl_proc_cpu_census(740, cc, 2);                    /* the caller's capacity bounds it */
        CHECK_EQ(n, 2);
        lkl_host_rq_cpu_read = NULL;
        lkl_host_td_sched_read = NULL;
    }
    CHECK(init != NULL);
    CHECK(init->p.p_sysent == &g_linux_vec);
    CHECK_EQ(g_tdstate_at_sched, 2);                        /* TDS_CAN_RUN set under thread_lock before sched_add */
    CHECK_EQ(init->t.td_state, 2);                          /* TDS_CAN_RUN */
    CHECK(c_thread_lock == 1 && c_unlock_spin == 1 && c_sched_add == 1);
    CHECK(init->p.p_emuldata != NULL);
    CHECK(init->t.td_emuldata != NULL &&
          ((struct lkl_ktask *)init->t.td_emuldata)->native.td == &init->t);
    CHECK(strcmp(init->p.p_comm, "init") == 0);
    CHECK_EQ(c_vmspace_exec, 1); CHECK_EQ(g_vmx.min, 0x1000); CHECK_EQ(g_vmx.max, 0x800000000000ull);
    CHECK_EQ(c_map_insert, 1);
    CHECK(g_ins.obj == NULL && g_ins.off == 0 && g_ins.start == 0x1000 && g_ins.end == 0x00007ffffffff000ull);
    CHECK_EQ(g_ins.prot, 0); CHECK_EQ(g_ins.max, 0); CHECK_EQ(g_ins.cow, 0);   /* NONE/NONE placeholder, never MAP_NOFAULT */
    CHECK_EQ(c_sigaction, 124);                             /* 123 once on kproc, SIGCHLD once on child */
    CHECK_EQ(g_sig_bad, 0); CHECK_EQ(g_sig_seen[9], 0); CHECK_EQ(g_sig_seen[17], 0); CHECK_EQ(g_sig_seen[1], 1); CHECK_EQ(g_sig_seen[126], 1);
    CHECK_EQ(g_sig_seen[20], 1);
    for (int sig = 1; sig <= 126; sig++)
        CHECK_EQ((init->ps.caught[sig / 32] >> (sig % 32)) & 1u, sig != 9 && sig != 17);
    CHECK_EQ(init->t.td_sigmask[0] | init->t.td_sigmask[1] | init->t.td_sigmask[2] | init->t.td_sigmask[3], 0);
    CHECK_EQ(c_mm_create, 1); CHECK_EQ(c_l_attach, 1);
    CHECK(g_reap_fn != NULL);                               /* the reap notifier is registered at init */
    CHECK_EQ(c_crhold, 1); CHECK_EQ(c_cred_set, 1); CHECK(init->cred == (void *)0xC0DE);     /* BOOT credentials applied before the first run */
    CHECK_EQ(c_l_cpu_get, 1); CHECK_EQ(c_l_cpu_put, 1);                                       /* xstate registration holds the CPU lease */
    CHECK_EQ(c_fpuset, 1);                                  /* default image installed through the registered ops */
    /* kproc signals are prepared before fork1; the child catches SIGCHLD after inheriting the rest. */
    CHECK(strstr(g_order, "H") != NULL);
    CHECK(strcmp(g_order, "SHE(I)VAXL") == 0);
    /* the first trapframe: everything set, nothing from the stale 0xcc frame */
    struct trapframe *tf = &init->tf;
    CHECK_EQ(tf->tf_cs, 0x43); CHECK_EQ(tf->tf_ss, 0x3b); CHECK_EQ(tf->tf_ds, 0x3b); CHECK_EQ(tf->tf_es, 0x3b);
    CHECK_EQ(tf->tf_fs, 0x43); CHECK_EQ(tf->tf_gs, 0x4b); CHECK_EQ(tf->tf_flags, 1);
    CHECK_EQ(tf->tf_rip, 0x401000 + 1); CHECK_EQ(tf->tf_rsp, 0x7ffffffde000ull);
    CHECK_EQ(tf->tf_rflags, 0x202);                         /* IOPL from Linux dropped */
    CHECK_EQ(tf->tf_rdi, 1); CHECK_EQ(tf->tf_rax, 0); CHECK_EQ(tf->tf_trapno, 0); CHECK_EQ(tf->tf_err, 0); CHECK_EQ(tf->tf_addr, 0);
    CHECK_EQ(tf->tf_rbx, 0); CHECK_EQ(tf->tf_r15, 0);
    CHECK(init->pcb.pcb_flags & 1);
    CHECK_EQ(init->pcb.pcb_fsbase, 0);
    /* user mode: getpid through fetch + dispatch + Linux */
    unsigned long long r = 0;
    user_cmd(init, 39, 0, &r);
    CHECK_EQ(r, 1);                                         /* Linux pid 1 */
    struct lkl_vec_stats vs; lkl_vec_stats_get(&vs); CHECK(vs.syscalls >= 1);

    /* exit PID 1 (the mock treats exit_group like any task: EXIT lifecycle) */
    user_cmd(init, 231, 7, NULL);
    wait_reaped(0);
    lkl_proc_stats_get(&st);
    CHECK_EQ(st.exits, 1); CHECK_EQ(st.reaped, 1); CHECK_EQ(st.live, 0); CHECK_EQ(g_vec_dec, 1);
    CHECK_EQ(c_exit1, 1); CHECK_EQ(c_stack_free, 1); CHECK_EQ(c_stack_alloc, 1); CHECK_EQ(c_forget, 1);
    CHECK_EQ(c_mm_destroy, 1);
    CHECK(init->t.td_emuldata == NULL);
    CHECK_EQ(g_pid1_calls, 1); CHECK_EQ(g_pid1.orderly, 1); CHECK_EQ(g_pid1.exit_code, 7); CHECK_EQ(g_pid1.exit_signal, 0); CHECK_EQ(st.pid1_exits, 1);
    CHECK_EQ(c_l_unbind >= 1, 1);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(c_crfree, 1);
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);
}

static void t_spawn_wait_exit(void)
{
    struct lkl_proc_stats st, st0;
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    int lerr;
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);

    char abuf[] = "/bin/hello\0--x\0", ebuf[] = "K=V\0";
    struct lkl_ctl_spawn_args a; memset(&a, 0, sizeof(a));
    a.size = sizeof(a); a.path = "/bin/hello"; a.argv_buf = abuf; a.argv_len = sizeof(abuf) - 1; a.argc = 2; a.envp_buf = ebuf; a.envp_len = sizeof(ebuf) - 1; a.envc = 1;
    lkl_proc_stats_get(&st0);
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    CHECK(a.out_pid > 1); CHECK_EQ(a.out_linux_errno, 0);
    lkl_proc_stats_get(&st);
    CHECK_EQ(st.fork1_calls, st0.fork1_calls + 1); CHECK_EQ(st.spawn_ok, 1); CHECK_EQ(st.live, 2);
    CHECK_EQ(st.fork1_wrong_parent, 0); CHECK_EQ(c_fork1_bad_parent, 0);
    struct mproc *child = mproc_by_pid_l(a.out_pid);
    CHECK(child != NULL);
    CHECK(child && strcmp(child->p.p_comm, "hello") == 0);
    unsigned long long r = 0;
    if (child) user_cmd(child, 39, 0, &r);
    CHECK_EQ(r, (unsigned long long)a.out_pid);
    /* the parent of the BSD child is the kproc (the simulator only forks from kproc threads; counters prove it) */

    /* WAIT: nothing exited yet -> WNOHANG says no event */
    struct lkl_ctl_wait_args w; memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = a.out_pid; w.options = 1;
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, 0); CHECK_EQ(w.out_linux_errno, 0);
    /* exit with status 3: the lkl-handle kthread reaps the zombie by itself (nobody has called WAIT), releases the handle after the
     * reap notification, and the status waits in the exit table; the blocking wait then returns it from the table */
    int rel0 = c_l_release, w40 = c_l_wait4;
    if (child) user_cmd(child, 231, 3, NULL);
    for (int i = 0; i < 2000 && c_l_release == rel0; i++) usleep(1000);
    CHECK_EQ(c_l_release, rel0 + 1); CHECK(c_l_wait4 > w40);
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = a.out_pid; w.options = 0;
    CHECK_EQ(lkl_proc_wait(0, &w), 0);
    CHECK_EQ(w.out_pid, a.out_pid); CHECK_EQ(w.out_status, 3 << 8); CHECK_EQ(w.out_linux_errno, 0);
    wait_reaped(1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 1); CHECK_EQ(st.exits, 1); CHECK_EQ(st.reaped, 1);
    /* waiting for a pid that does not exist / nobody left: ECHILD (Linux errno 10) */
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = a.out_pid; w.options = 0;
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, -1); CHECK_EQ(w.out_linux_errno, 10);

    /* a second spawn, exit and reap through WAIT(any) */
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/second"; a.argv_buf = abuf; a.argv_len = 11; a.argc = 1; a.envp_buf = ebuf; a.envp_len = 0; a.envc = 0;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    struct mproc *c2 = mproc_by_pid_l(a.out_pid);
    if (c2) user_cmd(c2, 60, 0, NULL);
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = -1;
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, a.out_pid); CHECK_EQ(w.out_status, 0);
    wait_reaped(1);
    /* init exits last */
    struct mproc *init = g_mprocs; while (init->next) init = init->next;
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 0); CHECK_EQ(st.exits, 3); CHECK_EQ(st.reaped, 3);
    CHECK_EQ(g_vec_inc, 3); CHECK_EQ(g_vec_dec, 3);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

static struct mproc *mp_by_lpid_wait(int lpid);
/* LKL_BOOT_F_TRACE producers in core/proc: SPAWN records the image path, a Linux fork records parent/child, EXIT records the wait status */
static void t_trace_proc(void)
{
    static struct lkl_trace_event ring[64];
    struct lkl_trace_event ev[64];
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    char abuf[] = "/bin/hello\0--x\0", ebuf[] = "K=V\0";
    struct lkl_ctl_spawn_args a;
    struct mproc *child, *kid;
    lkl_u64 next, lost;
    unsigned long long r = 0;
    unsigned n;
    int lerr, init_pid, forked = 0;

    memset(ring, 0, sizeof(ring));
    lkl_vec_trace_start(ring, 64);
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a); a.path = "/bin/hello"; a.argv_buf = abuf; a.argv_len = sizeof(abuf) - 1; a.argc = 2; a.envp_buf = ebuf; a.envp_len = sizeof(ebuf) - 1; a.envc = 1;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    child = mproc_by_pid_l(a.out_pid);
    CHECK(child != NULL);
    init_pid = 1;
    /* a Linux fork from the spawned process */
    if (child) user_cmd(child, 56, 0, &r);
    kid = mp_by_lpid_wait((int)r);
    forked = kid != NULL;
    CHECK(forked);
    if (kid) user_cmd(kid, 231, 3, NULL);                    /* the child exits with status 3 */
    if (child) user_cmd(child, 231, 0, NULL);
    for (int i = 0; i < 4000; i++) { n = lkl_vec_trace_read(0, ev, 64, &next, &lost, NULL); if (n >= 4) break; usleep(1000); }
    n = lkl_vec_trace_read(0, ev, 64, &next, &lost, NULL);
    CHECK(n >= 5);
    CHECK_EQ(ev[0].type, LKL_TRACE_EXEC); CHECK_EQ(ev[0].pid, a.out_pid); CHECK_EQ(ev[0].path_len, 10); CHECK(!memcmp(ev[0].path, "/bin/hello", 10));
    int saw_fork = 0, saw_exit3 = 0, saw_exit0 = 0;
    for (unsigned i = 1; i < n; i++) {
        if (ev[i].type == LKL_TRACE_FORK) { saw_fork = 1; CHECK_EQ(ev[i].pid, a.out_pid); CHECK_EQ(ev[i].value, (long long)r); }
        if (ev[i].type == LKL_TRACE_EXIT && ev[i].value == (3 << 8)) { saw_exit3 = 1; CHECK_EQ(ev[i].pid, (int)r); CHECK_EQ(ev[i].flags, 0); }
        if (ev[i].type == LKL_TRACE_EXIT && ev[i].value == 0 && ev[i].pid == a.out_pid) saw_exit0 = 1;
    }
    CHECK(saw_fork); CHECK(saw_exit3); CHECK(saw_exit0);
    (void)init_pid;
    /* execve: the EXEC record carries the path the Linux side reports for the new image (not guest memory), written only on success */
    lkl_vec_trace_start(ring, 64);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/second"; a.argv_buf = abuf; a.argv_len = 11; a.argc = 1; a.envp_buf = ebuf; a.envp_len = 0; a.envc = 0;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    {
        struct mproc *c2 = mproc_by_pid_l(a.out_pid), *c3, *c4;
        char want[64];

        user_cmd(c2, 59, 0, NULL);                                             /* execve in place */
        snprintf(want, sizeof(want), "/mock/exe/%d", a.out_pid);
        n = lkl_vec_trace_read(0, ev, 64, &next, &lost, NULL);
        int saw_exec = 0;
        for (unsigned i = 0; i < n; i++)
            if (ev[i].type == LKL_TRACE_EXEC && ev[i].path_len == strlen(want) && !memcmp(ev[i].path, want, strlen(want))) saw_exec = 1;
        CHECK(saw_exec);
        /* a native fault that kills the task: FAULT (signal, address, Linux trap 14) precedes its EXIT */
        lkl_vec_trace_start(ring, 64);
        g_fault_kills = 11;
        user_cmd(c2, 9999, 0xdeadb000ull, NULL);                               /* the fault itself kills the task (EXIT action from the fault entry) */
        for (int i = 0; i < 4000; i++) { n = lkl_vec_trace_read(0, ev, 64, &next, &lost, NULL); if (n >= 2) break; usleep(1000); }
        CHECK(n >= 2);
        if (n >= 2) {
            CHECK_EQ(ev[0].type, LKL_TRACE_FAULT); CHECK_EQ(ev[0].value, 11); CHECK_EQ(ev[0].aux, 0xdeadb000ll); CHECK_EQ(ev[0].nr, 14);
            CHECK_EQ(ev[0].pid, a.out_pid);
            CHECK_EQ(ev[1].type, LKL_TRACE_EXIT); CHECK_EQ(ev[1].value, 11 | 0x80);        /* core-dumped wait status */
        }
        /* a fault followed by a syscall is not blamed for a later signal; a signal without any fault is no FAULT either */
        lkl_vec_trace_start(ring, 64);
        memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/third"; a.argv_buf = abuf; a.argv_len = 11; a.argc = 1; a.envp_buf = ebuf; a.envp_len = 0; a.envc = 0;
        CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
        c3 = mproc_by_pid_l(a.out_pid);
        user_cmd(c3, 9999, 0x1000, NULL); user_cmd(c3, 39, 0, NULL); user_cmd(c3, 250, 11, NULL);
        CHECK_EQ(a.out_pid > 0, 1);
        memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/fourth"; a.argv_buf = abuf; a.argv_len = 11; a.argc = 1; a.envp_buf = ebuf; a.envp_len = 0; a.envc = 0;
        CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
        c4 = mproc_by_pid_l(a.out_pid);
        user_cmd(c4, 250, 11, NULL);
        for (int i = 0; i < 4000; i++) { n = lkl_vec_trace_read(0, ev, 64, &next, &lost, NULL); int ex = 0; for (unsigned j = 0; j < n; j++) ex += ev[j].type == LKL_TRACE_EXIT; if (ex >= 2) break; usleep(1000); }
        for (unsigned i = 0; i < n; i++) CHECK(ev[i].type != LKL_TRACE_FAULT);
    }
    struct mproc *init = g_mprocs; while (init->next) init = init->next;
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK(lkl_vec_trace_stop() == ring);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

/* Zombies of the launcher are reaped as they appear; WAIT serves FIFO / by pid from the exit table; the table keeps the newest 256. */
static void t_exit_table(void)
{
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    char abuf[] = "/bin/x\0", ebuf[] = "\0";
    struct lkl_ctl_spawn_args a;
    struct lkl_ctl_wait_args w;
    int lerr, pids[300], n = 270, i, rel0;

    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    rel0 = c_l_release;
    for (i = 0; i < n; i++) {
        memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/x"; a.argv_buf = abuf; a.argv_len = 7; a.argc = 1; a.envp_buf = ebuf; a.envp_len = 0; a.envc = 0;
        CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
        pids[i] = a.out_pid;
        struct mproc *c = mproc_by_pid_l(a.out_pid);
        if (c) user_cmd(c, 231, (i % 100) + 1, NULL);                            /* exit status i%100+1; nobody waits */
        /* One child at a time: the launcher queues exits in the order it reaps them (proc_spawn.c exit queue), which is the real completion order, so concurrent exits would
         * legitimately come back from WAIT(any) in any order.  Wait for this child's release before the next spawn: the FIFO proof then holds under any load. */
        for (int k = 0; k < 4000 && c_l_release < rel0 + i + 1; k++) usleep(500);
    }
    for (int k = 0; k < 8000 && c_l_release < rel0 + n; k++) usleep(1000);
    CHECK_EQ(c_l_release, rel0 + n);                                              /* every zombie was reaped without a single WAIT */
    /* a specific pid still in the table, then FIFO through the rest, then the dropped ones are gone for good */
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = pids[100];
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, pids[100]); CHECK_EQ(w.out_status, ((100 % 100) + 1) << 8);
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = pids[100];
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, -1); CHECK_EQ(w.out_linux_errno, 10);   /* consumed once */
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = pids[3];
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, -1); CHECK_EQ(w.out_linux_errno, 10);   /* older than the newest 256: dropped */
    for (i = n - 256; i < n; i++) {                                                /* WAIT(any): oldest first */
        if (i == 100) continue;
        memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = -1;
        CHECK_EQ(lkl_proc_wait(0, &w), 0);
        if (w.out_pid != pids[i] || w.out_status != (((i % 100) + 1) << 8)) { CHECK_EQ(w.out_pid, pids[i]); CHECK_EQ(w.out_status, ((i % 100) + 1) << 8); break; }
    }
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = -1; w.options = 1;
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_pid, -1); CHECK_EQ(w.out_linux_errno, 10);   /* nothing left, no children */
    wait_reaped(1);
    struct mproc *init = g_mprocs; while (init->next) init = init->next;
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

static void t_spawn_failures(void)
{
    struct lkl_proc_stats st;
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    char abuf[] = "x\0"; int lerr;
    struct lkl_ctl_spawn_args a;
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    int forks = c_fork1;

    /* exec ENOENT: Linux errno returned, NO FreeBSD process, task retired in Linux */
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/missing"; a.argv_buf = abuf; a.argv_len = 2; a.argc = 1;
    int exitc = c_l_exit_commit, rel = c_l_release, sched = c_sched_add;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    CHECK_EQ(a.out_pid, 0); CHECK_EQ(a.out_linux_errno, 2);
    CHECK_EQ(c_fork1, forks); CHECK_EQ(c_sched_add, sched);
    CHECK_EQ(c_l_exit_commit, exitc + 1); CHECK_EQ(c_l_release, rel + 1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.spawn_exec_failed, 1); CHECK_EQ(st.endpoints_created, 1);
    /* another exec failure (ENOEXEC 8): same */
    a.path = "/bin/cantexec"; CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0); CHECK_EQ(a.out_linux_errno, 8); CHECK_EQ(c_fork1, forks);

    /* bad arguments */
    a.path = NULL; CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_EINVAL);
    a.path = "/bin/x"; a.argv_buf = "ab"; a.argv_len = 2; a.argc = 1;                      /* unterminated */
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_EINVAL);
    a.argv_buf = abuf; a.argv_len = 2; a.argc = 2;                                          /* more strings than bytes */
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_EINVAL);
    a.argc = 0; a.argv_len = 0; a.argv_buf = NULL; a.path = ""; CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_EINVAL);
    CHECK_EQ(c_fork1, forks);
    /* user-pointer path: copyinstr; a faulting pointer is EFAULT */
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = NULL; CHECK_EQ(lkl_proc_spawn(0, &a), LKL_EINVAL);

    /* fork1 failure (EAGAIN): the Linux task is retired, error reported, nothing live */
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.path = "/bin/ok"; a.argv_buf = abuf; a.argv_len = 2; a.argc = 1;
    g_fail_fork1 = 35; exitc = c_l_exit_commit;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 35);
    g_fail_fork1 = 0;
    CHECK_EQ(c_l_exit_commit, exitc + 1);
    lkl_proc_stats_get(&st); CHECK(st.spawn_failed >= 1); CHECK_EQ(st.live, 1); CHECK_EQ(st.endpoints_failed, 1);

    /* failure inside the child (vmspace_exec): child exits, creator sees the errno, reaper frees it */
    g_fail_vmspace_exec = 12; exitc = c_l_exit_commit; int st_free0 = c_stack_free;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 12);
    g_fail_vmspace_exec = 0;
    wait_reaped(1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 1); CHECK_EQ(st.endpoints_failed, 2);
    CHECK_EQ(c_l_exit_commit, exitc + 1);
    CHECK(c_stack_free > st_free0);
    /* A child-side SIGCHLD setup failure still rolls back the endpoint. */
    g_fail_sigaction_at = 20;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 22);
    g_fail_sigaction_at = 0;
    wait_reaped(1);
    CHECK_EQ(g_vec_inc, g_vec_dec + 1);                     /* only init still counted */

    {   /* LKL_PROC_STEPS (default off; -DLKL_PROC_STEPS=1 builds the counters): every step of an endpoint creation that can refuse is named with its errno and the live counts.
         * With the knob off the same failures leave every counter zero. */
        struct lkl_proc_steps sa, sb;
#define STEP_CASE(setup, clear, rc, id, errno_, lastid, procs) do { \
        lkl_proc_steps_get(&sa); setup; CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), rc); clear; wait_reaped(1); lkl_proc_steps_get(&sb); \
        if (LKL_TARGET_PROC_STEPS) { \
            CHECK_EQ(sb.fail[id], sa.fail[id] + 1); CHECK_EQ(sb.last_err[id], errno_); CHECK_EQ(sb.last.step, (lkl_u32)(lastid)); CHECK_EQ(sb.last.err, (lkl_u32)(errno_)); \
            CHECK_EQ(sb.last.live_proc, (lkl_u32)(procs)); CHECK(sb.last.live_stacks >= 1); CHECK_EQ(sb.last.nkthread, 7u); CHECK_EQ(sb.last.nobject, 11u); CHECK(sb.last.tsc != 0); \
            CHECK_EQ(sb.asked_proc, sa.asked_proc + 1); \
        } else { CHECK_EQ(sb.fail[id], 0u); CHECK_EQ(sb.last.step, 0u); CHECK_EQ(sb.asked_proc, 0u); } } while (0)
        /* last step / live processes at the moment of the failure: a creator-side refusal happens with only init alive, a child-side one with the forked child counted too */
        STEP_CASE(atomic_store(&t_fail_mem_size, sizeof(struct lkl_eproc)), (void)0, LKL_ENOMEM, PS_EP_PR, 12, PS_EP_PR, 1);        /* the process record */
        STEP_CASE(atomic_store(&t_fail_mem_size, sizeof(struct lkl_endpoint)), (void)0, LKL_ENOMEM, PS_EP_REC, 12, PS_EP_REC, 1);    /* the endpoint record */
        STEP_CASE(atomic_store(&t_fail_sem, 1), (void)0, LKL_ENOMEM, PS_EP_SEM, 12, PS_EP_SEM, 1);                                    /* the done semaphore */
        STEP_CASE(atomic_store(&t_fail_stack, 1), (void)0, LKL_ENOMEM, PS_EP_STACK, 12, PS_EP_STACK, 1);                              /* the LKL task stack */
        STEP_CASE(g_fail_fork1 = 12, g_fail_fork1 = 0, 12, PS_FORK1, 12, PS_FORK1, 1);                                                /* fork1 itself, ENOMEM */
        if (LKL_TARGET_PROC_STEPS) {                                                                                                   /* fork1 is timed, a failing one too */
            CHECK(sb.fork1_n >= sa.fork1_n + 1); CHECK(sb.fork1_fail_max != 0); CHECK(sb.fork1_max >= sb.fork1_fail_max);
        }
        STEP_CASE(g_fail_vmspace_exec = 12, g_fail_vmspace_exec = 0, 12, PS_VM_EXEC, 12, PS_VM, 2);                                   /* the child's vmspace_exec: named, then reported as PS_VM */
        if (LKL_TARGET_PROC_STEPS)
            CHECK_EQ(sb.fail[PS_VM], sa.fail[PS_VM] + 1);
        STEP_CASE(g_fail_sigaction_at = 20, g_fail_sigaction_at = 0, 22, PS_SIGNALS, 22, PS_SIGNALS, 2);                              /* the child's SIGCHLD setup */
#undef STEP_CASE
    }

#if LKL_CORE_TEST
    {   /* forced creation failures of a new process (LKL_CTL_TEST_PROCFAIL): FORK1 refused (4: FORK_CREATE belongs to guest forks, t_fork) and a
         * failure AFTER the bind (PROC_PUBLISH = 6: unbind + exit1) must both report ENOMEM, retire the Linux task and leave nothing live */
        lkl_u32 left = 0; lkl_u64 hits[8];
        int exitc2 = c_l_exit_commit;

        CHECK_EQ(lkl_proc_test_procfail(5, 1, &left, hits, 8), 0);
        CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_ENOMEM);
        CHECK_EQ(lkl_proc_test_procfail(5, 0, &left, hits, 8), 0); CHECK_EQ(left, 0); CHECK_EQ(hits[5], 1);
        CHECK_EQ(c_l_exit_commit, exitc2 + 1);
        CHECK_EQ(lkl_proc_test_procfail(6, 1, &left, hits, 8), 0);
        CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_ENOMEM);
        CHECK_EQ(lkl_proc_test_procfail(6, 0, &left, hits, 8), 0); CHECK_EQ(left, 0); CHECK_EQ(hits[6], 1);
        wait_reaped(1);
        lkl_proc_stats_get(&st); CHECK_EQ(st.live, 1);
        CHECK_EQ(g_vec_inc, g_vec_dec + 1);
    }
#endif

    /* R5 guard: if the spawn thread were not in the kproc, fork1 is refused and counted */
    g_kproc_override = &g_other_proc; forks = c_fork1;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_EPERM);
    g_kproc_override = NULL;
    lkl_proc_stats_get(&st); CHECK_EQ(st.fork1_wrong_parent, 1); CHECK_EQ(c_fork1, forks); CHECK_EQ(st.live, 1);

    /* healthy again */
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0); CHECK(a.out_pid > 1);
    CHECK_EQ(lkl_proc_fini(), LKL_EBUSY);                   /* live endpoints: unload/fini refused */
    struct mproc *c = mproc_by_pid_l(a.out_pid); if (c) user_cmd(c, 231, 0, NULL);
    struct lkl_ctl_wait_args w; memset(&w, 0, sizeof(w)); w.pid = -1; lkl_proc_wait(0, &w);
    struct mproc *init = g_mprocs; while (init->next) init = init->next;
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free);
}

static void *fini_call(void *arg)
{
    int *result = arg;
    *result = lkl_proc_fini();
    return NULL;
}

static void t_concurrent_fini(void)
{
    pthread_t first;
    int result = -1;

    world_reset();
    CHECK_EQ(lkl_proc_init(&g_cfg), 0);
    pthread_mutex_lock(&fini_join_lock);
    fini_join_hold = 1; fini_join_entered = fini_join_release = 0;
    pthread_mutex_unlock(&fini_join_lock);
    CHECK_EQ(pthread_create(&first, NULL, fini_call, &result), 0);
    pthread_mutex_lock(&fini_join_lock);
    while (!fini_join_entered)
        pthread_cond_wait(&fini_join_changed, &fini_join_lock);
    pthread_mutex_unlock(&fini_join_lock);
    CHECK_EQ(lkl_proc_fini(), LKL_EBUSY);
    pthread_mutex_lock(&fini_join_lock);
    fini_join_release = 1;
    pthread_cond_broadcast(&fini_join_changed);
    pthread_mutex_unlock(&fini_join_lock);
    CHECK_EQ(pthread_join(first, NULL), 0);
    CHECK_EQ(result, 0);
    CHECK_EQ(g_mem_out, 0);
    CHECK_EQ(g_kthreads_live, 0);
    fini_join_hold = 0;
}

static void t_guard_and_unsupported(void)
{
    struct lkl_ctl_spawn_args a; struct lkl_ctl_wait_args w;
    /* a loader that left an import NULL must make init fail, never jump to address 0 */
    world_reset();
    { void *save = lkl_core_imports.thread_single; lkl_core_imports.thread_single = NULL;
      CHECK_EQ(lkl_proc_init(&g_cfg), LKL_ENOSYS); CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);
      lkl_core_imports.thread_single = save; }
    { void *save = lkl_core_imports.pmap_enter; lkl_core_imports.pmap_enter = NULL;
      CHECK_EQ(lkl_proc_init(&g_cfg), LKL_ENOSYS); lkl_core_imports.pmap_enter = save; }
    CHECK_EQ(lkl_proc_init(&g_cfg), 0);
    g_fail_sigaction_at = 40;
    { const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL }; int lerr = 0;
      CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 22); }
    g_fail_sigaction_at = 0;
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);
    fixture_up();
    CHECK_EQ(lkl_proc_fini(), 0);
    /* operations before init / after fini */
    memset(&a, 0, sizeof(a)); CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), LKL_ENXIO);
    memset(&w, 0, sizeof(w)); CHECK_EQ(lkl_proc_wait(0, &w), LKL_ENXIO);
    CHECK_EQ(lkl_endpoint_create((void *)1, (void *)1, 2, NULL, "x", NULL), LKL_ENXIO);
    CHECK_EQ(g_mem_out, 0);
}

/* ---- K3/K4 --------------------------------------------------------------------------------------------- */
struct ucmd { struct mproc *m; int nr; unsigned long long a0, res; pthread_t th; };
static void *ucmd_main(void *p) { struct ucmd *u = p; user_cmd(u->m, u->nr, u->a0, &u->res); return NULL; }
static void ucmd_start(struct ucmd *u, struct mproc *m, int nr, unsigned long long a0) { u->m = m; u->nr = nr; u->a0 = a0; u->res = 0; pthread_create(&u->th, NULL, ucmd_main, u); }
static void ucmd_join(struct ucmd *u) { pthread_join(u->th, NULL); }
static struct mproc *start_init(void)
{
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL }; int lerr;
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    return g_mprocs;
}
static struct mproc *mp_by_lpid_wait(int lpid)
{ for (int i = 0; i < 2000; i++) { struct mproc *m = mproc_by_pid_l(lpid); if (m) return m; usleep(1000); } return NULL; }
static void exit_all_and_fini(void)
{
    CHECK_EQ(c_vmx_recursed, 0);                                 /* every vmspace_exec found TDP_EXECVMSPC clear (INVARIANTS kernels assert it) */
    CHECK(c_vm_free > 0 && c_vm_free <= c_vmspace_exec);         /* and the old vmspace was dropped (it leaked before) */
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy);
    CHECK_EQ(g_vec_inc, g_vec_dec);
}

/* the creation observer (lkl_host_born_hook): called twice per new endpoint thread (stage 0 with cookie 0, stage 1 with the cookie stage 0 returned), for a process main thread (fork1 path) and a clone thread */
static _Atomic int g_born_n[3][2], g_born_bad_cookie;
static void *_Atomic g_born_creator[3], *_Atomic g_born_child[3];
static unsigned long long born_rec(int path, void *creator, void *child, unsigned long long cookie)
{
    int stage = cookie != 0;

    if (path < 1 || path > 2 || (stage && cookie != 0xB0B0000ull + (unsigned)path))
        atomic_fetch_add(&g_born_bad_cookie, 1);
    else {
        atomic_fetch_add(&g_born_n[path][stage], 1);
        g_born_creator[path] = creator;
        g_born_child[path] = child;
    }
    return stage ? 0 : 0xB0B0000ull + (unsigned)path;
}

/* The PS5 BOOT affinity hook (lkl_host_cpu_hook): once per new endpoint thread, with the NEW thread's td and no name, after the scheduler was told (a clone thread:
 * after tidhash_add) and before the thread can run */
static _Atomic int g_cpu_n[3], g_cpu_bad, g_cpu_tidhash_at_thread;
static void *_Atomic g_cpu_td[3];
static int cpu_rec(int role, void *td, const char *name)
{
    if (role < LKL_CPU_ROLE_FORK1 || role > LKL_CPU_ROLE_THREAD || name != NULL)
        atomic_fetch_add(&g_cpu_bad, 1);
    else {
        atomic_fetch_add(&g_cpu_n[role], 1);
        g_cpu_td[role] = td;
        if (role == LKL_CPU_ROLE_THREAD)
            g_cpu_tidhash_at_thread = (int)c_tidhash;
    }
    return 0;
}

static void t_threads(void)
{
    struct lkl_proc_stats st;
    struct mproc *init;
    lkl_host_born_hook = born_rec;
    lkl_host_cpu_hook = cpu_rec;
    init = start_init();
    unsigned long long r = 0;
    int base_order = g_order_n;
    g_order_n = 0; memset(g_order, 0, sizeof(g_order)); (void)base_order;

    /* clone(CLONE_VM|CLONE_THREAD...): NEW_THREAD */
    user_cmd(init, 56, 0x10100, &r);
    int tid = (int)r;
    CHECK(tid > 1);
    struct mproc *th = mp_by_lpid_wait(tid);
    CHECK(th != NULL);
    CHECK_EQ(g_born_n[LKL_BORN_FORK1][0], 1); CHECK_EQ(g_born_n[LKL_BORN_FORK1][1], 1);                          /* init's main thread (fork1 child), reported twice with the cookie round trip */
    CHECK_EQ(g_born_n[LKL_BORN_THREAD][0], 1); CHECK_EQ(g_born_n[LKL_BORN_THREAD][1], 1); CHECK_EQ(g_born_bad_cookie, 0);
    CHECK(g_born_child[LKL_BORN_FORK1] == (void *)&init->t);                                                      /* the child is the process's first thread, the creator a kproc thread (not init's) */
    CHECK(g_born_creator[LKL_BORN_FORK1] != NULL && g_born_creator[LKL_BORN_FORK1] != (void *)&init->t);
    CHECK(g_born_creator[LKL_BORN_THREAD] == (void *)&init->t);                                                    /* a clone thread's creator is the creating guest thread */
    CHECK(th && g_born_child[LKL_BORN_THREAD] == (void *)&th->t);
    lkl_host_born_hook = NULL;
    CHECK_EQ(g_cpu_n[LKL_CPU_ROLE_FORK1], 1); CHECK_EQ(g_cpu_n[LKL_CPU_ROLE_THREAD], 1); CHECK_EQ(g_cpu_bad, 0);               /* one verify call per new endpoint thread ... */
    CHECK(g_cpu_td[LKL_CPU_ROLE_FORK1] == (void *)&init->t && th && g_cpu_td[LKL_CPU_ROLE_THREAD] == (void *)&th->t);        /* ... with the NEW thread's td */
    CHECK_EQ(g_cpu_tidhash_at_thread, 1);                                                                                       /* a clone thread: after tidhash_add, the scheduler already told */
    lkl_host_cpu_hook = NULL;
    CHECK_EQ(c_thr_alloc, 1); CHECK_EQ(c_copy_thread, 1); CHECK_EQ(c_thread_link, 1); CHECK_EQ(c_sched_fork, 1); CHECK_EQ(c_tidhash, 1);
    CHECK_EQ(init->p.p_numthreads, 2); CHECK(init->p.p_flag & 0x80);
    CHECK(th && th->t.td_proc == &init->p);
    CHECK(th && strcmp(th->t.td_name, "init") == 0);
    CHECK(th && th->t.td_zero_pad[0] == 0 && th->t.td_zero_pad[23] == 0);          /* startzero..endzero cleared */
    CHECK(th && th->t.td_rb_list == 0 && th->t.td_rbp_list == 0 && th->t.td_rb_inact == 0);
    CHECK_EQ(c_fork1, 1);                                                          /* no fork1 for a thread */
    CHECK_EQ(c_vmspace_exec, 1); CHECK_EQ(c_mm_create, 1);                         /* the process vmspace and projector are shared */
    CHECK(strstr(g_order, "cyHlft") != NULL);                                      /* thread_create sequence, then first run */
    CHECK(strstr(g_order, "cyHlftAXL") != NULL);                                   /* bound + attached + xstate + committed before it ran */
    CHECK_EQ(c_l_attach, 2); CHECK_EQ(c_l_cpu_get, 2);
    CHECK_EQ(c_crhold, 1); CHECK_EQ(c_cred_set, 1);                                // threads share the process credentials
    struct ltask *lt = (struct ltask *)((struct lkl_ktask *)th->t.td_emuldata)->handle;
    CHECK(lt->committed && lt->owner != NULL && lt->is_thread);
    CHECK_EQ(th->tf.tf_rip, 0x500000 + (unsigned)tid); CHECK_EQ(th->tf.tf_rdi, 0x77); CHECK_EQ(th->tf.tf_rax, 0);
    CHECK_EQ(th->pcb.pcb_fsbase, 0x1234000 + (unsigned)tid);                       /* CLONE_SETTLS value from lifecycle.tls via regs.fs_base */
    CHECK_EQ(th->tf.tf_cs, 0x43); CHECK(th->pcb.pcb_flags & 1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.threads_created, 1); CHECK_EQ(st.live, 1); CHECK_EQ(st.endpoints_started, 2);
    unsigned long long x = 0;
    if (th) user_cmd(th, 39, 0, &x);
    CHECK_EQ(x, (unsigned long long)tid);                                          /* the thread runs Linux syscalls as its own task */
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);

    /* the thread exits: its BSD thread leaves, the process stays */
    if (th) user_cmd(th, 60, 0, NULL);
    for (int i = 0; i < 2000 && init->p.p_numthreads != 1; i++) usleep(1000);
    CHECK_EQ(init->p.p_numthreads, 1); CHECK_EQ(c_thr_exit, 1); CHECK_EQ(c_exit1, 0);
    lkl_proc_stats_get(&st); CHECK_EQ(st.thread_exits, 1); CHECK_EQ(st.exits, 0); CHECK_EQ(st.live, 1);
    CHECK(lt->owner == NULL);                                                      /* explicitly unbound after EXIT */
    CHECK_EQ(c_stack_free, 1);
    CHECK(th && th->t.td_emuldata == NULL);
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);

    /* thread creation failures: kern_thr_alloc, and bind in the new thread (LKL_PROC_STEPS: each is named, with its errno and the live counts) */
    struct lkl_proc_steps ts0, ts1, ts2;
    lkl_proc_steps_get(&ts0);
    g_fail_thr_alloc = 11;
    user_cmd(init, 56, 0x10100, &r);
    g_fail_thr_alloc = 0;
    CHECK_EQ(c_l_abort, 1);                                                        /* the child is rolled back and the parent's record aborted */
    CHECK_EQ(r, (unsigned long long)-12);
    lkl_proc_stats_get(&st); CHECK_EQ(st.thread_failed, 1);
    CHECK_EQ(init->p.p_numthreads, 1);
    lkl_proc_steps_get(&ts1);
    g_fail_bind = 16;
    user_cmd(init, 56, 0x10100, &r);
    g_fail_bind = 0;
    CHECK_EQ(r, (unsigned long long)-12);
    lkl_proc_stats_get(&st); CHECK_EQ(st.thread_failed, 2);
    lkl_proc_steps_get(&ts2);
    if (LKL_TARGET_PROC_STEPS) {
        CHECK_EQ(ts1.asked_thread, ts0.asked_thread + 1); CHECK_EQ(ts2.asked_thread, ts0.asked_thread + 2);
        CHECK_EQ(ts1.fail[PS_THR_ALLOC], ts0.fail[PS_THR_ALLOC] + 1); CHECK_EQ(ts1.last_err[PS_THR_ALLOC], 11);       /* kern_thr_alloc refused with 11 */
        CHECK_EQ(ts1.last.step, (lkl_u32)PS_THR_ALLOC); CHECK_EQ(ts1.last.err, 11u); CHECK_EQ(ts1.last.live_proc, 1u); CHECK_EQ(ts1.last.nkthread, 7u);
        CHECK(ts1.last.tsc != 0);
        CHECK_EQ(ts2.fail[PS_BIND], ts1.fail[PS_BIND] + 1); CHECK_EQ(ts2.last.step, (lkl_u32)PS_BIND);                /* the new thread's bind failed */
        CHECK_EQ(ts2.fail[PS_THR_ALLOC], ts1.fail[PS_THR_ALLOC]);                                                     /* and did not count as an allocation failure */
    } else {
        CHECK_EQ(ts2.asked_thread, 0u); CHECK_EQ(ts2.fail[PS_THR_ALLOC], 0u); CHECK_EQ(ts2.last.step, 0u);            /* knob off: nothing is counted */
    }
    for (int i = 0; i < 2000 && init->p.p_numthreads != 1; i++) usleep(1000);
    CHECK_EQ(init->p.p_numthreads, 1); CHECK_EQ(c_thr_exit, 2);                    /* the half-made thread left through kern_thr_exit */
    int rb = 0; for (struct ltask *q = g_ltasks; q; q = q->next) rb += q->rolled_back;
    CHECK_EQ(rb, 2);
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);

#if LKL_CORE_TEST
    {   /* Forced creation failures (LKL_CTL_TEST_PROCFAIL steps, proc_inject_hit): each must fail the clone with ENOMEM, abort the lifecycle record,
         * leave no thread behind, and keep the process working (the VM proof of the same steps: threads under memory exhaustion killed the core). */
        static const unsigned steps[] = { 1 /* THREAD_ALLOC */, 2 /* THREAD_START */, 3 /* THREAD_PUBLISH */ };
        unsigned long long thread_failed0, aborts0 = c_l_abort;
        lkl_u32 left = 0;
        lkl_u64 hits[8];

        lkl_proc_stats_get(&st); thread_failed0 = st.thread_failed;
        for (unsigned k = 0; k < 3; k++) {
            CHECK_EQ(lkl_proc_test_procfail(steps[k], 2, &left, hits, 8), 0);
            for (int n = 0; n < 2; n++) {
                user_cmd(init, 56, 0x10100, &r);
                CHECK_EQ(r, (unsigned long long)-12);
            }
            CHECK_EQ(lkl_proc_test_procfail(steps[k], 0, &left, hits, 8), 0);
            CHECK_EQ(left, 0); CHECK_EQ(hits[steps[k]], 2);
            for (int i = 0; i < 2000 && init->p.p_numthreads != 1; i++) usleep(1000);
            CHECK_EQ(init->p.p_numthreads, 1);
            user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);
        }
        lkl_proc_stats_get(&st);
        CHECK_EQ(st.thread_failed, thread_failed0 + 6); CHECK_EQ((unsigned long long)c_l_abort, aborts0 + 6);
        CHECK_EQ(lkl_proc_test_procfail(8, 1, &left, hits, 8), LKL_EINVAL);
    }
#endif

    {   /* A thread that Linux autoreaps while it is still starting (pthread_create of an empty function exits at once): the reap notice arrives before the
         * creator returned.  The handle must already be registered then, or nothing is queued and it leaks for ever (the TASK_DEAD zombies of the
         * ep_storm thread burst).  The thread is bound, so the first release attempt is EBUSY and parks; its own exit (unbind event) lets it go. */
        int rel0 = c_l_release;
        unsigned long long thread_exits0;

        lkl_proc_stats_get(&st); thread_exits0 = st.thread_exits;
        atomic_store(&g_reap_in_commit, 1);
        user_cmd(init, 56, 0x10100, &r);
        CHECK(atomic_load(&g_reap_in_commit) == 0);                                // the hook fired
        tid = (int)r; th = mp_by_lpid_wait(tid);
        CHECK(th != NULL);
        if (th) user_cmd(th, 60, 0, NULL);
        for (int i = 0; i < 2000 && init->p.p_numthreads != 1; i++) usleep(1000);
        for (int i = 0; i < 4000 && c_l_release == rel0; i++) usleep(1000);
        CHECK_EQ(c_l_release, rel0 + 1);                                           // released after its endpoint unbound (not leaked)
        lkl_proc_stats_get(&st); CHECK_EQ(st.thread_exits, thread_exits0 + 1);
    }

    /* a thread outliving the leader: leader thread exits first, the process ends with the LAST thread */
    user_cmd(init, 56, 0x10100, &r);
    tid = (int)r; th = mp_by_lpid_wait(tid);
    user_cmd(init, 60, 0, NULL);
    for (int i = 0; i < 2000 && init->p.p_numthreads != 1; i++) usleep(1000);
    CHECK_EQ(c_exit1, 0); CHECK_EQ(init->zombie, 0);
    CHECK_EQ(g_pid1_calls, 1);                                                     /* PID 1 (the leader task) exited: the core is told */
    if (th) user_cmd(th, 60, 0, NULL);
    wait_reaped(0);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 0); CHECK_EQ(c_exit1, 1); CHECK_EQ(st.thread_exits, 3); CHECK_EQ(st.exits, 1);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy);
}

/* The creator of a guest fork wakes from its wait for the child's report BEFORE the fork path posted (a spurious return of the host semaphore).  It must wait on:
 * with the early return acted on it read pr->forked == 0, freed pr and the endpoint while do_fork still forked with them (UAF, then the reaper freed pr again:
 * the 14.4 K5 panic).  Success and refused-fork variants; the host allocator accounting (g_mem_out) and stale-object counter catch any second free. */
/* LKL_PRI_CEILING: the bind wait of the start frames (the process main thread and a clone thread) lends the thread a priority; the frame ends it before the thread returns to user mode */
static void t_start_frames_end_lend(void)
{
    struct mproc *init;
    unsigned long long r = 0;

    init = start_init();
    lkl_host_pri_hook = pri_leave_hook; atomic_store(&g_pri_flag_bind, 1); atomic_store(&g_pri_leave_n, 0); atomic_store(&g_pri_leave_bad, 0);
    user_cmd(init, 56, 0x10100, &r);
    atomic_store(&g_pri_flag_bind, 0);
    CHECK(atomic_load(&g_pri_leave_n) >= 1); CHECK_EQ(atomic_load(&g_pri_leave_bad), 0);
    lkl_host_pri_hook = NULL;
    for (int i = 0; i < 2000 && init->p.p_numthreads != 2; i++) usleep(1000);
    { struct mproc *th0 = mp_by_lpid_wait((int)r); if (th0) user_cmd(th0, 60, 0, NULL); }
    user_cmd(init, 60, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
}

static void t_creator_early_wake(void)
{
    struct mproc *init = start_init();
#if LKL_CORE_TEST
    unsigned long long r = 0;
    lkl_u32 left = 0; lkl_u64 hits[8];
    int w0 = c_early_wakes;

    atomic_store(&g_early_wake_next, 1);
    user_cmd(init, 56, 0, &r);
    CHECK_EQ(c_early_wakes, w0 + 1);                        /* the injected wake happened */
    int cp = (int)r;
    struct mproc *c = mp_by_lpid_wait(cp);
    CHECK(cp > 1 && c != NULL);                             /* and the fork still completed normally */
    if (c) user_cmd(c, 231, 0, NULL);
    wait_reaped(1);

    CHECK_EQ(lkl_proc_test_procfail(5, 1, &left, hits, 8), 0);
    atomic_store(&g_early_wake_next, 1);
    user_cmd(init, 56, 0, &r);                              /* FORK1 refused: the creator frees pr, exactly once, after the verdict */
    CHECK_EQ(c_early_wakes, w0 + 2);
    CHECK(r >= (unsigned long long)-4095);                  /* an errno: the parent saw the failure */
    CHECK_EQ(lkl_proc_test_procfail(5, 0, &left, hits, 8), 0); CHECK_EQ(left, 0); CHECK(hits[5] >= 1);
    CHECK_EQ(c_stale_obj, 0);
    {   /* the child exits and its pr is reaped + freed BEFORE the creator looks at anything (K5: a failing service): the creator must not touch pr (ASAN: a
         * read of the freed record was the 14.4 double free) and the fork still reports the child */
        int sl = c_slow_creators;

        atomic_store(&g_slow_creator_next, 1);
        user_cmd(init, 56, 0, &r);
        CHECK_EQ(c_slow_creators, sl + 1);
        CHECK(r > 1 && r < (unsigned long long)-4095);
        CHECK_EQ(c_stale_obj, 0);
        wait_reaped(1);
    }
#endif
    user_cmd(init, 231, 0, NULL);
    exit_all_and_fini();
}

static void t_fork(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init();
    unsigned long long r = 0, x = 0;
#if LKL_CORE_TEST
    {   /* a guest fork whose native endpoint creation is refused (FORK_CREATE = 4): the child is rolled back (lifecycle abort), the parent sees ENOMEM and goes on */
        lkl_u32 left = 0; lkl_u64 hits[8];
        unsigned long long aborts0 = c_l_abort;

        CHECK_EQ(lkl_proc_test_procfail(4, 2, &left, hits, 8), 0);
        for (int n = 0; n < 2; n++) { user_cmd(init, 56, 0, &r); CHECK_EQ(r, (unsigned long long)-12); }
        CHECK_EQ(lkl_proc_test_procfail(4, 0, &left, hits, 8), 0); CHECK_EQ(left, 0); CHECK_EQ(hits[4], 2);
        CHECK_EQ((unsigned long long)c_l_abort, aborts0 + 2);
        user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);
    }
#endif

    /* plain fork */
    user_cmd(init, 56, 0, &r);
    int cpid = (int)r;
    struct mproc *c = mp_by_lpid_wait(cpid);
    CHECK(cpid > 1 && c != NULL);
    lkl_proc_stats_get(&st); CHECK_EQ(st.forks, 1); CHECK_EQ(st.live, 2); CHECK_EQ(st.endpoints_started, 2); CHECK_EQ(c_fork1, 2); CHECK_EQ(c_fork1_bad_parent, 0);
    CHECK(c && c->p.p_emuldata != init->p.p_emuldata);                             /* own process record */
    CHECK(c && strcmp(c->p.p_comm, "init") == 0);                                  /* inherited name */
    CHECK_EQ(c_vmspace_exec, 2); CHECK_EQ(c_mm_create, 2); CHECK_EQ(c_cred_set, 2); CHECK_EQ(c_l_attach, 2);
    struct ltask *lc_ = c ? (struct ltask *)((struct lkl_ktask *)c->t.td_emuldata)->handle : NULL;
    CHECK(lc_ && lc_->committed && lc_->owner && lc_->attached && !lc_->is_thread);
    CHECK(c && c->tf.tf_rip == 0x500000 + (unsigned)cpid && c->tf.tf_rax == 0);
    if (c) user_cmd(c, 39, 0, &x);
    CHECK_EQ(x, (unsigned long long)cpid);
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);

    /* the child exits; its Linux parent is the endpoint (init), not the launcher: the BSD side is reaped, the handle is
     * released when Linux reaps it (reap notification) */
    int rel0 = c_l_release;
    void *h = lc_ ? (void *)lc_ : NULL;
    if (c) user_cmd(c, 231, 5, NULL);
    wait_reaped(1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 1); CHECK_EQ(st.reaped, 1);
    CHECK_EQ(c_l_release, rel0);                                                   /* still held: Linux has not reaped it */
    g_reap_fn(g_reap_cookie, h);                                                   /* the kernel's reap notification (release_task) */
    for (int i = 0; i < 2000 && c_l_release == rel0; i++) usleep(1000);
    CHECK_EQ(c_l_release, rel0 + 1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.handles_released, 1);
    lkl_proc_note_reaped(h);                                                       /* unknown now: ignored, no double release */
    lkl_proc_note_reaped((void *)0x1234);
    usleep(20000); CHECK_EQ(c_l_release, rel0 + 1);

    /* CLONE_VM child: its own vmspace + a SECOND projector; exit detaches it explicitly (the Linux mm lives on) */
    user_cmd(init, 56, 0x100, &r);
    cpid = (int)r; c = mp_by_lpid_wait(cpid);
    CHECK(c != NULL); CHECK_EQ(c_mm_create, 3);
    CHECK_EQ(c_vmspace_exec, 3);
    int det0 = c_detach;
    if (c) user_cmd(c, 231, 0, NULL);
    wait_reaped(1);
    CHECK_EQ(c_detach, det0 + 1); CHECK_EQ(c_mm_destroy, 2);

    /* fork failure paths: fork1 refused -> -ENOMEM to the parent, child task rolled back, parent still runs */
    g_fail_fork1 = 35;
    user_cmd(init, 56, 0, &r);
    g_fail_fork1 = 0;
    CHECK_EQ(r, (unsigned long long)-12);
    lkl_proc_stats_get(&st); CHECK_EQ(st.fork_failed, 1 + (LKL_CORE_TEST ? 2 : 0));
    int rb = 0; for (struct ltask *q = g_ltasks; q; q = q->next) rb += q->rolled_back;
    CHECK_EQ(rb, 1 + (LKL_CORE_TEST ? 2 : 0));
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);

    /* vfork (CLONE_VFORK|CLONE_VM): the parent parks in Linux until the child execs */
    struct ucmd vf; ucmd_start(&vf, init, 56, 0x4100);
    for (int i = 0; i < 5000; i++) { lkl_proc_stats_get(&st); if (st.live == 2 && st.endpoints_started == 4) break; usleep(1000); }
    CHECK_EQ(st.live, 2);
    struct ltask *vc = NULL; for (struct ltask *q = g_ltasks; q; q = q->next) if (q->vfork_child) vc = q;
    CHECK(vc != NULL);
    usleep(30000);
    CHECK_EQ(vf.res, 0);                                                           /* parent has not returned yet */
    struct mproc *vcm = vc ? mp_by_lpid_wait(vc->pid) : NULL;
    int vsp0 = c_vmspace_exec, det1 = c_detach;
    if (vcm) user_cmd(vcm, 59, 0, NULL);                                           /* the child's execve: EXEC_IMAGE_READY */
    ucmd_join(&vf);
    CHECK(vc && vf.res == (unsigned long long)vc->pid);                            /* vfork returns the child pid once released */
    CHECK_EQ(c_l_vfork_wait, 1); CHECK_EQ(c_l_detach, 1);
    CHECK_EQ(c_vmspace_exec, vsp0 + 1);                                            /* in-place reset: new vmspace + placeholder */
    CHECK_EQ(c_detach, det1 + 1);                                                  /* old (shared mm) projector detached before destroy */
    lkl_proc_stats_get(&st); CHECK_EQ(st.vforks, 1); CHECK_EQ(st.execs, 1); CHECK_EQ(st.exec_failed, 0);
    CHECK(vcm && vcm->tf.tf_rip == 0x600000 + (unsigned)vc->pid && vcm->tf.tf_rsp == 0x7ffffffbe000ull && vcm->tf.tf_rdi == 7);
    CHECK(vcm && vcm->p.p_pid == vcm->pid);                                        /* same BSD process */
    CHECK(vc && vc->vp != NULL && vc->vp->attached);                               /* new projector attached */
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);
    if (vcm) user_cmd(vcm, 39, 0, &x);
    if (vc) CHECK_EQ(x, (unsigned long long)vc->pid);
    if (vcm) user_cmd(vcm, 231, 0, NULL);

    user_cmd(init, 231, 0, NULL);
    exit_all_and_fini();
}

/* Pre-forked children (docs/PS5_DISK_STALL.md): with fork1 asleep (no host pages) creations still succeed while children are parked, the pool refills when fork1 returns, and fini disposes every
 * parked child (made to exit, reaped by lkl-reap) so the kproc keeps none. */
static unsigned parked_now(void) { unsigned n; proc_lock(); n = proc_g.nspare; proc_unlock(); return n; }
static void t_prefork(void)
{
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    struct lkl_proc_stats st;
    unsigned long long r1 = 0, r2 = 0;
    struct mproc *init, *c1, *c2, *q;
    int lerr, c0, live = 0, unreaped = 0;

    world_reset();
    proc_test_spares = 2;
    CHECK_EQ(lkl_proc_init(&g_cfg), 0);
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);   /* the first creation: no spare yet (the kproc catches signals in it), then lkl-fork parks two */
    init = mproc_by_pid_l(1);                                           /* not g_mprocs: lkl-fork may have parked children since */
    CHECK(init != NULL);
    for (int i = 0; i < 5000 && parked_now() != 2; i++) usleep(1000);
    CHECK_EQ(parked_now(), 2); CHECK_EQ(c_fork1, 3);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 1);                      /* parked children are not live processes */

    atomic_store(&g_fork1_block, 1);                                    /* the famine starts */
    c0 = c_fork1;
    user_cmd(init, 56, 0, &r1);                                         /* a guest fork each: served by a parked child, fork1 is asleep */
    user_cmd(init, 56, 0, &r2);
    CHECK((long long)r1 > 1 && (long long)r2 > 1);
    c1 = mp_by_lpid_wait((int)r1); c2 = mp_by_lpid_wait((int)r2);
    CHECK(c1 != NULL && c2 != NULL);
    CHECK(c_fork1 <= c0 + 2);                                           /* only the refill attempts reached fork1 (blocked), the creations did not */
    CHECK_EQ(proc_g.spare_hit, 2);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 3); CHECK_EQ(st.endpoints_started, 3);
    atomic_store(&g_fork1_block, 0);                                    /* the famine ends: lkl-fork parks two again */
    for (int i = 0; i < 5000 && parked_now() != 2; i++) usleep(1000);
    CHECK_EQ(parked_now(), 2);
    if (c1) user_cmd(c1, 231, 0, NULL);
    if (c2) user_cmd(c2, 231, 0, NULL);
    wait_reaped(1);
    {   /* the parked ones: fini closes parking, disposes them and refuses until lkl-reap has freed their zombies */
        int e = -1;

        if (init) user_cmd(init, 231, 0, NULL);
        for (int i = 0; i < 5000 && (e = lkl_proc_fini()) != 0; i++) usleep(1000);
        CHECK_EQ(e, 0);
    }
    CHECK_EQ(proc_g.nstray, 0); CHECK_EQ(proc_g.nspare, 0);
    CHECK(proc_g.spare_disposed >= 2);
    for (q = g_mprocs; q; q = q->next) { live += !q->is_thread; unreaped += !q->is_thread && !q->reaped; }
    CHECK_EQ(unreaped, 0);                                              /* every child the kproc made, parked ones included, is gone */
    (void)live;
}

static void t_exec(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init();
    unsigned long long r = 0, x = 0;

    /* single-thread in-place exec */
    int sp = c_vmspace_exec, mm = c_mm_create;
    user_cmd(init, 59, 0, &r);
    lkl_proc_stats_get(&st); CHECK_EQ(st.execs, 1);
    CHECK_EQ(c_vmspace_exec, sp + 1); CHECK_EQ(c_mm_create, mm + 1); CHECK_EQ(c_mm_destroy, 1);
    CHECK_EQ(init->p.p_pid, init->pid); CHECK(init->t.td_emuldata != NULL);
    CHECK_EQ(init->tf.tf_rip, 0x600001); CHECK_EQ(init->tf.tf_rsp, 0x7ffffffbe000ull); CHECK_EQ(init->tf.tf_rdi, 7);
    CHECK_EQ(init->tf.tf_cs, 0x43);
    CHECK(init->pcb.pcb_flags & 1);                                                // full iret return to the new image
    CHECK_EQ(c_fork1, 1);
    CHECK(strcmp(init->p.p_comm, "execd") == 0);                                   /* p_comm follows the Linux comm */
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);
    CHECK_EQ(c_l_detach, 1);                                                       /* non-vfork task: exec_detach is attempted, EINVAL ignored */

    /* multi-thread exec: waits for the sibling to leave before touching the vmspace */
    user_cmd(init, 56, 0x10100, &r);
    struct mproc *th = mp_by_lpid_wait((int)r);
    CHECK(th != NULL);
    struct ucmd ex; sp = c_vmspace_exec;
    ucmd_start(&ex, init, 59, 0);
    usleep(150000);
    CHECK_EQ(c_vmspace_exec, sp);                                                  /* still waiting for the sibling */
    if (th) user_cmd(th, 60, 0, NULL);
    ucmd_join(&ex);
    CHECK_EQ(c_vmspace_exec, sp + 1); CHECK_EQ(init->p.p_numthreads, 1);
    CHECK_EQ(c_thread_single, 2); CHECK_EQ(init->p.p_flag & 0x80, 0);              /* thread_single(SINGLE_EXIT) unthreaded the process */
    lkl_proc_stats_get(&st); CHECK_EQ(st.execs, 2);
    user_cmd(init, 39, 0, &x); CHECK_EQ(x, 1);

    /* thread_single refused (someone else is single-threading): the process is killed in Linux, nothing touched */
    g_fail_thread_single = 1; sp = c_vmspace_exec;
    user_cmd(init, 59, 0, &r);
    g_fail_thread_single = 0;
    CHECK_EQ(r, (unsigned long long)-12); CHECK_EQ(c_l_exit_group, 1); CHECK_EQ(c_vmspace_exec, sp);
    CHECK(strstr(g_log_buf, "core: exec failed retire_siblings tgid=") != NULL && strstr(g_log_buf, " err=") != NULL);   /* the ring names the step */
    c_l_exit_group = 0;

    /* native side cannot follow the exec (vmspace_exec fails): the process is killed in Linux */
    g_fail_vmspace_exec = 12;
    user_cmd(init, 59, 0, &r);
    g_fail_vmspace_exec = 0;
    CHECK_EQ(r, (unsigned long long)-12); CHECK_EQ(c_l_exit_group, 1);
    CHECK(strstr(g_log_buf, "core: exec failed new_vmspace tgid=") != NULL && strstr(g_log_buf, " err=12\n") != NULL);
    lkl_proc_stats_get(&st); CHECK_EQ(st.exec_failed, 2);
    user_cmd(init, 231, 0, NULL);
    exit_all_and_fini();
}

struct wthr { struct lkl_ctl_wait_args w; int rc; pthread_t th; };
static void *wait_thread(void *p) { struct wthr *x = p; x->rc = lkl_proc_wait(0, &x->w); return NULL; }
static void bsd_cmd(struct mproc *m, int cmd)
{
    pthread_mutex_lock(&m->m);
    while (!m->in_user) pthread_cond_wait(&m->c, &m->m);
    m->cmd = cmd; pthread_cond_broadcast(&m->c);
    pthread_mutex_unlock(&m->m);
}

static void t_signals(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init();
    unsigned long long r = 0;

    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);

    /* 1. a FreeBSD SIGKILL interrupts a host sleep inside Linux: PCATCH was used, a Linux SIGKILL for the group is queued by the
     * lkl-sig kthread, Linux returns EXIT, the thread leaves through the normal EXIT path (nothing abandoned) */
    int q0 = c_qsig, blocked0 = c_blocked;
    struct ucmd blk; ucmd_start(&blk, c, 200, 0);
    for (int i = 0; i < 3000 && (c_blocked == blocked0 || c_pri_catch == 0); i++) usleep(1000);
    CHECK(c_pri_catch > 0);                                                        /* an endpoint thread in Linux sleeps with PCATCH */
    CHECK_EQ(c_qsig, q0);
    c->t.td_siglist[0] |= 0x100;                                                   /* the FreeBSD signal arrives */
    ucmd_join(&blk);
    wait_reaped(1);
    CHECK_EQ(c_qsig, q0 + 1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.sig_kills_queued, 1); CHECK_EQ(st.exits_before_linux, 0); CHECK_EQ(st.abandoned_endpoints, 0);
    CHECK_EQ(st.reaped, 1);
    struct lkl_vec_stats vs; lkl_vec_stats_get(&vs); CHECK(vs.sleep_kills >= 1);

    /* 2. SIGKILL arrives while Linux runs a short call (no sleep saw it): the entry end queues the Linux SIGKILL and forces the exit
     * through Linux instead of letting userret sigexit the process */
    user_cmd(init, 56, 0, &r);
    struct mproc *c2 = mp_by_lpid_wait((int)r);
    CHECK(c2 != NULL);
    q0 = c_qsig;
    user_cmd(c2, 201, 0, NULL);
    wait_reaped(1);
    CHECK_EQ(c_qsig, q0 + 1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.exits_before_linux, 0); CHECK_EQ(st.reaped, 2);
    lkl_vec_stats_get(&vs); CHECK(vs.tail_kills >= 1);

    /* 3. FreeBSD kills a process whose thread runs user code: sigexit, no EXIT action.  The reaper counts it and reclaims the
     * endpoint records (stacks, memory) */
    user_cmd(init, 56, 0, &r);
    struct mproc *c3 = mp_by_lpid_wait((int)r);
    CHECK(c3 != NULL);
    int fr0 = c_stack_free;
    bsd_cmd(c3, 3);
    wait_reaped(1);
    WAIT_UNTIL((lkl_proc_stats_get(&st), st.reaped >= 3 && st.abandoned_endpoints >= 1) && atomic_load(&c_stack_free) >= fr0 + 1);
    lkl_proc_stats_get(&st); CHECK_EQ(st.exits_before_linux, 1); CHECK_EQ(st.abandoned_endpoints, 1); CHECK_EQ(st.reaped, 3);
    CHECK_EQ(c_stack_free, fr0 + 1);
    /* a multi-thread process killed the same way: every thread's record is reclaimed */
    user_cmd(init, 56, 0, &r);
    struct mproc *c4 = mp_by_lpid_wait((int)r);
    user_cmd(c4, 56, 0x10100, &r);
    struct mproc *t4 = mp_by_lpid_wait((int)r);
    CHECK(c4 != NULL && t4 != NULL);
    fr0 = c_stack_free;
    bsd_cmd(c4, 2);                                                                // the leader's thread simply stops
    bsd_cmd(t4, 3);
    wait_reaped(1);
    WAIT_UNTIL((lkl_proc_stats_get(&st), st.reaped >= 4 && st.abandoned_endpoints >= 3) && atomic_load(&c_stack_free) >= fr0 + 2);
    lkl_proc_stats_get(&st); CHECK_EQ(st.exits_before_linux, 2); CHECK_EQ(st.abandoned_endpoints, 3); CHECK_EQ(st.reaped, 4);
    CHECK_EQ(c_stack_free, fr0 + 2);

#ifdef LKL_SMP
    /* The worker's endpoint reference must not authorize signaling an address
     * recycled between queueing the request and sending the signal. */
    user_cmd(init, 56, 0, &r);
    struct mproc *c5 = mp_by_lpid_wait((int)r);
    CHECK(c5 != NULL);
    if (c5 != NULL) {
        user_cmd(c5, 39, 0, NULL);
        struct lkl_ktask *kt = c5->t.td_emuldata;
        struct ltask *lt = proc_ep_of_kt(kt)->handle;
        lkl_u64 queued;

        lkl_proc_stats_get(&st);
        queued = st.sig_kills_queued;

        q0 = c_qsig;
        g_recycle_at_signal = lt;
        proc_kill_task(kt);
        WAIT_UNTIL(g_recycle_at_signal == NULL &&
                   (lkl_proc_stats_get(&st), st.sig_kills_queued > queued));
        CHECK(g_recycle_at_signal == NULL);
        CHECK_EQ(c_qsig, q0);
        CHECK_EQ(lt->kill_flag, 0);
        user_cmd(c5, 231, 0, NULL);
        wait_reaped(1);
    }
#endif

    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

static struct lkl_snap_task *snap_find(struct lkl_snap_task *e, unsigned n, int lpid)
{ for (unsigned i = 0; i < n; i++) if (e[i].linux_tid == lpid) return &e[i]; return NULL; }

static atomic_ullong snap_test_clock;
static lkl_u64 snap_test_now(void) { return atomic_fetch_add(&snap_test_clock, 10) + 10; }

/* F1: the profiler's rotating cursor covers every endpoint exactly once per lap, at most `cap` per tick, for any registry size and when the registry
 * shrinks between ticks. */
static void t_pf_cursor(void)
{
    static const lkl_u32 sizes[] = { 0, 1, 23, 24, 25, 384, 385, 1000 };

    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        lkl_u32 total = sizes[s], cursor = 0, start, n, seen = 0, ticks = 0;
        static unsigned char hit[1000];

        memset(hit, 0, sizeof(hit));
        do {
            proc_pf_cursor_slice(total, &cursor, 24, &start, &n);
            CHECK(n <= 24);
            for (lkl_u32 k = 0; k < n; k++) { CHECK_EQ(hit[start + k], 0); hit[start + k] = 1; seen++; }
            ticks++;
        } while (cursor != 0 && ticks < 100);
        CHECK_EQ(seen, total);
        CHECK_EQ(ticks, total ? (total + 23) / 24 : 1);
    }
    {
        lkl_u32 cursor = 100, start, n;

        proc_pf_cursor_slice(10, &cursor, 24, &start, &n);      /* registry shrank under the cursor: restart at 0 */
        CHECK_EQ(start, 0); CHECK_EQ(n, 10); CHECK_EQ(cursor, 0);
    }
}

static void t_snapshot(void)
{
    struct lkl_snap_task e[8];
    struct lkl_snap_core core = {0};
    struct mproc *init = start_init();
    unsigned long long r = 0;

    user_cmd(init, 56, 0, &r);
    int cpid = (int)r; struct mproc *c = mp_by_lpid_wait(cpid);
    user_cmd(init, 56, 0x10100, &r);
    int tid = (int)r; struct mproc *th = mp_by_lpid_wait(tid);
    CHECK(c != NULL && th != NULL);
    struct lkl_ktask *compat_kt = c ? c->t.td_emuldata : NULL;
    CHECK(compat_kt != NULL);
    if (compat_kt) {
        compat_kt->ia32_process = 1;
#if LKL_CORE_TEST
        __atomic_store_n(&compat_kt->ia32_migration, (7u << 8) | 3u, __ATOMIC_RELAXED);
#endif
    }

    memset(e, 0xee, sizeof(e));
    lkl_u32 total = lkl_proc_snapshot_tasks(e, 8);
    CHECK_EQ(total, 3);
    struct lkl_snap_task *a = snap_find(e, 3, 1), *b = snap_find(e, 3, cpid), *t = snap_find(e, 3, tid);
    CHECK(a && b && t);
    if (a) CHECK_EQ(a->reserved2, 0); /* ordinary tasks never carry a migration proof */
    if (b) {
#if LKL_CORE_TEST
        CHECK_EQ(b->reserved2, (7u << 8) | 3u);
#else
        CHECK_EQ(b->reserved2, 0);   /* real PROD build: even a compat task keeps the reserved word zero */
#endif
    }
    if (compat_kt) {
        compat_kt->ia32_process = 0;
#if LKL_CORE_TEST
        __atomic_store_n(&compat_kt->ia32_migration, 0, __ATOMIC_RELAXED);
#endif
    }
    if (a && b && t) {
        CHECK_EQ(a->linux_tgid, 1); CHECK_EQ(a->linux_ppid, 0); CHECK_EQ(a->bsd_pid, init->pid); CHECK_EQ(a->flags, LKL_SNAP_TASK_F_PID1);
        CHECK_EQ(b->linux_tgid, cpid); CHECK_EQ(b->linux_ppid, 1); CHECK_EQ(b->bsd_pid, c->pid); CHECK(b->bsd_pid != a->bsd_pid); CHECK_EQ(b->flags, 0);
        CHECK_EQ(t->linux_tgid, 1); CHECK_EQ(t->linux_pid, 1); CHECK_EQ(t->linux_tid, tid); CHECK(t->linux_tid != t->linux_pid);   /* a thread: pid = tgid, tid = own id */
        CHECK_EQ(t->bsd_pid, init->pid); CHECK_EQ(t->flags, LKL_SNAP_TASK_F_THREAD);
        CHECK_EQ(t->bsd_tid, th->t.td_tid); CHECK_EQ(a->bsd_tid, init->t.td_tid);
        CHECK(a->vmspace_id != 0 && a->vmspace_id == t->vmspace_id && a->vmspace_id != b->vmspace_id);   /* a thread shares, a fork child has its own */
        CHECK_EQ(a->vmspace_id, (unsigned long long)(unsigned long)init->p.p_vmspace);
        CHECK_EQ(a->placeholder_start, 0x1000); CHECK_EQ(a->placeholder_end, 0x7ffffffff000ull);
        CHECK(a->mm_id != 0 && a->mm_id != b->mm_id); CHECK_EQ(a->mm_id, t->mm_id);
        CHECK_EQ(a->uid, 1001); CHECK_EQ(a->euid, 2001); CHECK_EQ(a->gid, 3001); CHECK_EQ(a->egid, 4001);
        CHECK_EQ(a->files_id, t->files_id); CHECK(a->files_id != b->files_id); CHECK(a->fs_id != b->fs_id); CHECK_EQ(a->root_sb_id, b->root_sb_id); CHECK(a->root_sb_id != 0);
        CHECK_EQ(a->utime_ns, 7000000ull + (unsigned)a->linux_tid); CHECK_EQ(a->stime_ns, 900ull + (unsigned)a->linux_tid);
        CHECK_EQ(a->initial_resident_pages, 0); CHECK_EQ(a->exec_generation, 0);
        CHECK(strcmp(a->comm, "init") == 0 && strcmp(b->comm, "init") == 0);
    }
    /* too small buffer: total still reports everything, only `max` records are written */
    memset(e, 0xee, sizeof(e));
    CHECK_EQ(lkl_proc_snapshot_tasks(e, 1), 3); CHECK(e[0].linux_pid != (int)0xeeeeeeee && e[1].linux_pid == (int)0xeeeeeeee);
    CHECK_EQ(lkl_proc_snapshot_tasks(NULL, 0), 3);

    /* F2: the temporary buffer is sized by the live task count, not by `max` (the profiler passes 4096: 384 KiB before).  stamp_ns[i] is taken per
     * thread, after its Linux queries, and NO_RESIDENT leaves resident_pages 0. */
    {
        static struct lkl_snap_task big[4096];
        static lkl_u64 at[4096];

        memset(at, 0, sizeof(at));
        atomic_store(&g_last_alloc, 0);
        CHECK_EQ(lkl_proc_snapshot_tasks_ex(big, 4096, LKL_SNAP_F_NO_RESIDENT, at, snap_test_now), 3);
        CHECK(atomic_load(&g_last_alloc) != 0 && atomic_load(&g_last_alloc) < 8192);
        CHECK(at[0] != 0 && at[1] > at[0] && at[2] > at[1] && at[3] == 0);
        for (int k = 0; k < 3; k++)
            CHECK_EQ(big[k].resident_pages, 0);
    }
    t_pf_cursor();

    /* A handle released between the collect phase and the Linux queries (the reap path frees it while the endpoint, held by the snapshot's reference, lives
     * on): the kernel answers -ESRCH; the record keeps the endpoint's own data and nothing reads the stale handle.  Once before the identity query, once between
     * the identity query and the ids query. */
#ifdef LKL_SMP
    const int stale_phases = 3;
#else
    const int stale_phases = 2;
#endif
    for (int phase = 0; phase < stale_phases; phase++) {
        struct ltask *bt = NULL;
        for (struct ltask *q = g_ltasks; q; q = q->next) if (q->pid == cpid) bt = q;
        CHECK(bt != NULL);
        if (bt == NULL) break;
        memset(e, 0xee, sizeof(e));
        if (phase == 0) g_release_at_query = bt;
        if (phase == 1) g_release_at_ids = bt;
#ifdef LKL_SMP
        /* Reuse the address for a live generation between the two calls. */
        if (phase == 2) g_recycle_at_ids = bt;
#endif
        CHECK_EQ(lkl_proc_snapshot_tasks(e, 8), 3);
        CHECK(g_release_at_query == NULL && g_release_at_ids == NULL);   /* the hook fired */
#ifdef LKL_SMP
        CHECK(g_recycle_at_ids == NULL);
#endif
        struct lkl_snap_task *bb = snap_find(e, 3, cpid), *aa = snap_find(e, 3, 1);
        CHECK(bb != NULL && aa != NULL);
        if (bb && aa) {
            CHECK_EQ(bb->bsd_pid, c->pid); CHECK_EQ(bb->uid, 0);       /* no Linux ids for the released task */
            CHECK_EQ(aa->uid, 1001); CHECK_EQ(aa->linux_tgid, 1);      /* the others are untouched */
        }
        bt->handle_released = 0;
#ifdef LKL_SMP
        bt->generation = 0;
#endif
    }

    /* resident count follows the projector */
    for (struct ltask *q = g_ltasks; q; q = q->next) if (q->pid == 1 && q->vp) q->vp->resident = 42;
    memset(e, 0, sizeof(e)); lkl_proc_snapshot_tasks(e, 8); a = snap_find(e, 3, 1); CHECK(a && a->resident_pages == 42);

    /* exec: same BSD pid, new vmspace identity, generation 1, new comm, new initial_resident */
    unsigned long long vm0 = a ? a->vmspace_id : 0;
    user_cmd(th, 60, 0, NULL);                                       // the thread leaves (exec waits for siblings)
    for (int i = 0; i < 2000 && init->p.p_numthreads != 1; i++) usleep(1000);
    user_cmd(init, 59, 0, NULL);
    memset(e, 0, sizeof(e)); total = lkl_proc_snapshot_tasks(e, 8); CHECK_EQ(total, 2);   /* the exited thread is absent */
    a = snap_find(e, 2, 1);
    CHECK(a != NULL && a->bsd_pid == init->pid);
    if (a) { CHECK(a->vmspace_id != vm0 && a->vmspace_id == (unsigned long long)(unsigned long)init->p.p_vmspace); CHECK_EQ(a->exec_generation, 1);
             CHECK(strcmp(a->comm, "execd") == 0); CHECK_EQ(a->resident_pages, 0); }

#if LKL_CORE_TEST
    CHECK_EQ(proc_start_failed(PS_COMMIT, 14), 14);
#endif
    lkl_proc_snapshot_core(&core);
#if LKL_CORE_TEST
    CHECK_EQ(core.flags, (PS_COMMIT << 16) | 14);
#else
    CHECK_EQ(core.flags, 0);         /* cold endpoint diagnostics are absent from production */
#endif
    CHECK_EQ(core.irq_lease_violations, 7); CHECK_EQ(core.irq_lease_concurrent, 3); CHECK_EQ(core.irq_lease_free, 4);   /* lease-owner check counters pass through */
    CHECK_EQ(core.irq_lease_caller, 0x1234);
    CHECK_EQ(core.sched_stale_new, 5); CHECK_EQ(core.sched_stale_new_pid, 321);                                 /* TASK_NEW stale-entity counter passes through */
    CHECK_EQ(core.ram_alloc_ns, 11); CHECK_EQ(core.ram_alloc_max_ns, 5); CHECK_EQ(core.ram_alloc_calls, 3); CHECK_EQ(core.ram_alloc_slow, 1);
    CHECK_EQ(core.size, sizeof(core)); CHECK_EQ(core.version, 1);
    CHECK_EQ(core.proc_fork1_calls, 2); CHECK_EQ(core.proc_fork1_wrong_parent, 0); CHECK_EQ(core.proc_execs, 1); CHECK_EQ(core.proc_forks, 1);
    CHECK_EQ(core.proc_threads_created, 1); CHECK(core.vec_syscalls >= 5); CHECK_EQ(core.proc_live, 2); CHECK_EQ(core.mm_attaches, 7);

    user_cmd(c, 231, 0, NULL); user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_snapshot_tasks(e, 8), 0);                      /* nothing live after the last reap */
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

static void wait_orphans(void)
{ for (int i = 0; i < 5000 && lkl_proc_orphans_pending() != 0; i++) usleep(1000); }
static struct ltask *ltask_of(struct mproc *m) { return (struct ltask *)((struct lkl_ktask *)m->t.td_emuldata)->handle; }

/* K3: kill -9 from FreeBSD must leave no Linux task behind (plan 3.4): the orphan adopter drives it through Linux exit */
static void t_kill9(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init();
    unsigned long long r = 0;
    char note[1];
    (void)note;

    /* A. kill -9 while the process runs user code: sigexit, no hook of ours; the adopter binds the task, Linux exits it */
    user_cmd(init, 56, 0, &r);
    struct mproc *a = mp_by_lpid_wait((int)r);
    CHECK(a != NULL);
    struct ltask *la = ltask_of(a);
    int fr0 = c_stack_free, fork0 = c_l_release, fd0 = atomic_load(&c_forget_dead);
    bsd_cmd(a, 3);
    wait_reaped(1); wait_orphans();
    lkl_proc_stats_get(&st);
    CHECK_EQ(st.exits_before_linux, 1); CHECK_EQ(st.orphans_adopted, 1); CHECK_EQ(st.orphans_exited, 1); CHECK_EQ(st.orphans_failed, 0);
    /* The killed thread never ran lkl_host_thread_forget(): release its exact native lifetime. */
    CHECK_EQ(atomic_load(&c_forget_dead), fd0 + 1); CHECK(atomic_load(&g_forget_dead_last) == (void *)&a->t);
    CHECK_EQ(atomic_load(&g_forget_dead_tid), a->t.td_tid);
    CHECK_EQ(la->state, 1); CHECK(la->owner == NULL && la->exited_ack);                    /* Linux zombie, EXIT acknowledged, unbound */
    CHECK_EQ(la->kill_flag, 1); CHECK_EQ(c_stack_free, fr0 + 1);
    CHECK_EQ(c_l_release, fork0);                                                          /* the zombie stays until its Linux parent reaps it */
    CHECK_EQ(lkl_proc_core_owned_tasks(), 1);
    CHECK_EQ(lkl_external_count_user_tasks(), 2);                                          /* init + the zombie (the launcher is a kthread) */
    g_reap_fn(g_reap_cookie, la);                                                          /* Linux parent (init) reaps it: release_task */
    for (int i = 0; i < 2000 && c_l_release == fork0; i++) usleep(1000);
    CHECK_EQ(c_l_release, fork0 + 1); CHECK_EQ(lkl_external_count_user_tasks(), lkl_proc_core_owned_tasks());

    /* B. kill -9 (exit1) while another thread of the process sleeps inside LKL: P_SINGLE_EXIT makes its PCATCH sleep return
     * EINTR; the sleep hook asks Linux to kill the group, the thread leaves through EXIT, then the killed leader is adopted */
    user_cmd(init, 56, 0, &r);
    struct mproc *b = mp_by_lpid_wait((int)r);
    user_cmd(b, 56, 0x10100, &r);
    struct mproc *bt = mp_by_lpid_wait((int)r);
    CHECK(b != NULL && bt != NULL);
    int q0 = c_qsig, bl0 = c_blocked;
    struct ucmd blk; ucmd_start(&blk, bt, 200, 0);
    for (int i = 0; i < 3000 && c_blocked == bl0; i++) usleep(1000);
    struct ltask *lb = ltask_of(b), *lbt = ltask_of(bt);
    bsd_cmd(b, 4);                                                                         // exit1: single-exit, waits for the sleeper
    ucmd_join(&blk);
    wait_reaped(1); wait_orphans();
    lkl_proc_stats_get(&st);
    CHECK(c_qsig >= q0 + 2);                                                               // the sleeper's group kill + the adopter's
    CHECK_EQ(lbt->state, 1); CHECK_EQ(lb->state, 1); CHECK(lb->owner == NULL && lbt->owner == NULL);
    CHECK_EQ(st.exits_before_linux, 2); CHECK_EQ(st.orphans_adopted, 2); CHECK_EQ(st.orphans_exited, 2);
    CHECK(st.thread_exits >= 1);                                                           // the sleeping thread reported EXIT itself
    g_reap_fn(g_reap_cookie, lb); g_reap_fn(g_reap_cookie, lbt);

    /* C1. kill -9 of a vfork CHILD in user mode while its parent waits in LKL: the adopter exits the child, which releases the parent */
    user_cmd(init, 56, 0, &r);
    struct mproc *p = mp_by_lpid_wait((int)r);
    struct ucmd vf; ucmd_start(&vf, p, 56, 0x4100);
    struct ltask *vc = NULL;
    for (int i = 0; i < 3000 && !vc; i++) { for (struct ltask *q = g_ltasks; q; q = q->next) if (q->vfork_child && q->owner && q != lbt) vc = q; usleep(1000); }
    CHECK(vc != NULL);
    struct mproc *vcm = vc ? mp_by_lpid_wait(vc->pid) : NULL;
    usleep(20000);
    CHECK_EQ(vf.res, 0);                                                                   // the parent is parked in vfork_wait
    if (vcm) bsd_cmd(vcm, 3);
    ucmd_join(&vf);
    CHECK(vc && vf.res == (unsigned long long)vc->pid);                                    // released with the child's pid
    wait_reaped(1); wait_orphans();
    CHECK(vc && vc->state == 1 && vc->owner == NULL);
    lkl_proc_stats_get(&st); CHECK_EQ(st.orphans_exited, 3);
    if (vc) g_reap_fn(g_reap_cookie, vc);
    user_cmd(p, 231, 0, NULL);
    wait_reaped(1);

    /* C2. FreeBSD SIGKILL of the vfork PARENT while it waits: the PCATCH host sleep sees it, Linux SIGKILLs the parent, EXIT */
    user_cmd(init, 56, 0, &r);
    struct mproc *p2 = mp_by_lpid_wait((int)r);
    struct ucmd vf2; ucmd_start(&vf2, p2, 56, 0x4100);
    struct ltask *vc2 = NULL;
    for (int i = 0; i < 3000 && !vc2; i++) { for (struct ltask *q = g_ltasks; q; q = q->next) if (q->vfork_child && q->owner && q != vc && q != lbt) vc2 = q; usleep(1000); }
    CHECK(vc2 != NULL);
    struct lkl_proc_stats stx; lkl_proc_stats_get(&stx); int sk0 = (int)stx.sig_kills_queued;
    p2->t.td_siglist[0] |= 0x100;
    ucmd_join(&vf2);
    wait_reaped(2);                                                                        // init + the vfork child remain
    lkl_proc_stats_get(&st); CHECK(st.sig_kills_queued >= (lkl_u64)sk0 + 1); CHECK_EQ(st.exits_before_linux, 3);   // normal EXIT, nothing new abandoned
    struct mproc *vc2m = vc2 ? mp_by_lpid_wait(vc2->pid) : NULL;
    if (vc2m) user_cmd(vc2m, 231, 0, NULL);
    wait_reaped(1);

    /* D. a thread suiciding at the user boundary (sv_thread_detach) is unbound, then killed and driven to exit by the adopter */
    user_cmd(init, 56, 0, &r);
    struct mproc *d = mp_by_lpid_wait((int)r);
    user_cmd(d, 56, 0x10100, &r);
    struct mproc *dt = mp_by_lpid_wait((int)r);
    struct ltask *ld = ltask_of(d), *ldt = ltask_of(dt);
    int ex0 = (int)st.orphans_exited, det0 = (int)st.thread_detaches;
    bsd_cmd(d, 5);                                                                         // the leader suicides (detach hook + kern_thr_exit)
    bsd_cmd(dt, 4);                                                                        // the other thread runs exit1
    wait_reaped(1); wait_orphans();
    lkl_proc_stats_get(&st);
    CHECK_EQ((int)st.thread_detaches, det0 + 1); CHECK_EQ((int)st.orphans_exited, ex0 + 2);
    CHECK(ld->state == 1 && ldt->state == 1 && ld->owner == NULL && ldt->owner == NULL);
    g_reap_fn(g_reap_cookie, ld); g_reap_fn(g_reap_cookie, ldt);

    /* E. kill -9 of PID 1's endpoint: Linux ignores SIGKILL for init, so nothing can be driven; the core is told (crash) */
    bsd_cmd(init, 3);
    wait_reaped(0); wait_orphans();
    CHECK_EQ(g_pid1_calls, 1); CHECK_EQ(g_pid1.orderly, 0); CHECK_EQ(g_pid1.exit_signal, 9);
    CHECK_EQ(lkl_proc_core_owned_tasks(), 0);                                              // nothing left but the launcher (a kthread: not counted)
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(c_stack_alloc, c_stack_free);
}

static void t_pid1_crash_and_wait(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init();
    struct lkl_ctl_wait_args w;

    /* WAIT sleeps on the wakeup channel (no polling), is woken by the child's exit, and is interruptible */
    const char abuf[] = "/bin/x\0"; struct lkl_ctl_spawn_args a; memset(&a, 0, sizeof(a));
    a.size = sizeof(a); a.path = "/bin/x"; a.argv_buf = abuf; a.argv_len = sizeof(abuf) - 1; a.argc = 1;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    struct mproc *c = mp_by_lpid_wait(a.out_pid);
    struct wthr wt;
    memset(&wt, 0, sizeof(wt)); wt.w.size = sizeof(wt.w); wt.w.pid = a.out_pid;
    int sl0 = c_sleep;
    pthread_create(&wt.th, NULL, wait_thread, &wt);
    for (int i = 0; i < 2000 && c_sleep == sl0; i++) usleep(1000);
    CHECK(c_sleep > sl0);                                                          /* parked in _sleep */
    usleep(50000);
    CHECK_EQ(c_sleep, sl0 + 1);                                                    /* no 20 ms polling: still the same single sleep */
    g_sleep_intr_req = 1;                                                          /* a signal arrives for the WAIT caller */
    pthread_join(wt.th, NULL);
    CHECK_EQ(wt.rc, LKL_EINTR);
    lkl_proc_stats_get(&st); CHECK_EQ(st.wait_eintr, 1);
    /* again, now the child exits while the caller sleeps */
    sl0 = c_sleep; memset(&wt.w, 0, sizeof(wt.w)); wt.w.size = sizeof(wt.w); wt.w.pid = a.out_pid; wt.rc = -1;
    pthread_create(&wt.th, NULL, wait_thread, &wt);
    for (int i = 0; i < 2000 && c_sleep == sl0; i++) usleep(1000);
    if (c) user_cmd(c, 231, 9, NULL);
    pthread_join(wt.th, NULL);
    CHECK_EQ(wt.rc, 0); CHECK_EQ(wt.w.out_pid, a.out_pid); CHECK_EQ(wt.w.out_status, 9 << 8);
    CHECK_EQ(c_pause, 0);                                                          /* pause_sbt polling is gone */
    wait_reaped(1);
    /* wait with no children: ECHILD without sleeping */
    memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.pid = -1; sl0 = c_sleep;
    CHECK_EQ(lkl_proc_wait(0, &w), 0); CHECK_EQ(w.out_linux_errno, 10); CHECK_EQ(c_sleep, sl0);

    /* PID 1 killed by a signal: not orderly (the core goes DEAD, not HALTING) */
    user_cmd(init, 250, 11, NULL);
    wait_reaped(0);
    CHECK_EQ(g_pid1_calls, 1); CHECK_EQ(g_pid1.orderly, 0); CHECK_EQ(g_pid1.exit_signal, 11); CHECK_EQ(g_pid1.core_dump, 1);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}


static int drain_dead_until_fini(int ms);
/* DEAD with a populated process tree in mixed states (the K6 systemd tree): spinners, LKL sleepers, threaded processes, a vfork
 * parent waiting for its child, a Linux zombie, and exits that hit their lifecycle hook just as DEAD fires (the hook calls into
 * Linux: without an entry frame such a thread parks for good and the process is never reaped). */
static void t_dead_mixed(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init(), *m[24];
    unsigned long long r = 0;
    struct ucmd sl[2], vf, ex[3];
    int n = 0, bl0 = c_blocked;

    for (int i = 0; i < 10; i++) { user_cmd(init, 56, 0, &r); m[n++] = mp_by_lpid_wait((int)r); }            /* 0-9: spinners / idle in user mode */
    for (int i = 0; i < 2; i++) { user_cmd(init, 56, 0, &r); m[n++] = mp_by_lpid_wait((int)r); }            /* 10,11: LKL sleepers */
    for (int i = 0; i < 2; i++) {                                                                           /* 12,13: threaded */
        user_cmd(init, 56, 0, &r); m[n] = mp_by_lpid_wait((int)r); user_cmd(m[n], 56, 0x10100, &r); mp_by_lpid_wait((int)r); n++; }
    user_cmd(init, 56, 0, &r); m[n++] = mp_by_lpid_wait((int)r);                                           /* 14: vfork parent */
    user_cmd(init, 56, 0, &r); struct mproc *zm = mp_by_lpid_wait((int)r); user_cmd(zm, 231, 0, NULL);     /* a Linux zombie nobody reaps */
    for (int i = 0; i < n; i++) CHECK(m[i] != NULL);
    ucmd_start(&sl[0], m[10], 200, 0); ucmd_start(&sl[1], m[11], 200, 0);
    for (int i = 0; i < 3000 && c_blocked < bl0 + 2; i++) usleep(1000);
    CHECK(c_blocked >= bl0 + 2);
    ucmd_start(&vf, m[14], 56, 0x4100);                                                                    /* parked in the vfork wait */
    usleep(50000);
    lkl_proc_stats_get(&st); CHECK(st.live >= 15);
    CHECK_EQ(c_parked, 0);

    for (int i = 0; i < 3; i++) ucmd_start(&ex[i], m[i], i == 0 ? 202 : 231, 0);                                           /* exits racing DEAD: lifecycle hook runs after it */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    for (int i = 0; i < 3; i++) ucmd_join(&ex[i]);
    ucmd_join(&sl[0]); ucmd_join(&sl[1]); ucmd_join(&vf);
    CHECK_EQ(c_parked, 0);                                                                                 /* nothing parked for good */
    CHECK_EQ(c_linux_after_dead, 0); if (c_linux_after_dead) fprintf(stderr, "linux call after DEAD: %s\n", g_after_dead_fn);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy); CHECK_EQ(g_vec_inc, g_vec_dec);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* K7 candidate k5-network-package-production-11 (HALT EBUSY, live=1): DEAD/HALT arrives while a guest THREAD is starting (clone(CLONE_THREAD)
 * done in Linux, the new BSD thread not yet bound).  The new thread's start calls into Linux through host waits that DEAD unwinds; with no entry
 * frame the mock (like the real host_dead_unwind) PARKS it for good, the process can never finish exit1 (thread_single waits for it) and fini is
 * EBUSY for ever.  lkl_thread_start must run its start sequence in an entry frame and fail the start (ep->done posted, thread exits). */
/* A process whose NEW thread is between clone and its first suspension point when the process is killed (the pr use-after-free of the v16.3 checkpoint
 * suite: proc_thread.c thread_body read r->ep->pr->vp after the last-orphan path freed the record).  Leader L (a fork child) + thread T1; T1 clones T2 whose
 * start is delayed 300 ms; the leader is then killed in user mode (sigexit, no hook of ours).
 *   realistic = 1: FreeBSD exit1 order - the zombie is published only after T2 stopped being 'starting' (T2 reached the user boundary), the process is then
 *                  reaped normally.  Mutant: -DPROC_TEST_EXIT1_PREMATURE_MUTANT (the old mock) fails the 'no zombie while starting' check.
 *   realistic = 0: the OLD mock order - the zombie is visible at once and the reaper detaches T2's endpoint while T2 is still starting: the endpoint must keep
 *                  its process record alive (proc_ep_link reference), thread_body reads pr->vp afterwards.  Mutant: -DPROC_TEST_PR_REF_MUTANT (the endpoint holds
 *                  no reference) is a heap-use-after-free under AddressSanitizer.  Either way the record is freed exactly once (g_mem_out 0). */
static void *kill_main(void *p) { exit1_publish((struct mproc *)p, 0); return NULL; }
static void thread_start_vs_exit(int realistic)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    struct ucmd cl;
    pthread_t killer;
    int sa, zombie_now;
    struct mproc *l, *t2 = NULL;

    atomic_store(&g_exit1_premature, !realistic);
    user_cmd(init, 56, 0, &r);
    l = mp_by_lpid_wait((int)r);
    CHECK(l != NULL);
    sa = c_sched_add;
    atomic_store(&g_thread_start_delay_ms, 300);
    ucmd_start(&cl, l, 56, 0x10100);                          /* L clones T2: L waits inside the core for T2's start (300 ms delay) */
    for (int i = 0; i < 3000 && c_sched_add == sa; i++) usleep(1000);
    CHECK(c_sched_add > sa);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (q->lead == l && q != l && q->is_thread) t2 = q;
    CHECK(t2 != NULL);
    usleep(30000);
    if (!realistic)
        gate_set(&t2->t);                                     /* T2 will park in thread_body, before it reads its process record */
    pthread_create(&killer, NULL, kill_main, l);              /* FreeBSD kills L (arrives from outside) while T2 is still starting */
    usleep(120000);
    if (!realistic) {                                         /* the old mock order: the zombie is visible at once, the reaper detaches T2's endpoint and the orphan
                                                               * adopter drives its Linux task; wait until the reaper finished the process, THEN let T2 run on */
        struct lkl_proc_stats st;

        for (int i = 0; i < 3000; i++) {
            lkl_proc_stats_get(&st);
            if (st.live == 1 && st.orphans_adopted + st.orphans_failed >= 1) break;
            usleep(1000);
        }
        CHECK(atomic_load(&g_gate_hits) == 0 || t2->in_user == 0);
        usleep(100000);
        gate_clear();                                         /* T2 reads r->ep->pr->vp now: the record must still be there */
    }
    pthread_mutex_lock(&g_k_m);
    zombie_now = l->zombie;
    pthread_mutex_unlock(&g_k_m);
    if (realistic) {
        CHECK(!zombie_now);                                   /* exit1 waits for the starting sibling: no zombie, nothing reapable, nothing freeable */
        CHECK(!(t2 && t2->in_user));
    } else {
        CHECK(zombie_now);                                    /* the old mock: the zombie is visible at once and the reaper detaches the starting thread's endpoint */
    }
    ucmd_join(&cl);                                           /* T2 finished its start */
    pthread_join(killer, NULL);
    pthread_mutex_lock(&g_k_m);
    zombie_now = l->zombie;
    pthread_mutex_unlock(&g_k_m);
    CHECK(zombie_now);                                        /* the exit went through once T2 stopped starting */
    atomic_store(&g_exit1_premature, 0);
    /* FreeBSD finishes the kill: both threads die in user mode (sigexit: no hook of ours), the process is reaped, the adopter drives the two Linux tasks to exit. */
    struct ltask *x2 = ltask_of(t2), *xl = ltask_of(l);

    bsd_cmd(t2, 3);
    bsd_cmd(l, 3);
    wait_reaped(1); wait_orphans();
    CHECK_EQ(c_parked, 0);
    {
        CHECK(x2 && xl);
        if (x2) { CHECK_EQ(x2->state, 1); g_reap_fn(g_reap_cookie, x2); }
        if (xl) { CHECK_EQ(xl->state, 1); g_reap_fn(g_reap_cookie, xl); }
    }
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread && q != init) CHECK(q->reaped && q->freed);
    user_cmd(init, 231, 0, NULL);
    exit_all_and_fini();                                      /* g_mem_out 0: every endpoint and the process record freed exactly once */
}
static void t_thread_start_vs_exit(void)
{
    thread_start_vs_exit(1);
}
static void t_thread_start_vs_premature_zombie(void)
{
    thread_start_vs_exit(0);
}

/* The v16.3 checkpoint suite's ASan failure (proc_thread.c thread_body read r->ep->pr->vp after the record was freed): DEAD/HALT arrives while a new thread is
 * INSIDE thread_body (past entry_run's DEAD test, parked at its first process-lock acquisition by the test gate).  The dead-mode reaper finishes the process
 * (reap_reconcile -> reap_finish: every endpoint orphan-completed on the spot) and, with the old "last orphan frees the record" rule, freed the record under
 * the starting thread.  The endpoint now pins its record: the thread, released afterwards, reads a live record.  Mutant: -DPROC_TEST_PR_REF_MUTANT. */
static void t_thread_start_dead_in_body(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    struct ucmd cl;
    struct mproc *l, *t2 = NULL;
    int sa;

    user_cmd(init, 56, 0, &r);
    l = mp_by_lpid_wait((int)r);
    CHECK(l != NULL);
    sa = c_sched_add;
    atomic_store(&g_thread_start_delay_ms, 150);
    atomic_store(&g_gate_hits, 0);
    ucmd_start(&cl, l, 56, 0x10100);                          /* L clones T2 (150 ms start delay): L waits inside the core */
    for (int i = 0; i < 3000 && c_sched_add == sa; i++) usleep(1000);
    CHECK(c_sched_add > sa);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (q->lead == l && q != l && q->is_thread) t2 = q;
    CHECK(t2 != NULL);
    gate_set(&t2->t);                                         /* T2 parks inside thread_body once its delay is over */
    for (int i = 0; i < 3000 && atomic_load(&g_gate_hits) == 0; i++) usleep(1000);
    CHECK_EQ(atomic_load(&g_gate_hits), 1);
    atomic_store(&g_dead, 1);                                 /* DEAD while T2 is inside thread_body */
    {
        struct lkl_proc_stats st;

        for (int i = 0; i < 4000; i++) {                      /* the dead-mode reaper finishes the process L (init stays) */
            lkl_proc_stats_get(&st);
            if (st.live <= 1) break;
            usleep(1000);
        }
    }
    usleep(100000);
    gate_clear();                                             /* T2 runs on: reads its process record */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    ucmd_join(&cl);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(c_linux_after_dead, 0);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy); CHECK_EQ(g_vec_inc, g_vec_dec);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

static void t_thread_start_dead(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    struct ucmd cl;
    int sa;

    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    sa = c_sched_add;
    atomic_store(&g_thread_start_delay_ms, 300);
    ucmd_start(&cl, c, 56, 0x10100);                          /* clone(CLONE_VM|CLONE_THREAD...): the parent waits for the child's start */
    for (int i = 0; i < 3000 && c_sched_add == sa; i++) usleep(1000);
    CHECK(c_sched_add > sa);                                  /* the child exists and is in its start delay */
    usleep(30000);
    atomic_store(&g_dead, 1);                                 /* HALT/DEAD while it is still between clone and first bind */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    ucmd_join(&cl);
    CHECK_EQ(c_parked, 0);                                    /* nothing parked for good */
    CHECK_EQ(c_linux_after_dead, 0); if (c_linux_after_dead) fprintf(stderr, "linux call after DEAD: %s\n", g_after_dead_fn);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy); CHECK_EQ(g_vec_inc, g_vec_dec);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* v15.2 reaper frames.  (a) DEAD/HALT arrives while the reaper clears the kick notifiers of a process FreeBSD killed in user mode: the reaper
 * (a kthread with no entry frame) used to be unwound there with the process already off the live list (nlive never decremented, zombie never
 * freed, fini EBUSY: live=1).  (b) The BSD side of a live process is gone (its zombie freed elsewhere): kern_wait6 answers ECHILD for ever;
 * under DEAD the reaper must reconcile the accounting instead of spinning (proc_fini was EBUSY on nlive=1 for ever). */
static void t_reaper_frames(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    int rec0;

    /* (a) */
    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    atomic_store(&g_dead_at_notifier, 1);
    bsd_cmd(c, 3);                                            /* sigexit in user mode: the endpoint never reports EXIT, the reaper detaches it */
    for (int i = 0; i < 3000 && !atomic_load(&g_dead); i++) usleep(1000);
    CHECK(atomic_load(&g_dead));                              /* DEAD fired inside the reaper's notifier clear */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);

    /* (b) */
    init = start_init();
    user_cmd(init, 56, 0, &r);
    c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    rec0 = c_pause;
    atomic_store(&g_steal_zombie, 1);
    bsd_cmd(c, 3);
    for (int i = 0; i < 3000 && atomic_load(&g_steal_zombie); i++) usleep(1000);
    CHECK(!atomic_load(&g_steal_zombie));                     /* the reaper's peek found the zombie and was told ECHILD */
    usleep(20000);
    atomic_store(&g_dead, 1);                                 /* the dead-mode reaper now sees ECHILD with nlive > 0 */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    (void)rec0;
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* v15.2: DEAD during orphan_drive, and DEAD unwinding the stack pool lock inside the dead sweep.  (a) a process FreeBSD killed in user mode leaves
 * an orphan endpoint; the lkl-orphan kthread adopts its Linux task outside any entry frame and DEAD arrives inside that call: the unwind used to
 * end the kthread without orphan_complete (orphans=1 for ever, fini EBUSY).  (b) under DEAD every endpoint release goes through the stack pool lock;
 * a contended host mutex unwinds the releaser (the reaper, the orphan thread) and its remaining accounting was lost with it. */
static void t_dead_orphan_and_sweep(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    int unw0 = atomic_load(&c_stack_unwinds);

    /* (a) */
    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    atomic_store(&g_dead_at_adopt, 1);
    bsd_cmd(c, 3);                                            /* sigexit in user mode: reap_finish queues the orphan, the orphan thread adopts it */
    for (int i = 0; i < 3000 && !atomic_load(&g_dead); i++) usleep(1000);
    CHECK(atomic_load(&g_dead));
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);

    /* (b) */
    init = start_init();
    for (int i = 0; i < 5; i++) { user_cmd(init, 56, 0, &r); (void)mp_by_lpid_wait((int)r); }
    atomic_store(&g_stack_free_unwind_n, 3);                  /* the first three stack frees under DEAD unwind inside the pool lock */
    atomic_store(&g_dead, 1);
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    for (int i = 0; i < 3000 && atomic_load(&g_kthreads_live) != 0; i++) usleep(1000);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK(atomic_load(&c_stack_unwinds) > unw0);              /* the injection really hit a releaser */
    CHECK_EQ(c_parked, 0);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_stack_free_unwind_n, 0);
    atomic_store(&g_dead, 0);
}

/* v15.3: DEAD hits the Linux calls of sv_thread_detach (a sibling thread suiciding at the user boundary).  The hook runs on the dying endpoint thread
 * with no entry frame: the unwind used to PARK it (the mock parks like host_dead_unwind), the process never exited and fini was EBUSY (live=1, nparked 1).
 * Also: the fini busy line names the stuck process (second line). */
static void t_thread_detach_dead(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;

    user_cmd(init, 56, 0, &r);
    struct mproc *d = mp_by_lpid_wait((int)r);
    user_cmd(d, 56, 0x10100, &r);
    struct mproc *dt = mp_by_lpid_wait((int)r);
    CHECK(d != NULL && dt != NULL);
    for (int i = 0; i < 3; i++) { user_cmd(init, 56, 0, &r); (void)mp_by_lpid_wait((int)r); }       /* distinct live count for the busy line below */
    g_log_buf[0] = 0;
    CHECK_EQ(lkl_proc_fini(), LKL_EBUSY);                     /* live processes: refuses and says why, on two lines */
    CHECK(strstr(g_log_buf, "proc_fini busy2") != NULL);
    CHECK(strstr(g_log_buf, "live_list=") != NULL && strstr(g_log_buf, "orphq=") != NULL && strstr(g_log_buf, "pr_bsd_pid=") != NULL);
    atomic_store(&g_dead_at_unbind, 1);
    bsd_cmd(d, 5);                                            /* the leader suicides: detach hook, DEAD arrives inside its unbind */
    for (int i = 0; i < 3000 && !atomic_load(&g_dead); i++) usleep(1000);
    CHECK(atomic_load(&g_dead));
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* The dead sweep signals the process's OWN first thread (TAILQ_FIRST(p_threads), read under the process lock), never the endpoint's recorded td: the K glmark2 teardown on the PS5 refused
 * the sweep's tdsignal 9 times ("proc lock not held by curthread": the head endpoint's td no longer belonged to the locked process).  Here the process has a leader and a second thread:
 * the head of the endpoint list is the SECOND thread's endpoint, the head of p_threads is the leader. */
static void t_dead_sweep_signals_the_process_thread(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;

    user_cmd(init, 56, 0, &r);
    struct mproc *d = mp_by_lpid_wait((int)r);
    user_cmd(d, 56, 0x10100, &r);
    struct mproc *dt = mp_by_lpid_wait((int)r);
    CHECK(d != NULL && dt != NULL);
    atomic_store(&g_sig_n, 0);
    atomic_store(&g_dying_n, 0);
    lkl_host_pri_hook = pri_dying_hook;                                            /* the HALT-time boost hook (docs/PS5_GUEST_PRIORITY.md) */
    atomic_store(&g_dead, 1);
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    lkl_host_pri_hook = NULL;
    int saw_leader = 0, saw_thread = 0, n = atomic_load(&g_sig_n);
    {   /* the policy hears of every process it is about to be killed with, with its FIRST thread (it walks the rest), before that thread is signalled */
        int hl = 0, ht = 0, hn = atomic_load(&g_dying_n);

        for (int i = 0; i < hn && i < 64; i++) {
            if (g_dying_td[i] == (void *)&d->t) hl = 1;
            if (g_dying_td[i] == (void *)&dt->t) ht = 1;
        }
        CHECK(hl); CHECK(!ht);
    }
    for (int i = 0; i < n && i < 64; i++) {
        if (g_sig_td[i] == (void *)&d->t) saw_leader = 1;
        if (g_sig_td[i] == (void *)&dt->t) saw_thread = 1;
    }
    CHECK(saw_leader);
    CHECK(!saw_thread);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* v15.4: the proc kthreads must release what they own even when DEAD/HALT unwinds them out of a host wait.  (a) lkl-sig gone (unwound at its
 * sem_down) with a kill queued afterwards: the queued endpoint reference was never put - the endpoint, its stack and its semaphore stayed forever;
 * (b) lkl-handle unwound inside the Linux release with the record already off the queue (leaked); (c) lkl-handle unwound inside the launcher drain
 * (bind) with launcher_lock held (never given back). */
extern void proc_kill_task(struct lkl_ktask *kt);
static void t_kthread_cleanup_dead(void)
{
    unsigned long long r = 0;

    /* (a) */
    struct mproc *init = start_init();
    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    atomic_store(&g_dead, 1);                                 /* every host sleeper unwinds: lkl-sig leaves its sem_down */
    usleep(80000);
    proc_kill_task((struct lkl_ktask *)c->t.td_emuldata);     /* queued with nobody left to consume it */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free);
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(g_mem_out, 0);                                   /* the endpoint record (reference never put) would still be out */
    atomic_store(&g_dead, 0);

    /* (b) */
    init = start_init();
    user_cmd(init, 56, 0, &r);
    c = mp_by_lpid_wait((int)r);
    struct ltask *lc = ltask_of(c);
    CHECK(c != NULL && lc != NULL);
    atomic_store(&g_dead_at_release, 1);
    user_cmd(c, 231, 0, NULL);                                /* exit: the endpoint unbinds */
    for (int i = 0; i < 3000 && c->t.td_emuldata != NULL; i++) usleep(1000);
    g_reap_fn(g_reap_cookie, lc);                             /* Linux reaped the zombie: the handle goes to the release queue */
    for (int i = 0; i < 3000 && !atomic_load(&g_dead); i++) usleep(1000);
    CHECK(atomic_load(&g_dead));
    CHECK(!atomic_load(&g_dead_at_release));                  /* release_main reached the Linux call */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);

    /* (c) */
    init = start_init();
    user_cmd(init, 56, 0, &r);
    c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    atomic_store(&g_dead_at_bind, 1);
    user_cmd(c, 231, 0, NULL);                                /* exit: unbind event -> launcher drain on the lkl-handle kthread */
    for (int i = 0; i < 3000 && !atomic_load(&g_dead); i++) usleep(1000);
    CHECK(atomic_load(&g_dead));
    CHECK(!atomic_load(&g_dead_at_bind));                     /* the drain reached the launcher bind */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* v13 memguard HALT use-after-free: proc_dead_sweep starts a dead-mode reaper that lkl_proc_fini never joins.  The reaper that starts and
 * then runs its body late (here 300 ms after the tree is gone) must keep lkl_proc_fini from freeing what it still uses: fini refuses
 * (EBUSY) under DEAD while reap_running is set.  The mock host counts every lock/up/down on a freed mutex/semaphore. */
static void t_reaper_late_start(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    int stale0 = atomic_load(&c_stale_obj);

    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    atomic_store(&g_create_lag_ms, 300);                    /* the dead-mode reaper proc_dead_sweep starts next: it starts, its body runs late */
    atomic_store(&g_dead, 1);
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    for (int i = 0; i < 3000 && atomic_load(&g_kthreads_live) != 0; i++) usleep(1000);     /* the late reaper has run (and left) */
    CHECK_EQ(atomic_load(&g_kthreads_live), 0);
    CHECK_EQ(atomic_load(&c_stale_obj), stale0);            /* nothing touched freed proc locks / semaphores */
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
}

/* v14 K1 HALT EBUSY: after DEAD a contended HOST mutex_lock unwinds the calling kthread without the lock.  An unwound dead-mode reaper used to
 * skip its epilogue (reap_running stuck at 1: lkl_proc_fini EBUSY for ever) or die between reap_detach and reap_finish (nlive never 0).  g.lock
 * is now a BSD mutex that DEAD never touches, so the reaping path takes no host mutex at all.  The mock unwinds (entry frame, or the thread
 * itself) the first 6 host mutex_locks a kthread makes under DEAD: with g.lock a host mutex the reaper is lost and fini never succeeds (the test
 * hangs in drain_dead_until_fini, verified); with the BSD mutex nothing is injected, every zombie is collected and fini succeeds. */
static void t_reaper_lock_unwind(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    int stale0 = atomic_load(&c_stale_obj), unw0 = atomic_load(&c_lock_unwinds);

    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    atomic_store(&g_lock_unwind_n, 6);
    atomic_store(&g_dead, 1);
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    for (int i = 0; i < 3000 && atomic_load(&g_kthreads_live) != 0; i++) usleep(1000);
    CHECK_EQ(atomic_load(&g_kthreads_live), 0);
    CHECK_EQ(atomic_load(&c_lock_unwinds), unw0);           /* no kthread took a host mutex under DEAD */
    for (struct mproc *q = g_mprocs; q; q = q->next) if (!q->is_thread) CHECK(q->reaped && q->freed);
    CHECK_EQ(atomic_load(&c_stale_obj), stale0);
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_lock_unwind_n, 0);
    atomic_store(&g_dead, 0);
}

/* The Linux parent can reap a child's zombie before the child's endpoint unbound the task: the release must be retried, not dropped. */
static void t_release_retry(void)
{
    struct mproc *init = start_init();
    unsigned long long r = 0;
    int busy0, rel0;

    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    struct ltask *lc = ltask_of(c);
    CHECK(c != NULL && lc != NULL && lc->owner != NULL);
    busy0 = c_l_release_busy; rel0 = c_l_release;
    g_reap_fn(g_reap_cookie, lc);                              /* reaped while the endpoint still owns the task */
    for (int i = 0; i < 2000 && c_l_release_busy == busy0; i++) usleep(1000);
    CHECK(c_l_release_busy > busy0); CHECK_EQ(c_l_release, rel0);
    user_cmd(c, 231, 0, NULL);                                 /* the endpoint exits and unbinds ... */
    for (int i = 0; i < 3000 && c_l_release == rel0; i++) usleep(1000);
    CHECK_EQ(c_l_release, rel0 + 1);                           /* ... and the retried release succeeds */
    user_cmd(init, 231, 0, NULL);
    exit_all_and_fini();
}

/* initial_resident_pages is measured against the fresh-pmap baseline (root page-table page), set by the first attach */
static void t_pmap_baseline(void)
{
    struct mproc *init;
    struct lkl_snap_task e[8];
    unsigned long long r = 0;
    struct lkl_snap_task *a;

    atomic_store(&g_fresh_resident, 1);                      /* a fresh pmap already reports its top-level table page */
    init = start_init();
    memset(e, 0, sizeof(e)); lkl_proc_snapshot_tasks(e, 8);
    a = snap_find(e, 8, 1); CHECK(a != NULL && a->initial_resident_pages == 0);          /* PID 1 defines the baseline */
    atomic_store(&g_fresh_resident, 3);                      /* a page mapped before the first entry shows as the excess */
    user_cmd(init, 56, 0, &r);
    struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(c != NULL);
    memset(e, 0, sizeof(e)); lkl_proc_snapshot_tasks(e, 8);
    a = snap_find(e, 8, (int)r); CHECK(a != NULL && a->initial_resident_pages == 2 && a->resident_pages == 3);
    atomic_store(&g_fresh_resident, 0);
    user_cmd(c, 231, 0, NULL);
    user_cmd(init, 231, 0, NULL);
    exit_all_and_fini();
}

/* ---- DEAD / HALT with live endpoints (plan 5 item 4) -------------------------------------------------------------- */
static int drain_dead_until_fini(int ms)
{
    int rc = LKL_EBUSY;
    for (int i = 0; i < ms / 5 && (rc = lkl_proc_fini()) != 0; i++) { lkl_proc_wake_waiters(); usleep(5000); }
    return rc;
}

/* A put on an endpoint whose magic is gone (freed/recycled memory: the 14.4 K5 vmcore had a struct ucred on an endpoint header) must neither count nor free.  The
 * stand-in lives on the stack: if the guard failed, the free of it would crash the test. */
static void t_ep_stale_put(void)
{
    struct lkl_endpoint fake;
    unsigned i;
    struct lkl_vec_siginfo si;

    for (i = 0; i < sizeof(fake); i++)
        ((unsigned char *)&fake)[i] = 0;
    fake.refs = 1;                                          /* magic 0: not a live endpoint */
    proc_ep_put(&fake);
    CHECK_EQ(fake.refs, 1);
    (void)si;
    fake.magic = LKL_EP_MAGIC;                              /* live: the same call now counts (refs 1 -> 0 would free: use 2 -> 1) */
    fake.refs = 2;
    proc_ep_put(&fake);
    CHECK_EQ(fake.refs, 1);
    CHECK_EQ(fake.magic, LKL_EP_MAGIC);
}

static void t_dead_drain(void)
{
    struct lkl_proc_stats st;
    struct mproc *init = start_init();
    unsigned long long r = 0;
    int pid1_calls0;

    /* processes: A runs user code, B has a second thread, C sleeps inside LKL (syscall 200), D is a freshly killed -9 orphan */
    user_cmd(init, 56, 0, &r); struct mproc *a = mp_by_lpid_wait((int)r);
    user_cmd(init, 56, 0, &r); struct mproc *b = mp_by_lpid_wait((int)r);
    user_cmd(b, 56, 0x10100, &r); struct mproc *bt = mp_by_lpid_wait((int)r);
    user_cmd(init, 56, 0, &r); struct mproc *c = mp_by_lpid_wait((int)r);
    CHECK(a && b && bt && c);
    struct ucmd uc; int bl0 = c_blocked;
    ucmd_start(&uc, c, 200, 0);
    for (int i = 0; i < 3000 && c_blocked == bl0; i++) usleep(1000);
    CHECK(c_blocked > bl0);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 4);
    CHECK_EQ(lkl_proc_fini(), LKL_EBUSY);
    pid1_calls0 = g_pid1_calls;

    atomic_store(&g_dead, 1);                                /* Linux panic / HALT: no Linux call from here on */
    CHECK_EQ(drain_dead_until_fini(5000), 0);                /* the teardown loop: wake_waiters (sweep) + fini */
    ucmd_join(&uc);
    CHECK_EQ(c_linux_after_dead, 0); if (c_linux_after_dead) fprintf(stderr, "linux call after DEAD: %s\n", g_after_dead_fn);                         /* proc never called into Linux after DEAD */
    CHECK_EQ(g_pid1_calls, pid1_calls0);                     /* DEAD is the verdict already: no PID 1 callback */
    CHECK(c_sigkill >= 3);                                   /* the user-mode processes were killed from the FreeBSD side */
    CHECK_EQ(g_kthreads_live, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy);
    CHECK_EQ(g_vec_inc, g_vec_dec);
    for (struct mproc *m = g_mprocs; m; m = m->next) if (!m->is_thread) CHECK(m->reaped && m->freed);      /* every zombie collected */
    CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);

    /* a second life after the drain: the library starts again */
    init = start_init();
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

static void t_xstate(void)
{
    struct lkl_et_xstate x; static struct mproc m;
    struct lkl_native_thread id = { &m.t, 121, 42, &m };
    struct thread *self = t_td;

    memset(&m, 0, sizeof(m)); m.t.td_pcb = &m.pcb; m.pcb.pcb_save = m.fpsave;
    m.t.td_tid = 121; m.t.td_proc = &m.p; m.p.p_pid = 42; m.t.td_emuldata = &m;
    t_td = &m.t;
    for (int i = 0; i < 4096; i++) m.fpsave[i] = (unsigned char)(i * 7 + 1);
    world_reset(); proc_test_xsave_size = 832; proc_test_xcr0 = 0x7;
    memset(&x, 0xee, sizeof(x));
    CHECK_EQ(proc_xstate_ops.get(&id, &x), 0);
    CHECK_EQ(x.size, 832); CHECK_EQ(x.xfeatures, 7); CHECK_EQ(x.reserved, 0); CHECK_EQ(c_fpuget, 1);
    CHECK(memcmp(x.data, m.fpsave, 832) == 0);
    /* set: legacy 512 bytes + header/extended area */
    CHECK_EQ(proc_xstate_ops.set(&id, &x), 0);
    CHECK(g_xs_last_addr == x.data); CHECK(g_xs_last_xf == (char *)x.data + 512); CHECK_EQ(g_xs_last_xfsize, 832 - 512);
    /* fxsave-only image on an xsave machine: an empty header is supplied */
    x.size = 512; CHECK_EQ(proc_xstate_ops.set(&id, &x), 0); CHECK_EQ(g_xs_last_xfsize, 64);
    /* no xsave: 512 byte image */
    proc_test_xsave_size = 512; proc_test_xcr0 = 3;
    CHECK_EQ(proc_xstate_ops.get(&id, &x), 0); CHECK_EQ(x.size, 512); CHECK_EQ(x.xfeatures, 3);
    CHECK_EQ(proc_xstate_ops.set(&id, &x), 0); CHECK_EQ(g_xs_last_xfsize, 0);
    /* errors: bad sizes, FreeBSD errno mapped to a negative Linux errno */
    proc_test_xsave_size = 832; proc_test_xcr0 = 7;
    x.size = 100; CHECK_EQ(proc_xstate_ops.set(&id, &x), -22);
    x.size = 4096; CHECK_EQ(proc_xstate_ops.set(&id, &x), -22);
    x.size = 832; x.reserved = 1; CHECK_EQ(proc_xstate_ops.set(&id, &x), -22); x.reserved = 0;
    g_xs_set_err = 22; CHECK_EQ(proc_xstate_ops.set(&id, &x), -22);
    g_xs_set_err = 35; CHECK_EQ(proc_xstate_ops.set(&id, &x), -11);
    g_xs_set_err = 0;
    proc_test_xsave_size = 20000; CHECK_EQ(proc_xstate_ops.get(&id, &x), -22);
    /* fpugetregs answers 0x2000x (_MC_FPOWNED_*) on FreeBSD; an errno (the PS5 adapter refusing) means the save area is stale and must not be reported as the image */
    proc_test_xsave_size = 832;
    g_xs_get_err = 22; CHECK_EQ(proc_xstate_ops.get(&id, &x), -22);
    g_xs_get_err = 0x20000; CHECK_EQ(proc_xstate_ops.get(&id, &x), 0);
    g_xs_get_err = 0x20001; CHECK_EQ(proc_xstate_ops.get(&id, &x), 0);
    g_xs_get_err = 0x20002; CHECK_EQ(proc_xstate_ops.get(&id, &x), 0);
    g_xs_get_err = 0;
    m.pcb.pcb_save = NULL; CHECK_EQ(proc_xstate_ops.get(&id, &x), -14);
    m.pcb.pcb_save = m.fpsave;
    g_mprocs = &m;
    t_td = self;
    /* The Linux tracer is on a different native thread. */
    CHECK_EQ(proc_xstate_ops.get(&id, &x), 0);
    CHECK_EQ(proc_xstate_ops.set(&id, &x), 0);
    {
        int gets = c_fpuget, sets = c_fpuset;
        m.t.td_tid++;                                /* same td address, different occupant */
        memset(m.fpsave, 0x5a, sizeof(m.fpsave));
        CHECK_EQ(proc_xstate_ops.get(&id, &x), -3);
        CHECK_EQ(proc_xstate_ops.set(&id, &x), -3);
        t_td = &m.t;                                /* also refuse if recycled as curthread */
        CHECK_EQ(proc_xstate_ops.get(&id, &x), -3);
        CHECK_EQ(proc_xstate_ops.set(&id, &x), -3);
        CHECK_EQ(c_fpuget, gets); CHECK_EQ(c_fpuset, sets);
        CHECK_EQ(m.fpsave[0], 0x5a);
    }
    g_mprocs = NULL;
    t_td = self;
}

static void t_recycled_newborn(void)
{
    struct mproc *init = start_init();
    unsigned long long r;
    int adds = c_sched_add, incs = g_vec_inc, sigs = g_sig_n;

    lkl_host_born_hook = born_rec;
    lkl_host_cpu_hook = cpu_rec;
    for (int role = 1; role <= 2; role++) {
        int born = g_born_n[role][1], cpu = g_cpu_n[role];

        g_recycle_newborn = role;
        user_cmd(init, 56, role == 1 ? 0 : 0x10100, &r);
        CHECK_EQ(r, (unsigned long long)-12);
        CHECK_EQ(g_recycle_newborn, 0);
        CHECK(g_recycled_newborn != NULL);
        if (g_recycled_newborn != NULL) {
            CHECK(g_recycled_newborn->t.td_emuldata == (void *)0x4321);
            CHECK(g_recycled_newborn->fn == NULL && g_recycled_newborn->arg == NULL);
            CHECK_EQ(g_recycled_newborn->t.td_state, 0);
            CHECK(!g_recycled_newborn->has_thread);
        }
        CHECK_EQ(g_born_n[role][1], born);
        CHECK_EQ(g_cpu_n[role], cpu);
        CHECK_EQ(c_sched_add, adds);
        CHECK_EQ(g_vec_inc, incs);
        CHECK_EQ(g_sig_n, sigs);
        g_recycled_newborn = NULL;
    }
    lkl_host_born_hook = NULL;
    lkl_host_cpu_hook = NULL;
    CHECK_EQ(init->p.p_numthreads, 1);
    user_cmd(init, 39, 0, &r);
    CHECK_EQ(r, 1);
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0);
}

static void notify_mock_task(struct ltask *task)
{
    CHECK(task->notifier != NULL);
    if (task->notifier != NULL) {
        t_in_notifier = 1;
        task->notifier(task->notifier_arg);
        t_in_notifier = 0;
    }
}

static void t_queued_native_kick(void)
{
    struct mproc *init = start_init();
    struct lkl_ktask *kt = init->t.td_emuldata;
    struct ltask *task = kt->handle;
    int sigs = g_sig_n, misses = c_lookup_misses;

    g_hold_kick_alarm = 1;
    notify_mock_task(task);
    CHECK_EQ(g_sig_n, sigs);                         /* no native call in the notifier */
    m_run_kick_alarm();
    for (int i = 0; i < 2000 && g_sig_n == sigs; i++)
        usleep(1000);
    CHECK_EQ(g_sig_n, sigs + 1);                     /* a live remote target gets the kick */

    notify_mock_task(task);
    init->t.td_tid++;                               /* before the worker pins the target */
    m_run_kick_alarm();
    for (int i = 0; i < 2000 && c_lookup_misses == misses; i++)
        usleep(1000);
    CHECK_EQ(c_lookup_misses, misses + 1);
    CHECK_EQ(g_sig_n, sigs + 1);
    init->t.td_tid--;
    g_hold_kick_alarm = 0;
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0);
}

/* ---- usermode helpers (proc_umh.c) -------------------------------------------------------------------------------------------------------------------- */
static int umh_wait_done(int n)                              /* the n-th completion (1-based) arrived, 5 s bound */
{ for (int i = 0; i < 5000; i++) { if (atomic_load(&g_umh_done_n) >= n) return 1; usleep(1000); } return 0; }
static struct mproc *mproc_live_by_comm(const char *comm)
{ for (struct mproc *m = g_mprocs; m; m = m->next) if (!m->zombie && !m->reaped && strcmp(m->p.p_comm, comm) == 0) return m; return NULL; }
static struct mproc *umh_wait_proc(const char *comm)
{ for (int i = 0; i < 3000; i++) { struct mproc *m = mproc_live_by_comm(comm); if (m) return m; usleep(1000); } return NULL; }
static char *g_av[] = { "/sbin/modprobe", "-q", "--", "binfmt-0064", NULL }, *g_ev[] = { "PATH=/sbin", NULL };
static struct lkl_umh_req g_req[8];
static void umh_req_set(int i, const char *path, int wait)
{ memset(&g_req[i], 0, sizeof(g_req[i])); g_req[i].info = (void *)(uintptr_t)(0x1000 + i); g_req[i].path = path; g_req[i].argv = g_av; g_req[i].envp = g_ev; g_req[i].wait = wait; }
static _Atomic int g_hook_state; static _Atomic int g_hook_rv;
/* models call_usermodehelper_exec() as seen by the exec of a task: a helper requested BY the core's helper-exec child (marker set in lkl_umh_child_prepare) fails fast
 * (kernel/kernel/umh.c lkl_umh_nested -> -EAGAIN); every other task queues the request and waits for its completion */
static int model_request_helper(int idx, const char *path, int wait, int *rv_out)
{
    int done0 = atomic_load(&g_umh_done_n);
    if (t_bound && t_bound->umh_exec) { *rv_out = -11; return 1; }
    umh_req_set(idx, path, wait);
    if (g_umh_ops->launch(&g_req[idx]) != 0) { *rv_out = -6; return 1; }
    for (int i = 0; i < 5000; i++) { if (atomic_load(&g_umh_done_n) > done0) { *rv_out = g_umh_rv[done0]; return 1; } usleep(1000); }
    return 0;
}
static void hook_needs_binfmt(const char *path)                /* SPAWN's exec (launcher_lock held by this very thread) asks for a WAIT_PROC helper and waits for it */
{
    if (strcmp(path, "/bin/needsmod") != 0) return;
    atomic_store(&g_hook_state, 1);
    umh_req_set(5, "/sbin/modprobe", 2);
    int done0 = atomic_load(&g_umh_done_n);
    if (g_umh_ops->launch(&g_req[5]) != 0) { atomic_store(&g_hook_rv, -6); atomic_store(&g_hook_state, 3); return; }
    struct mproc *h = umh_wait_proc("modprobe");               /* the helper runs natively... */
    if (!h) { atomic_store(&g_hook_rv, -1000); atomic_store(&g_hook_state, 3); return; }
    user_cmd(h, 231, 0, NULL);                                 /* ... and exits: WAIT_PROC completes through the umh launcher's drain, NOT through launcher_lock */
    for (int i = 0; i < 5000 && atomic_load(&g_umh_done_n) <= done0; i++) usleep(1000);
    atomic_store(&g_hook_rv, atomic_load(&g_umh_done_n) > done0 ? g_umh_rv[done0] : -1001);
    atomic_store(&g_hook_state, 3);
}
static void hook_helper_nested(const char *path)               /* the helper's OWN exec requests a helper (request_module for an unknown format) */
{
    if (strcmp(path, "/sbin/nestedmod") != 0) return;
    int rv = 0;
    int ok = model_request_helper(6, "/sbin/modprobe", 2, &rv);
    atomic_store(&g_hook_rv, ok ? rv : -1001); atomic_store(&g_hook_state, 3);
}

/* the umh launcher's drain reaps a helper's Linux task (wait4 sets `released`) soon after it exits */
static int umh_task_reaped(struct ltask *t)
{
    for (int i = 0; t != NULL && i < 3000; i++) { if (t->released) return 1; usleep(1000); }
    return t != NULL && t->released;
}

static void t_umh(void)
{
    struct lkl_proc_stats st;
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    int lerr, rv = 0;

    int created0 = g_kthreads_created, joined0 = g_kthreads_joined;
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    CHECK(g_umh_ops != NULL);
    /* UMH_WAIT_EXEC: completed right after the exec, with 0; the helper is a live native endpoint, a child of the umh launcher; its Linux task is NOT bound anywhere */
    umh_req_set(0, "/sbin/modprobe", 1);
    CHECK_EQ(g_umh_ops->launch(&g_req[0]), 0);
    CHECK(umh_wait_done(1));
    CHECK_EQ(g_umh_rv[0], 0); CHECK(g_umh_req[0] == &g_req[0]);
    CHECK_EQ(c_umh_prepare, 1); CHECK_EQ(c_umh_exec_done, 1);
    struct mproc *h = mproc_live_by_comm("modprobe");
    CHECK(h != NULL);
    lkl_proc_stats_get(&st); CHECK_EQ(st.live, 2); CHECK_EQ(st.endpoints_started, 2);
    struct ltask *lt_exec = NULL;
    { struct ltask *lt = NULL, *um = NULL; for (struct ltask *q = g_ltasks; q; q = q->next) { if (strcmp(q->comm, "modprobe") == 0) lt = q; if (strcmp(q->comm, "lkl-umh") == 0) um = q; }
      CHECK(lt != NULL && um != NULL); if (lt && um) { CHECK_EQ(lt->ppid, um->pid); CHECK_EQ(lt->umh_exec, 0); } lt_exec = lt; }   /* parent = the umh launcher, marker cleared */
    unsigned long long r = 0; if (h) user_cmd(h, 39, 0, &r); CHECK(r > 1);                                          /* it runs: a Linux getpid */
    if (h) user_cmd(h, 231, 0, NULL);                                  /* exits; WAIT_EXEC already completed: nothing more is signalled */
    wait_reaped(1);
    usleep(50000);
    CHECK_EQ(atomic_load(&g_umh_done_n), 1);
    /* the helper's Linux task is a child of the launcher: it is reaped when it exits although nobody waits for it (a WAIT_EXEC / NO_WAIT helper has no waits entry; the leak: an
     * apport zombie per crash under the umh launcher) */
    CHECK(umh_task_reaped(lt_exec));

    /* UMH_NO_WAIT behaves like WAIT_EXEC for the core: completed after the exec (the kernel frees the request in lkl_umh_done) */
    umh_req_set(1, "/sbin/modprobe", 0);
    CHECK_EQ(g_umh_ops->launch(&g_req[1]), 0);
    CHECK(umh_wait_done(2)); CHECK_EQ(g_umh_rv[1], 0);
    struct ltask *lt_nowait = NULL;
    for (struct ltask *q = g_ltasks; q; q = q->next) if (strcmp(q->comm, "modprobe") == 0 && q != lt_exec && !q->released && q->state != 2) lt_nowait = q;
    CHECK(lt_nowait != NULL);
    h = umh_wait_proc("modprobe"); if (h) user_cmd(h, 231, 0, NULL);
    wait_reaped(1);
    CHECK(umh_task_reaped(lt_nowait));
    /* UMH_WAIT_PROC: not completed until the helper exits; then the wait status (3 << 8) comes through the drain of the umh launcher */
    umh_req_set(2, "/sbin/modprobe", 2);
    CHECK_EQ(g_umh_ops->launch(&g_req[2]), 0);
    h = umh_wait_proc("modprobe"); CHECK(h != NULL);
    usleep(150000);
    CHECK_EQ(atomic_load(&g_umh_done_n), 2);                           /* the helper runs: no completion yet */
    if (h) user_cmd(h, 231, 3, NULL);
    CHECK(umh_wait_done(3)); CHECK_EQ(g_umh_rv[2], 3 << 8); CHECK(g_umh_req[2] == &g_req[2]);
    wait_reaped(1);

    /* exec failure: the request completes with the exec errno, no endpoint is created, the Linux task is retired */
    int rel0 = c_l_release, live0;
    lkl_proc_stats_get(&st); live0 = (int)st.live;
    umh_req_set(3, "/sbin/missing", 2);
    CHECK_EQ(g_umh_ops->launch(&g_req[3]), 0);
    CHECK(umh_wait_done(4)); CHECK_EQ(g_umh_rv[3], -2);
    lkl_proc_stats_get(&st); CHECK_EQ((int)st.live, live0);
    for (int i = 0; i < 2000 && c_l_release == rel0; i++) usleep(1000);
    CHECK_EQ(c_l_release, rel0 + 1);
    CHECK_EQ(c_umh_exec_done, c_umh_prepare);                          /* the marker is cleared on every path */

    /* pre-exec failure (sub_info->init refused): no exec at all */
    int ex0 = c_l_exec;
    atomic_store(&g_umh_prepare_rc, -13);
    umh_req_set(4, "/sbin/modprobe", 1);
    CHECK_EQ(g_umh_ops->launch(&g_req[4]), 0);
    CHECK(umh_wait_done(5)); CHECK_EQ(g_umh_rv[4], -13); CHECK_EQ(c_l_exec, ex0);
    atomic_store(&g_umh_prepare_rc, 0);
    CHECK_EQ(c_umh_exec_done, c_umh_prepare);

    /* THE NESTED CASE (Main's deadlock): SPAWN holds launcher_lock across its exec; that exec requests a WAIT_PROC helper (request_module) and waits for it.  The helper
     * must start, run, exit and complete without launcher_lock (the lkl-umh thread never takes it).  Bounded: a deadlock shows as hook state != 3 / rv -1001. */
    g_exec_hook = hook_needs_binfmt;
    atomic_store(&g_hook_state, 0); atomic_store(&g_hook_rv, 12345);
    int done0 = atomic_load(&g_umh_done_n);
    char abuf[] = "/bin/needsmod\0", ebuf[] = "K=V\0";
    struct lkl_ctl_spawn_args a; memset(&a, 0, sizeof(a));
    a.size = sizeof(a); a.path = "/bin/needsmod"; a.argv_buf = abuf; a.argv_len = sizeof(abuf) - 1; a.argc = 1; a.envp_buf = ebuf; a.envp_len = sizeof(ebuf) - 1; a.envc = 1;
    CHECK_EQ(lkl_proc_spawn(LKL_CALL_KERNEL, &a), 0);
    CHECK_EQ(atomic_load(&g_hook_state), 3); CHECK_EQ(atomic_load(&g_hook_rv), 0);        /* exit status 0 of the helper (user_cmd 231, 0) */
    CHECK_EQ(atomic_load(&g_umh_done_n), done0 + 1);
    CHECK(a.out_pid > 1); CHECK_EQ(a.out_linux_errno, 0);
    { struct mproc *s = mproc_by_pid_l(a.out_pid); CHECK(s != NULL); if (s) user_cmd(s, 231, 0, NULL); }
    g_exec_hook = NULL;
    wait_reaped(1);

    /* a helper requested by the helper-exec child itself fails fast (the kernel rule), it does not wait for the thread that is running it */
    g_exec_hook = hook_helper_nested;
    atomic_store(&g_hook_state, 0); atomic_store(&g_hook_rv, 12345);
    done0 = atomic_load(&g_umh_done_n);
    umh_req_set(7, "/sbin/nestedmod", 1);
    CHECK_EQ(g_umh_ops->launch(&g_req[7]), 0);
    CHECK(umh_wait_done(done0 + 1));
    CHECK_EQ(g_umh_rv[done0], 0);
    CHECK_EQ(atomic_load(&g_hook_state), 3); CHECK_EQ(atomic_load(&g_hook_rv), -11);       /* -EAGAIN from the nested request */
    g_exec_hook = NULL;
    h = umh_wait_proc("nestedmod"); if (h) user_cmd(h, 231, 0, NULL);
    wait_reaped(1);

    /* requests served one after another, each completed once */
    done0 = atomic_load(&g_umh_done_n);
    for (int i = 0; i < 4; i++) { umh_req_set(i, "/sbin/modprobe", 1); CHECK_EQ(g_umh_ops->launch(&g_req[i]), 0); }
    CHECK(umh_wait_done(done0 + 4));
    for (int i = 0; i < 4; i++) CHECK_EQ(g_umh_rv[done0 + i], 0);
    for (int i = 0; i < 4; i++) { h = mproc_live_by_comm("modprobe"); if (h) user_cmd(h, 231, 0, NULL); wait_reaped(5 - i - 1 > 1 ? 5 - i - 1 : 1); }

    /* many helpers in a row: none is left a zombie, the counter of live helpers returns to zero (no drain request is lost) */
    for (int i = 0; i < 20; i++) {
        struct ltask *lq = NULL;
        int d0 = atomic_load(&g_umh_done_n);
        umh_req_set(1, "/sbin/modprobe", i & 1);
        CHECK_EQ(g_umh_ops->launch(&g_req[1]), 0);
        CHECK(umh_wait_done(d0 + 1));
        for (struct ltask *q = g_ltasks; q; q = q->next) if (strcmp(q->comm, "modprobe") == 0 && !q->released && q->state != 2) lq = q;
        h = umh_wait_proc("modprobe"); if (h) user_cmd(h, 231, 0, NULL);
        wait_reaped(1);
        CHECK(lq != NULL && umh_task_reaped(lq));
    }
    int zombies = 0;
    for (struct ltask *q = g_ltasks; q; q = q->next) if (q->state == 1 && !q->released) zombies++;
    CHECK_EQ(zombies, 0);

    /* init exits; fini cancels nothing pending and the thread is joined */
    { struct mproc *init = g_mprocs; while (init && init->next) init = init->next; if (init) user_cmd(init, 231, 0, NULL); }
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK(g_umh_ops == NULL);                                          /* the kernel's launch ops are cleared at fini */
    CHECK_EQ(g_kthreads_created - created0, g_kthreads_joined - joined0);    /* every kthread (the lkl-umh thread included) was JOINED, not merely told to stop */
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);
    (void)rv;
}

/* ---- usermode helper requests cancelled at stop / DEAD (proc_umh.c proc_umh_stop) ------------------------------------------------------------------------- */
int proc_umh_stop(void);
static _Atomic int g_hold, g_hold_in;
static void hook_hold(const char *path)                        /* the first helper's exec blocks until released: later requests queue behind it */
{ if (strcmp(path, "/sbin/hold") != 0) return; atomic_store(&g_hold_in, 1); while (atomic_load(&g_hold)) usleep(1000); }
static _Atomic int g_stop_rc = -99;
static void *stop_main(void *a) { (void)a; atomic_store(&g_stop_rc, proc_umh_stop()); return NULL; }
static int umh_done_rv_of(struct lkl_umh_req *r, int from, int *rv)   /* completion value of request r among done entries from..n */
{ int n = atomic_load(&g_umh_done_n); int found = 0; for (int i = from; i < n && i < 32; i++) if (g_umh_req[i] == r) { *rv = g_umh_rv[i]; found++; } return found; }

static void t_umh_cancel(void)
{
    const char *argv[] = { "/sbin/init", NULL }, *envp[] = { NULL };
    int lerr, rv, done0;
    pthread_t th;
    atomic_store(&c_umh_bind_after_dead, 0);

    /* (a) fini/stop with requests QUEUED behind a running exec: the running one completes normally, every queued one (EXEC and PROC) completes with -ECANCELED (125),
     * exactly once, the umh thread is joined, the launch ops are cleared and nothing leaks */
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    atomic_store(&g_hold, 1); atomic_store(&g_hold_in, 0); atomic_store(&g_stop_rc, -99); g_exec_hook = hook_hold;
    umh_req_set(0, "/sbin/hold", 1);
    CHECK_EQ(g_umh_ops->launch(&g_req[0]), 0);
    for (int i = 0; i < 3000 && !atomic_load(&g_hold_in); i++) usleep(1000);
    CHECK(atomic_load(&g_hold_in));                            /* the umh thread is inside request 0's exec */
    umh_req_set(1, "/sbin/modprobe", 1); umh_req_set(2, "/sbin/modprobe", 2); umh_req_set(3, "/sbin/modprobe", 0);
    for (int i = 1; i <= 3; i++) CHECK_EQ(g_umh_ops->launch(&g_req[i]), 0);
    done0 = atomic_load(&g_umh_done_n);
    pthread_create(&th, NULL, stop_main, NULL);
    usleep(150000);
    CHECK_EQ(atomic_load(&g_stop_rc), -99);                    /* stop waits for the thread that is inside the exec */
    CHECK_EQ(atomic_load(&g_umh_done_n), done0);               /* nothing completed yet */
    atomic_store(&g_hold, 0);
    pthread_join(th, NULL);
    CHECK_EQ(atomic_load(&g_stop_rc), 0);
    CHECK_EQ(atomic_load(&g_umh_done_n), done0 + 4);           /* 0 (running one) + 3 cancelled, each completed exactly once */
    CHECK_EQ(umh_done_rv_of(&g_req[0], done0, &rv), 1); CHECK_EQ(rv, 0);
    for (int i = 1; i <= 3; i++) { CHECK_EQ(umh_done_rv_of(&g_req[i], done0, &rv), 1); CHECK_EQ(rv, -125); }
    CHECK(g_umh_ops == NULL);                                  /* the kernel's launch ops are cleared: no new request after stop */
    CHECK_EQ(c_linux_after_dead, 0); if (c_linux_after_dead) fprintf(stderr, "linux call after DEAD: %s\n", g_after_dead_fn);
    g_exec_hook = NULL;
    { struct mproc *h = umh_wait_proc("hold"); CHECK(h != NULL); if (h) user_cmd(h, 231, 0, NULL); }
    wait_reaped(1);
    { struct mproc *init = g_mprocs; while (init && init->next) init = init->next; if (init) user_cmd(init, 231, 0, NULL); }
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);                              /* the second stop (from fini) is a no-op */
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);

    /* (b) a UMH_WAIT_PROC helper still RUNNING at stop: its waiter is completed with -ECANCELED (the caller of call_usermodehelper_exec must not sleep for ever) */
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    umh_req_set(0, "/sbin/modprobe", 2);
    done0 = atomic_load(&g_umh_done_n);
    CHECK_EQ(g_umh_ops->launch(&g_req[0]), 0);
    struct mproc *h = umh_wait_proc("modprobe"); CHECK(h != NULL);
    usleep(100000);
    CHECK_EQ(atomic_load(&g_umh_done_n), done0);               /* running: not completed */
    CHECK_EQ(proc_umh_stop(), 0);
    CHECK_EQ(atomic_load(&g_umh_done_n), done0 + 1);
    CHECK_EQ(umh_done_rv_of(&g_req[0], done0, &rv), 1); CHECK_EQ(rv, -125);
    if (h) user_cmd(h, 231, 0, NULL);                          /* its exit after the stop must not complete anything again */
    wait_reaped(1);
    usleep(50000);
    CHECK_EQ(atomic_load(&g_umh_done_n), done0 + 1);
    { struct mproc *init = g_mprocs; while (init && init->next) init = init->next; if (init) user_cmd(init, 231, 0, NULL); }
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);

    /* (c) DEAD with requests queued behind a running exec and a PROC waiter alive: no Linux call after DEAD (nobody completes them: there is nobody to wake), nothing leaks,
     * nothing parks, fini succeeds */
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    umh_req_set(4, "/sbin/modprobe", 2);
    CHECK_EQ(g_umh_ops->launch(&g_req[4]), 0);
    h = umh_wait_proc("modprobe"); CHECK(h != NULL);           /* a PROC waiter exists */
    atomic_store(&g_hold, 1); atomic_store(&g_hold_in, 0); g_exec_hook = hook_hold;
    umh_req_set(0, "/sbin/hold", 1);
    CHECK_EQ(g_umh_ops->launch(&g_req[0]), 0);
    for (int i = 0; i < 3000 && !atomic_load(&g_hold_in); i++) usleep(1000);
    CHECK(atomic_load(&g_hold_in));
    umh_req_set(1, "/sbin/modprobe", 1); umh_req_set(2, "/sbin/modprobe", 2);
    CHECK_EQ(g_umh_ops->launch(&g_req[1]), 0); CHECK_EQ(g_umh_ops->launch(&g_req[2]), 0);
    done0 = atomic_load(&g_umh_done_n);
    atomic_store(&g_dead, 1);                                  /* Linux panic / HALT */
    atomic_store(&g_hold, 0);
    usleep(300000);                                            /* the umh thread leaves the held exec and DROPS the queued requests (before fini asks it to stop) */
    CHECK_EQ(atomic_load(&c_umh_bind_after_dead), 0);          /* ... without serving them: no Linux call for a queued request after DEAD */
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_linux_after_dead, 0); if (c_linux_after_dead) fprintf(stderr, "linux call after DEAD: %s\n", g_after_dead_fn);
    CHECK_EQ(atomic_load(&c_umh_bind_after_dead), 0);
    CHECK_EQ(atomic_load(&g_umh_done_n), done0);               /* no completion after DEAD */
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);
    CHECK_EQ(c_stack_alloc, c_stack_free); CHECK_EQ(c_mm_create, c_mm_destroy);
    atomic_store(&g_dead, 0);
    g_exec_hook = NULL;

    /* (d) DEAD, and fini asks the umh thread to stop WHILE it is still inside the held exec: the requests still queued are leftovers of the stop (not popped by the
     * thread: it sees `stopping`) and must NOT be completed (nobody to wake, no Linux call) */
    fixture_up();
    CHECK_EQ(lkl_proc_start_init("/sbin/init", argv, envp, &lerr), 0);
    atomic_store(&g_hold, 1); atomic_store(&g_hold_in, 0); g_exec_hook = hook_hold;
    umh_req_set(0, "/sbin/hold", 1);
    CHECK_EQ(g_umh_ops->launch(&g_req[0]), 0);
    for (int i = 0; i < 3000 && !atomic_load(&g_hold_in); i++) usleep(1000);
    CHECK(atomic_load(&g_hold_in));
    umh_req_set(1, "/sbin/modprobe", 1); umh_req_set(2, "/sbin/modprobe", 2);
    CHECK_EQ(g_umh_ops->launch(&g_req[1]), 0); CHECK_EQ(g_umh_ops->launch(&g_req[2]), 0);
    done0 = atomic_load(&g_umh_done_n);
    atomic_store(&g_dead, 1);
    atomic_store(&g_stop_rc, -99);
    pthread_create(&th, NULL, stop_main, NULL);                /* proc_umh_stop: sets stopping, blocks joining the thread inside the exec */
    usleep(300000);
    CHECK_EQ(atomic_load(&g_stop_rc), -99);
    atomic_store(&g_hold, 0);                                  /* the thread returns from the exec, sees `stopping`, leaves the queue to the stop */
    pthread_join(th, NULL);
    CHECK_EQ(atomic_load(&g_stop_rc), 0);
    CHECK_EQ(atomic_load(&c_umh_bind_after_dead), 0);
    CHECK_EQ(atomic_load(&g_umh_done_n), done0);               /* leftovers after DEAD are not completed */
    CHECK_EQ(c_linux_after_dead, 0); if (c_linux_after_dead) fprintf(stderr, "linux call after DEAD: %s\n", g_after_dead_fn);
    CHECK_EQ(drain_dead_until_fini(8000), 0);
    CHECK_EQ(c_parked, 0);
    CHECK_EQ(g_kthreads_live, 0); CHECK_EQ(g_mem_out, 0);
    atomic_store(&g_dead, 0);
    g_exec_hook = NULL;
}

/* the LDT ops carry the tunable the loader read (kabi LDT_MAX) to the Linux side */
void proc_ldt_register(void);
static void t_ldt_ops(void)
{
    uint32_t saved = lkl_core_kabi.k_LDT_MAX;
    static const uint32_t vals[] = { 512, 0, 1024, 8192 };

    for (unsigned i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
        int before = g_ldt_regs;

        lkl_core_kabi.k_LDT_MAX = vals[i];
        proc_ldt_register();
        CHECK_EQ(g_ldt_regs, before + 1);
        CHECK_EQ(g_ldt_max_seen, vals[i]);
        CHECK_EQ(g_ldt_cs_seen, lkl_core_kabi.k_UCODESEL);
        CHECK_EQ(g_ldt_ss_seen, lkl_core_kabi.k_UDATASEL);
    }
    lkl_core_kabi.k_LDT_MAX = saved;
}

/* membarrier(2): the host barrier is registered only with the optional smp_rendezvous import, and it is ONE IPI rendezvous with an action and no setup/teardown */
static int g_rv_calls; static void *g_rv_setup, *g_rv_teardown, *g_rv_action; static void *g_rv_arg;
static void m_smp_rendezvous(void (*setup)(void *), void (*action)(void *), void (*teardown)(void *), void *arg)
{
    g_rv_calls++; g_rv_setup = (void *)setup; g_rv_action = (void *)action; g_rv_teardown = (void *)teardown; g_rv_arg = arg;
    if (action) action(arg);
}
void proc_membarrier_register(void);
static void t_membarrier(void)
{
    void (*saved)(void (*)(void *), void (*)(void *), void (*)(void *), void *) = lkl_core_imports.smp_rendezvous;
    int before = g_mb_regs;

    lkl_core_imports.smp_rendezvous = NULL;                         /* older loader / PS5 until bound: nothing registered (NULL ops), QUERY reports no command */
    proc_membarrier_register();
    CHECK_EQ(g_mb_regs, before + 1);
    CHECK(g_mb_ops == NULL);
    lkl_core_imports.smp_rendezvous = m_smp_rendezvous;
    proc_membarrier_register();
    CHECK_EQ(g_mb_regs, before + 2);
    CHECK(g_mb_ops != NULL && g_mb_ops->host_barrier != NULL);
    g_rv_calls = 0;
    g_mb_ops->host_barrier();
    CHECK_EQ(g_rv_calls, 1);                                        /* exactly one rendezvous per barrier */
    CHECK(g_rv_setup == NULL && g_rv_teardown == NULL);             /* nothing to wait for besides the IPI itself */
    CHECK(g_rv_action != NULL);                                     /* an action: every CPU runs it in IPI context */
    lkl_core_imports.smp_rendezvous = saved;
}

/* the guest's CPU view: set_affinity confines the target's native thread through cpuset_setthread (virtual CPU i = host CPU i); nothing to confine with one virtual CPU or without the import */
static int g_cs_calls, g_cs_tid, g_cs_ret; static unsigned long long g_cs_mask[32];
static int m_cpuset_setthread(int id, void *mask)
{
    g_cs_calls++; g_cs_tid = id; memcpy(g_cs_mask, mask, sizeof(g_cs_mask));
    return g_cs_ret;
}
void proc_cpu_register(void);
static void t_cpu_ops(void)
{
    struct thread td;
    unsigned long owner = (unsigned long)&td;
    int (*saved)(int, void *) = lkl_core_imports.cpuset_setthread;
    lkl_u32 saved_vcpus = proc_g.vcpus;

    memset(&td, 0, sizeof(td)); td.td_tid = 4242;
    g_cpu_ops = NULL;
    proc_cpu_register();
    CHECK(g_cpu_ops != NULL && g_cpu_ops->host_cpu != NULL && g_cpu_ops->set_affinity != NULL);
#ifdef LKL_SMP
    CHECK(g_cpu_ops->owner_tid != NULL);
    owner = g_cpu_ops->owner_tid(owner);
    CHECK_EQ(owner, 4242);
    CHECK_EQ(g_cpu_ops->owner_tid(0), 0);
#endif
    proc_g.vcpus = 4; lkl_core_imports.cpuset_setthread = m_cpuset_setthread; g_cs_calls = 0; g_cs_ret = 0;
    CHECK_EQ(g_cpu_ops->set_affinity(owner, 0x6), 0);
    CHECK_EQ(g_cs_calls, 1); CHECK_EQ(g_cs_tid, 4242); CHECK(g_cs_mask[0] == 0x6); CHECK(g_cs_mask[1] == 0 && g_cs_mask[31] == 0);
    g_cs_ret = 22;                                                   /* FreeBSD EINVAL (no allowed CPU): a Linux errno comes back */
    CHECK_EQ(g_cpu_ops->set_affinity(owner, 0x80), -22);
    g_cs_ret = 0; g_cs_calls = 0;
    proc_g.vcpus = 1;                                                /* --one-host-cpu or a one-CPU host: nothing to confine */
    CHECK_EQ(g_cpu_ops->set_affinity(owner, 0x1), -38 /* LINUX ENOSYS, not FreeBSD's 78 */); CHECK_EQ(g_cs_calls, 0);
    proc_g.vcpus = 4; lkl_core_imports.cpuset_setthread = NULL;      /* the PS5 / an older loader: recorded by the guest, not enforced */
    CHECK_EQ(g_cpu_ops->set_affinity(owner, 0x1), -38);
    CHECK_EQ(g_cpu_ops->set_affinity(0, 0x1), -38);
    /* errno contract with the Linux kernel: ops return LINUX errnos; an unbound ldt_set is -ENOSYS (38), never FreeBSD's 78 (= Linux EREMCHG) */
    { void *save_ldt = (void *)lkl_core_imports.ldt_set; int e; lkl_core_imports.ldt_set = NULL; CHECK(g_ldt_ops != NULL); g_log_buf[0] = 0; e = g_ldt_ops->apply(&td, 0, 1, NULL); CHECK_EQ(e, -38);
      CHECK(strstr(g_log_buf, "core: ldt_set not bound") != NULL);                    /* the ring names the cause of the ELF32 exec kill the PS5 showed (vec unresumable fault, no cause) */
      g_log_buf[0] = 0; e = g_ldt_ops->apply(&td, 0, 1, NULL); CHECK_EQ(e, -38); CHECK_EQ(g_log_buf[0], 0);   /* once */
      g_log_buf[0] = 0; e = g_ldt_ops->apply(NULL, 0, 1, NULL); CHECK_EQ(e, -38); CHECK_EQ(g_log_buf[0], 0);
      lkl_core_imports.ldt_set = (void *)save_ldt; }
    lkl_core_imports.cpuset_setthread = saved; proc_g.vcpus = saved_vcpus;
}

#ifdef PROC_RETRY_TEST_ONLY
/* The Linux parent can fork the next child immediately after its waitpid, while native address-space retirement is still queued.  A simulated 8-vmspace host must never see more than 8 live native
 * processes even during 80 serial fork/exit cycles (fork1 ENOMEM waits for retirement); a permanent ENOMEM stays bounded and is counted exactly once.  A vmspace_exec ENOMEM is NOT retried like
 * that: it loses a page-table-pool page every time (t_vmspace_pasid_storm). */
static void t_native_vm_retry(void)
{
    struct mproc *init = start_init();
    struct lkl_proc_stats st;
    unsigned long long pid;
    int fork0 = c_fork1, vm0 = c_vmspace_exec;

    atomic_store(&g_retry_fork1_left, 2);
    user_cmd(init, 56, 0, &pid);
    CHECK(pid > 1 && pid < (unsigned long long)-4095);
    struct mproc *child = mp_by_lpid_wait((int)pid);
    CHECK(child != NULL);
    if (child) user_cmd(child, 231, 0, NULL);
    wait_reaped(1);
    lkl_proc_stats_get(&st);
    CHECK_EQ(c_fork1, fork0 + 3); CHECK_EQ(c_vmspace_exec, vm0 + 1);
    CHECK_EQ(st.fork1_retries, 2); CHECK_EQ(st.vmspace_retries, 0);
    CHECK_EQ(st.fork1_retry_failed, 0); CHECK_EQ(st.vmspace_retry_failed, 0);
    {   /* Another native failure is not a PASID retirement request. */
        int before = c_fork1;
        g_fail_fork1 = 35;
        user_cmd(init, 56, 0, &pid);
        CHECK_EQ(pid, (unsigned long long)-12);
        g_fail_fork1 = 0;
        CHECK_EQ(c_fork1, before + 1);
        lkl_proc_stats_get(&st);
        CHECK_EQ(st.fork1_retries, 2);
    }

    g_native_limit = 8;
    g_native_reap_delay_us = 40000;
    for (int i = 0; i < 80; i++) {
        user_cmd(init, 56, 0, &pid);
        CHECK(pid > 1 && pid < (unsigned long long)-4095);
        child = mp_by_lpid_wait((int)pid);
        CHECK(child != NULL);
        if (child) user_cmd(child, 231, 0, NULL);
        lkl_proc_stats_get(&st);
        CHECK(st.live <= 8);
    }
    CHECK(g_native_live_peak <= 8);
    lkl_proc_stats_get(&st);
    CHECK(st.fork1_retries > 2);
    CHECK_EQ(st.fork1_retry_failed, 0);
    g_native_reap_delay_us = 0;
    wait_reaped(1);

    /* The final refusal is reported instead of trapping the guest forever. */
    g_fail_fork1 = 12;
    user_cmd(init, 56, 0, &pid);
    CHECK_EQ(pid, (unsigned long long)-12);
    g_fail_fork1 = 0;
    g_fail_vmspace_exec = 12;
    {
        const int vmx = c_vmspace_exec;

        user_cmd(init, 56, 0, &pid);
        CHECK_EQ(pid, (unsigned long long)-12);
        CHECK_EQ(c_vmspace_exec, vmx + 1);                               /* one call, the loss is counted ... */
        CHECK_EQ(atomic_load(&g_pool_leaked), 1);
    }
    g_fail_vmspace_exec = 0;
    wait_reaped(1);
    lkl_proc_stats_get(&st);
    CHECK_EQ(st.fork1_retry_failed, 1); CHECK_EQ(st.vmspace_retry_failed, 0);
    CHECK(st.fork1_retries >= 13); CHECK_EQ(st.vmspace_retries, 0);    /* ... and no second call: a vmspace_exec ENOMEM is never retried (the old loop made 11 more) */
    CHECK_EQ(st.vmspace_leaked, 1);
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}

/* Sony's PASID table (docs/ps5_p3/endpoint_readiness.md 5.1, core/target/ps5/ps5_pasid.h): every vmspace Sony makes, the fork1 child's copy and the exec'd one, is bound to one of 192 PASIDs, and a vmspace made with
 * none free loses a page of Sony's page-table pool.  2026-12-17: an sh loop forked ~500 times a second, ~2800 vmspace_exec calls failed (the old loop repeated each up to 11 times), ~2800 pool pages were lost,
 * the pool ran empty and Sony's kernel panicked.  The mock table has PASIDS entries, OTHERS of them held by Sony's own processes: guest processes must hold none, however many there are, nothing may be lost
 * to a full table, a creation may only be refused by reading the table (no call into Sony), and a failed vmspace_exec is never repeated. */
static void pasid_release_others(void *count)                  /* the first wait of a creation for a PASID: Sony's other processes release theirs */
{
    atomic_fetch_sub(&g_pasid_used, (int)(long)count);
}
static int pasid_fork(struct mproc *init, struct mproc **kid)  /* one fork of init: 0 (+ the child), or -ENOMEM */
{
    unsigned long long pid;

    user_cmd(init, 56, 0, &pid);
    if (pid == (unsigned long long)-12)
        return -12;
    CHECK(pid > 1 && pid < (unsigned long long)-4095);
    *kid = mp_by_lpid_wait((int)pid);
    CHECK(*kid != NULL);
    return *kid != NULL ? 0 : -1;
}
static void t_vmspace_pasid_storm(void)
{
    enum { PASIDS = 8, OTHERS = 3, KIDS = 60, CYCLES = 400 };
    struct mproc *init = start_init(), *kid[KIDS], *extra = NULL;
    struct lkl_proc_stats st;
    int i, calls, forks;

    atomic_store(&g_pasid_limit, PASIDS);
    atomic_store(&g_pasid_used, OTHERS);

    /* No ceiling: 60 live guest processes against a table of 8 (5 free), every one made, none holding a PASID */
    for (i = 0; i < KIDS; i++)
        CHECK_EQ(pasid_fork(init, &kid[i]), 0);
    CHECK_EQ(atomic_load(&g_pasid_used), OTHERS);
    CHECK_EQ(atomic_load(&g_pool_leaked), 0);
    lkl_proc_stats_get(&st);
    CHECK_EQ(st.live, KIDS + 1); CHECK_EQ(st.vmspace_pasid_dropped, 2 * KIDS);          /* the fork copy's and the exec'd vmspace's, each of the 60 */
    CHECK_EQ(st.vmspace_leaked, 0); CHECK_EQ(st.vmspace_pasid_waits, 0); CHECK_EQ(st.vmspace_pasid_free, PASIDS - OTHERS);

    /* The storm: fork and exit, fork and exit */
    for (i = 0; i < CYCLES; i++) {
        CHECK_EQ(pasid_fork(init, &extra), 0);
        if (extra != NULL)
            user_cmd(extra, 231, 0, NULL);
    }
    wait_reaped(KIDS + 1);
    CHECK_EQ(atomic_load(&g_pasid_used), OTHERS);
    CHECK_EQ(atomic_load(&g_pool_leaked), 0);
    CHECK_EQ(atomic_load(&c_fork_copy_bound), 0);

    /* An execve is a new vmspace too */
    lkl_proc_stats_get(&st);
    calls = (int)st.vmspace_pasid_dropped;
    user_cmd(kid[0], 59, 0, NULL);
    CHECK_EQ(atomic_load(&g_pasid_used), OTHERS);
    lkl_proc_stats_get(&st);
    CHECK_EQ((int)st.vmspace_pasid_dropped, calls + 1); CHECK_EQ(st.execs, 1);

    /* One free PASID is enough: the fork copy takes it and gives it back before the exec asks for one */
    atomic_store(&g_pasid_used, PASIDS - 1);
    CHECK_EQ(pasid_fork(init, &extra), 0);
    CHECK_EQ(atomic_load(&g_pasid_used), PASIDS - 1);
    CHECK_EQ(atomic_load(&g_pool_leaked), 0);
    user_cmd(extra, 231, 0, NULL);
    wait_reaped(KIDS + 1);

    /* Sony's own processes hold every PASID: no call into Sony is made at all, the fork fails after the bounded wait, nothing is lost */
    atomic_store(&g_pasid_used, PASIDS);
    calls = c_vmspace_exec; forks = c_fork1;
    for (i = 0; i < 5; i++)
        CHECK_EQ(pasid_fork(init, &extra), -12);
    CHECK_EQ(c_fork1, forks); CHECK_EQ(c_vmspace_exec, calls);
    CHECK_EQ(atomic_load(&g_pool_leaked), 0);
    lkl_proc_stats_get(&st);
    CHECK(st.vmspace_pasid_waits >= 5 * 11); CHECK_EQ(st.vmspace_retry_failed, 5); CHECK_EQ(st.vmspace_pasid_free, 0);
    /* ... and a creation that waits goes through when they let go */
    g_vm_pause_cookie = (void *)(long)PASIDS; g_vm_pause_hook = pasid_release_others;
    CHECK_EQ(pasid_fork(init, &extra), 0);
    CHECK(g_vm_pause_hook == NULL);
    CHECK_EQ(atomic_load(&g_pasid_used), 0);
    CHECK_EQ(atomic_load(&g_pool_leaked), 0);
    user_cmd(extra, 231, 0, NULL);
    wait_reaped(KIDS + 1);

    /* A race (another PASID user took the last one between the read and the call) still loses one page, once: the fork fails, vmspace_exec is not called again */
    atomic_store(&g_pasid_used, OTHERS);
    g_fail_vmspace_exec = 12;
    calls = c_vmspace_exec;
    lkl_proc_stats_get(&st);
    CHECK_EQ(pasid_fork(init, &extra), -12);
    g_fail_vmspace_exec = 0;
    CHECK_EQ(c_vmspace_exec, calls + 1);
    CHECK_EQ(atomic_load(&g_pool_leaked), 1);
    wait_reaped(KIDS + 1);

    for (i = 0; i < KIDS; i++)
        user_cmd(kid[i], 231, 0, NULL);
    wait_reaped(1);
    CHECK_EQ(atomic_load(&g_pasid_used), OTHERS);                                       /* the guest gave nothing back at exit because it held nothing */
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0); CHECK_EQ(g_kthreads_live, 0);
}
#endif

#ifdef PROC_TEST_PF_EXIT_RACE
/* The real PF endpoint walker runs on a raw sampler thread. Pause after
 * resolving td_emuldata, let the endpoint exit and unlink, then resume its
 * ktask read while tdfind still holds the native process mutex. */
static pthread_mutex_t pf_sample_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pf_sample_c = PTHREAD_COND_INITIALIZER;
static void *pf_sample_td;
static int pf_sample_entered, pf_sample_resume;
extern void lkl_proc_pf_sample(uint64_t tick);

uint64_t lkl_pf_now_ns(void) { return 1; }
uint64_t lkl_pf_tsc_ns(uint64_t tsc) { (void)tsc; return 1; }
uint32_t lkl_pf_btid(void) { return 0; }
void lkl_pf_thread_cpu_tick(unsigned role) { (void)role; }
uint32_t lkl_pf_td_tid(unsigned long td) { (void)td; return 0; }
int lkl_pf_active(void) { return 0; }
int lkl_pf_on(uint64_t t) { (void)t; return 1; }
uint64_t lkl_pf_window(uint64_t t) { (void)t; return 0; }
static int pf_target_all;
int lkl_pf_target_for(const struct lkl_ktask *kt) { (void)kt; return pf_target_all; }
long lkl_ext_user_syscall_pf(void *task, struct lkl_vec_regs *regs,
                             struct lkl_pf_sys_stages *pf)
{ (void)pf; return lkl_ext_user_syscall(task, regs); }
long lkl_ext_user_page_fault_pf(void *task, lkl_u64 address, lkl_u32 error_code,
                                struct lkl_vec_regs *regs, struct lkl_pf_fault *pf)
{ (void)pf; return lkl_ext_user_page_fault(task, address, error_code, regs); }
int lkl_pf_target_td(void *td) { (void)td; return 0; }
int lkl_pf_current_target(void) { return 0; }
void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                uint64_t a, uint64_t b, uint64_t c)
{ (void)kind; (void)tid; (void)t0; (void)t1; (void)a; (void)b; (void)c; }
int lkl_pf_sample_bundle(uint64_t t0, uint64_t t1, unsigned ordinal, int error)
{ (void)t0; (void)t1; (void)ordinal; (void)error; return 1; }
void lkl_pf_sample_drop(uint64_t t, unsigned count) { (void)t; (void)count; }
uint64_t lkl_pf_path(uint64_t t, const char *path)
{ (void)t; (void)path; return 0; }

void proc_test_pf_after_ktask(void *td)
{
    if (td != pf_sample_td)
        return;
    pthread_mutex_lock(&pf_sample_m);
    pf_sample_entered = 1;
    pthread_cond_broadcast(&pf_sample_c);
    while (!pf_sample_resume)
        pthread_cond_wait(&pf_sample_c, &pf_sample_m);
    pthread_mutex_unlock(&pf_sample_m);
}

static atomic_int pf_snapshot_stop, pf_snapshot_passes;

static void *pf_snapshot_main(void *unused)
{
    struct lkl_snap_task tasks[32];

    (void)unused;
    while (!atomic_load(&pf_snapshot_stop)) {
        lkl_proc_snapshot_tasks(tasks, 32);
        atomic_fetch_add(&pf_snapshot_passes, 1);
        usleep(1000);
    }
    return NULL;
}

static void *pf_sample_main(void *unused)
{
    (void)unused;
    lkl_proc_pf_sample(lkl_pf_now_ns());
    return NULL;
}

static struct lkl_stutter_thread pf_stutter_seen;
static int pf_stutter_n;

static void pf_stutter_one(void *ctx, const struct lkl_stutter_thread *t)
{
    (void)ctx;
    pf_stutter_seen = *t;
    pf_stutter_n++;
}

/* The stutter sampler: a target thread in user mode is read from its native thread (state, CPU, the last entry frame's user rip); others are not listed. */
static void t_pf_stutter(struct mproc *init)
{
    init->t.td_state = LKL_TARGET_TDS_RUNNING;
    init->tf.tf_cs = 0x43;
    init->tf.tf_rip = 0x401234;
    lkl_proc_stutter_sample(pf_stutter_one, NULL);
    CHECK_EQ(pf_stutter_n, 0);
    pf_target_all = 1;
    lkl_proc_stutter_sample(pf_stutter_one, NULL);
    CHECK_EQ(pf_stutter_n, 1);
    CHECK_EQ(pf_stutter_seen.tid, 1);
    CHECK_EQ(pf_stutter_seen.state, LKL_STUTTER_RUNNING);
    CHECK_EQ(pf_stutter_seen.rip, 0x401234);
    init->t.td_state = 0;
    lkl_proc_stutter_sample(pf_stutter_one, NULL);
    CHECK_EQ(pf_stutter_seen.state, LKL_STUTTER_OFF);
    pf_target_all = 0;
}

static void t_pf_exit_race(void)
{
    struct mproc *init = start_init(), *child;
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep = NULL;
    unsigned long long child_tid = 0;
    struct ucmd exit_cmd;
    pthread_t sample;

    t_pf_stutter(init);
    user_cmd(init, 56, 0, &child_tid);
    child = mp_by_lpid_wait((int)child_tid);
    CHECK(child != NULL);
    if (!child)
        return;
    pf_sample_td = &child->t;
    CHECK_EQ(pthread_create(&sample, NULL, pf_sample_main, NULL), 0);
    pthread_mutex_lock(&pf_sample_m);
    for (int i = 0; i < 5000 && !pf_sample_entered; i++) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 1000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&pf_sample_c, &pf_sample_m, &until);
    }
    CHECK(pf_sample_entered);
    pthread_mutex_unlock(&pf_sample_m);
    proc_lock();
    for (pr = proc_g.live; pr && !ep; pr = pr->next)
        for (struct lkl_endpoint *candidate = pr->eps; candidate; candidate = candidate->enext)
            if (candidate->td == &child->t) { ep = candidate; break; }
    CHECK(ep != NULL);
    if (ep)
        CHECK_EQ(__atomic_load_n(&ep->refs, __ATOMIC_ACQUIRE), 2);
    proc_unlock();
    ucmd_start(&exit_cmd, child, 231, 0);
    for (int i = 0; i < 5000; i++) {
        int linked = 0;
        proc_lock();
        for (pr = proc_g.live; pr; pr = pr->next)
            for (struct lkl_endpoint *candidate = pr->eps; candidate; candidate = candidate->enext)
                linked |= candidate->td == &child->t;
        proc_unlock();
        if (!linked) break;
        usleep(1000);
    }
    usleep(10000); /* old walker: endpoint_exit has freed kt despite tdfind's proc mutex */
    pthread_mutex_lock(&pf_sample_m);
    pf_sample_resume = 1;
    pthread_cond_broadcast(&pf_sample_c);
    pthread_mutex_unlock(&pf_sample_m);
    pthread_join(sample, NULL);
    ucmd_join(&exit_cmd);
    wait_reaped(1);
    /* Window-open and printer snapshots run on raw host threads while
     * successive children exit; exercise the real two-phase core snapshot
     * with its endpoint pins and checked guest handle queries. */
    atomic_store(&pf_snapshot_stop, 0);
    atomic_store(&pf_snapshot_passes, 0);
    CHECK_EQ(pthread_create(&sample, NULL, pf_snapshot_main, NULL), 0);
    for (int i = 0; i < 32; i++) {
        unsigned long long pid = 0;
        struct mproc *next;

        user_cmd(init, 56, 0, &pid);
        next = mp_by_lpid_wait((int)pid);
        CHECK(next != NULL);
        if (next)
            user_cmd(next, 231, 0, NULL);
        wait_reaped(1);
    }
    atomic_store(&pf_snapshot_stop, 1);
    pthread_join(sample, NULL);
    CHECK(atomic_load(&pf_snapshot_passes) > 0);
    user_cmd(init, 231, 0, NULL);
    wait_reaped(0);
    CHECK_EQ(lkl_proc_fini(), 0);
    CHECK_EQ(g_mem_out, 0);
}
#endif

int main(void)
{
    mock_fill_kabi(&lkl_core_kabi);
    t_ldt_ops();
    t_membarrier();
    t_cpu_ops();
    lkl_core_imports.magic = LKL_KIMPORTS_MAGIC; lkl_core_imports.version = LKL_KIMPORTS_VERSION;
    lkl_core_imports.fork1 = (void *)m_fork1; lkl_core_imports.cpu_fork_kthread_handler = (void *)m_cpu_fork_kthread_handler;
    lkl_core_imports.thread_lock_flags_ = (void *)m_thread_lock_flags; lkl_core_imports.mtx_unlock_spin_flags_ = (void *)m_unlock_spin;
    lkl_core_imports.sched_add = (void *)m_sched_add; lkl_core_imports.exit1 = (void *)m_exit1; lkl_core_imports.kern_wait6 = (void *)m_kern_wait6;
    lkl_core_imports.vmspace_exec = (void *)m_vmspace_exec; lkl_core_imports.vm_map_lock_ = (void *)m_map_lock; lkl_core_imports.vm_map_unlock_ = (void *)m_map_unlock;
    lkl_core_imports.vm_map_insert = (void *)m_vm_map_insert; lkl_core_imports.kern_sigaction = (void *)m_kern_sigaction;
    lkl_core_imports.mtx_lock_flags_ = (void *)m_mtx_lock; lkl_core_imports.mtx_unlock_flags_ = (void *)m_mtx_unlock;
    lkl_core_imports.tdfind = m_tdfind;
    lkl_core_kabi.sizeof_callout = 8;
    lkl_core_imports.callout_init = m_callout_init;
    lkl_core_imports.callout_stop_safe = m_callout_stop;
    lkl_core_imports.callout_reset_sbt_on = m_callout_reset;
    lkl_core_imports.fpugetregs = (void *)m_fpugetregs; lkl_core_imports.fpusetregs = (void *)m_fpusetregs;
    lkl_core_imports.pause_sbt = (void *)m_pause_sbt; lkl_core_imports.copyin = (void *)m_copyin; lkl_core_imports.copyinstr = (void *)m_copyinstr;
    lkl_core_imports.tdsignal = (void *)m_tdsignal;
    lkl_core_imports.kern_thr_alloc = (void *)m_kern_thr_alloc; lkl_core_imports.thread_cow_get = (void *)m_thread_cow_get;
    lkl_core_imports.thread_cow_free = (void *)m_thread_cow_free; lkl_core_imports.thread_free = (void *)m_thread_free;
    lkl_core_imports.cpu_copy_thread = (void *)m_cpu_copy_thread; lkl_core_imports.thread_link = (void *)m_thread_link;
    lkl_core_imports.sched_fork_thread = (void *)m_sched_fork_thread; lkl_core_imports.tidhash_add = (void *)m_tidhash_add;
    lkl_core_imports.kern_thr_exit = (void *)m_kern_thr_exit; lkl_core_imports.thread_single = (void *)m_thread_single;
    lkl_core_imports.crhold = (void *)m_crhold; lkl_core_imports.crfree = (void *)m_crfree; lkl_core_imports.endpoint_cred_set = (void *)m_endpoint_cred_set;
    lkl_core_imports._sleep = (void *)m_sleep; lkl_core_imports.wakeup = (void *)m_wakeup;
    lkl_core_imports.mtx_init = (void *)m_mtx_init; lkl_core_imports.mtx_destroy_ = (void *)m_mtx_destroy;
    /* imports the projection code calls (not exercised here): present, never called */
    lkl_core_imports.vm_map_remove = (void *)m_mtx_init; lkl_core_imports.vmspace_acquire_ref = (void *)m_mtx_init; lkl_core_imports.vmspace_free = (void *)m_vmspace_free;
    lkl_core_imports.pmap_enter = (void *)m_mtx_init; lkl_core_imports.pmap_remove = (void *)m_mtx_init; lkl_core_imports.pmap_protect = (void *)m_mtx_init;
    vec_test_curthread = cur_td;
    g_hops.mem_alloc = op_mem_alloc; g_hops.mem_free = op_mem_free; g_hops.sem_alloc = op_sem_alloc; g_hops.sem_free = op_sem_free;
    g_hops.sem_up = op_sem_up; g_hops.sem_down = op_sem_down; g_hops.mutex_alloc = op_mutex_alloc; g_hops.mutex_free = op_mutex_free;
    g_hops.mutex_lock = op_mutex_lock; g_hops.mutex_unlock = op_mutex_unlock; g_hops.thread_create = op_thread_create;
    g_hops.thread_join = op_thread_join; g_hops.panic = op_panic;
    lkl_core_host_ops.time = mock_host_time;
    t_td = &g_anchor_td; g_anchor_td.td_proc = &g_kproc;
    /* the Linux vector, cloned from a native one with user limits, then finished */
    memset(&g_native_vec, 0, sizeof(g_native_vec)); g_native_vec.sv_size = 500; g_native_vec.sv_table = g_native_table;
    g_native_vec.sv_minuser = 0x1000; g_native_vec.sv_maxuser = 0x800000000000ull;
    memcpy(&g_linux_vec, &g_native_vec, sizeof(g_linux_vec)); g_linux_vec.sv_table = g_linux_table;
    CHECK_EQ(lkl_vec_linux64_finish((uint8_t *)&g_linux_vec, (uint8_t *)g_linux_table, 600), 0);
    g_cfg.host_ops = &g_hops; g_cfg.linux64_vec = &g_linux_vec; g_cfg.proc_vec_inc = vec_inc; g_cfg.proc_vec_dec = vec_dec;
    g_boot_td.td_ucred = (void *)0xC0DE; g_cfg.boot_td = &g_boot_td; g_cfg.on_pid1_exit = on_pid1_exit;
#ifdef PROC_TEST_PF_EXIT_RACE
    t_pf_exit_race();
    for (int i = 0; i < 5000 && (atomic_load(&g_user_threads) != 0 || atomic_load(&g_kthreads_live) != 0); i++) usleep(1000);
    CHECK_EQ(atomic_load(&g_user_threads), 0);
    CHECK_EQ(atomic_load(&g_kthreads_live), 0);
    if (atomic_load(&g_user_threads) == 0 && atomic_load(&g_kthreads_live) == 0)
        arena_free_all();
    printf("core/proc PF exit race: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
#endif
    (void)g_spawn_td_storage;
#ifdef PROC_RETRY_TEST_ONLY
    t_native_vm_retry();
    t_vmspace_pasid_storm();
    for (int i = 0; i < 5000 && (atomic_load(&g_user_threads) != 0 || atomic_load(&g_kthreads_live) != 0); i++) usleep(1000);
    CHECK_EQ(atomic_load(&g_user_threads), 0); CHECK_EQ(atomic_load(&g_kthreads_live), 0);
    if (atomic_load(&g_user_threads) == 0 && atomic_load(&g_kthreads_live) == 0)
        arena_free_all();
    printf("core/proc native-vm retry + PASID storm: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
#endif

    t_ep_stale_put();
    t_xstate();
    t_init_and_start();
    t_spawn_wait_exit();
    t_queued_native_kick();
    t_umh();
    t_umh_cancel();
    t_exit_table();
    t_trace_proc();
    t_spawn_failures();
    t_guard_and_unsupported();
    t_concurrent_fini();
    t_threads();
    t_recycled_newborn();
    t_start_frames_end_lend();
    t_fork();
    t_prefork();
    t_creator_early_wake();
    t_exec();
    t_pid1_crash_and_wait();
    t_signals();
    t_kill9();
    t_dead_drain();
    t_pmap_baseline();
    t_release_retry();
    t_dead_mixed();
    t_reaper_late_start();
    t_thread_start_vs_exit();
    t_thread_start_vs_premature_zombie();
    t_thread_start_dead();
    t_thread_start_dead_in_body();
    t_reaper_frames();
    t_dead_orphan_and_sweep();
    t_thread_detach_dead();
    t_dead_sweep_signals_the_process_thread();
    t_kthread_cleanup_dead();
    t_reaper_lock_unwind();
    t_snapshot();
    /* Whole fixture quiescent?  Then (and only then) release the retained mock objects; the core's own accounting was asserted above. */
    for (int i = 0; i < 5000 && (atomic_load(&g_user_threads) != 0 || atomic_load(&g_kthreads_live) != 0); i++) usleep(1000);
    CHECK_EQ(atomic_load(&g_user_threads), 0); CHECK_EQ(atomic_load(&g_kthreads_live), 0);
    if (atomic_load(&g_user_threads) == 0 && atomic_load(&g_kthreads_live) == 0)
        arena_free_all();
#ifdef PROC_TEST_LEAK_MUTANT
    { void *volatile leak = malloc(4096); leak = NULL; (void)leak; }   /* a deliberate leak (pointer dropped): LeakSanitizer must still report it (run.sh --leak-mutant) */
#endif
    printf("core/proc host test (%s): %d checks, %d failed\n",
#ifdef MOCK_14
           "14.4 layouts",
#else
           "11.4 layouts",
#endif
           g_checks, g_failed);
    return g_failed ? 1 : 0;
}
