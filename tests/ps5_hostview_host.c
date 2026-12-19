/* Host test of core/target/ps5/ps5_hostview.c: the user's view (the controller's root / jail root vnodes and credentials) under a calling thread, on a mock kernel made of byte
 * arrays at the layout the firmware IDs describe.  No firmware, no libc beyond the test's own. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ps5_hostview.h"

#define OFF_TD_PROC 0x8
#define OFF_TD_UCRED 0x140
#define OFF_P_FD 0x48
#define OFF_P_UCRED 0x40
#define OFF_FD_RDIR 0x10
#define OFF_FD_JDIR 0x18

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

struct obj { long refs; };                       /* a vnode or credential: only its reference count matters */
struct kproc { unsigned char proc[0x100]; unsigned char fdesc[0x40]; };
struct kthread { unsigned char td[0x200]; };

static int lock_busy, on_list_all = 1;
static __thread int in_lock;
static int list_lk;
static void *controller_proc;
static void *listed_other;

static int m_lock(void) { if (lock_busy) return 0; while (__atomic_exchange_n(&list_lk, 1, __ATOMIC_ACQUIRE)) ; in_lock = 1; return 1; }
static void m_unlock(void) { in_lock = 0; __atomic_store_n(&list_lk, 0, __ATOMIC_RELEASE); }
static int m_on_list(void *p) { CHECK(in_lock); return on_list_all || p == listed_other; }
static void *m_controller(void) { return controller_proc; }
static void m_vref(void *vp) { __atomic_add_fetch(&((struct obj *)vp)->refs, 1, __ATOMIC_SEQ_CST); }
static void m_vrele(void *vp) { CHECK(!in_lock); __atomic_sub_fetch(&((struct obj *)vp)->refs, 1, __ATOMIC_SEQ_CST); }
static void *m_crhold(void *c) { __atomic_add_fetch(&((struct obj *)c)->refs, 1, __ATOMIC_SEQ_CST); return c; }
static void m_crfree(void *c) { CHECK(!in_lock); __atomic_sub_fetch(&((struct obj *)c)->refs, 1, __ATOMIC_SEQ_CST); }

static void *g(void *base, unsigned off) { return *(void **)((char *)base + off); }
static void s(void *base, unsigned off, void *v) { *(void **)((char *)base + off) = v; }

static void env_set(int on)
{
    struct ps5_hv_env e;

    memset(&e, 0, sizeof(e));
    e.list_lock = m_lock; e.list_unlock = m_unlock; e.on_list = m_on_list; e.controller = m_controller;
    e.vref = m_vref; e.vrele = m_vrele; e.crhold = m_crhold; e.crfree = m_crfree;
    e.off_td_proc = OFF_TD_PROC; e.off_td_ucred = OFF_TD_UCRED; e.off_p_fd = OFF_P_FD; e.off_p_ucred = OFF_P_UCRED;
    e.off_fd_rdir = OFF_FD_RDIR; e.off_fd_jdir = OFF_FD_JDIR;
    ps5_hostview_set_env(on ? &e : (const struct ps5_hv_env *)0);
}

static struct obj R = { 1 }, J = { 1 }, C = { 1 };               /* the controller's root, jail root, credentials */
static struct obj A = { 1 }, B = { 1 }, U = { 1 };               /* the caller's own */
static struct kproc ctl, mine;
static struct kthread td;

static void mk_proc(struct kproc *p, struct obj *rd, struct obj *jd, struct obj *cr)
{
    memset(p, 0, sizeof(*p));
    s(p->proc, OFF_P_FD, p->fdesc);
    s(p->proc, OFF_P_UCRED, cr);
    s(p->fdesc, OFF_FD_RDIR, rd);
    s(p->fdesc, OFF_FD_JDIR, jd);
}

static void mk_td(struct kthread *t, struct kproc *p, struct obj *cr)
{
    memset(t, 0, sizeof(*t));
    s(t->td, OFF_TD_PROC, p->proc);
    s(t->td, OFF_TD_UCRED, cr);
}

static void setup(void)
{
    R.refs = J.refs = C.refs = A.refs = B.refs = U.refs = 1;
    mk_proc(&ctl, &R, &J, &C);
    mk_proc(&mine, &A, &B, &U);
    mk_td(&td, &mine, &U);
    controller_proc = ctl.proc;
    lock_busy = 0; in_lock = 0; on_list_all = 1;
    env_set(1);
}

static void check_own(void)
{
    CHECK(g(mine.fdesc, OFF_FD_RDIR) == &A && g(mine.fdesc, OFF_FD_JDIR) == &B && g(td.td, OFF_TD_UCRED) == &U);
    CHECK(R.refs == 1 && J.refs == 1 && C.refs == 1 && A.refs == 1 && B.refs == 1 && U.refs == 1);
}

static void t_basic(void)
{
    struct ps5_hv_token t;

    setup();
    CHECK(ps5_hostview_enter(td.td, &t) == 0);
    CHECK(g(mine.fdesc, OFF_FD_RDIR) == &R && g(mine.fdesc, OFF_FD_JDIR) == &J);       /* the user's roots and credentials while the call runs */
    CHECK(g(td.td, OFF_TD_UCRED) == &C);
    CHECK(g(ctl.fdesc, OFF_FD_RDIR) == &R && g(ctl.proc, OFF_P_UCRED) == &C);          /* the controller's own are untouched */
    CHECK(!in_lock);
    ps5_hostview_leave(td.td, &t);
    check_own();
}

static void t_nested(void)
{
    struct ps5_hv_token t1, t2;
    struct kthread td2;

    setup();
    mk_td(&td2, &mine, &U);                                  /* a second thread of the same process */
    CHECK(ps5_hostview_enter(td.td, &t1) == 0);
    CHECK(ps5_hostview_enter(td2.td, &t2) == 0);
    CHECK(R.refs == 2 && J.refs == 2);                       /* one reference held for the swap, the second call's own are given back */
    ps5_hostview_leave(td.td, &t1);                          /* the first one out must not restore: the second still runs */
    CHECK(g(mine.fdesc, OFF_FD_RDIR) == &R && g(mine.fdesc, OFF_FD_JDIR) == &J);
    CHECK(g(td.td, OFF_TD_UCRED) == &U);
    CHECK(g(td2.td, OFF_TD_UCRED) == &C);
    ps5_hostview_leave(td2.td, &t2);
    CHECK(g(td2.td, OFF_TD_UCRED) == &U);
    check_own();
}

static void t_refusals(void)
{
    struct ps5_hv_token t;
    struct kthread tself;

    setup();
    lock_busy = 1;                                           /* Sony's list lock busy: EAGAIN and nothing changed, not the kernel's view */
    CHECK(ps5_hostview_enter(td.td, &t) == 35);
    check_own();
    lock_busy = 0;

    on_list_all = 0;                                         /* the controller is gone */
    CHECK(ps5_hostview_enter(td.td, &t) == 0 && t.cred == NULL);
    ps5_hostview_leave(td.td, &t);
    check_own();
    on_list_all = 1;

    controller_proc = NULL;                                  /* not bound */
    CHECK(ps5_hostview_enter(td.td, &t) == 0 && t.cred == NULL);
    ps5_hostview_leave(td.td, &t);
    check_own();

    controller_proc = ctl.proc;
    mk_td(&tself, &ctl, &C);                                 /* the controller itself */
    CHECK(ps5_hostview_enter(tself.td, &t) == 0 && t.cred == NULL);
    ps5_hostview_leave(tself.td, &t);
    CHECK(R.refs == 1 && C.refs == 1);

    s(mine.proc, OFF_P_FD, ctl.fdesc);                       /* a process sharing the controller's descriptor table */
    CHECK(ps5_hostview_enter(td.td, &t) == 0 && t.cred == NULL);
    s(mine.proc, OFF_P_FD, mine.fdesc);
    check_own();

    s(ctl.fdesc, OFF_FD_JDIR, NULL);                         /* nothing to borrow */
    CHECK(ps5_hostview_enter(td.td, &t) == 0 && t.cred == NULL);
    s(ctl.fdesc, OFF_FD_JDIR, &J);
    check_own();

    env_set(0);                                              /* no environment (not bound) */
    CHECK(ps5_hostview_enter(td.td, &t) == 0 && t.cred == NULL);
    ps5_hostview_leave(td.td, &t);
    check_own();
}

static void t_table_full(void)
{
    enum { N = 17 };
    static struct kproc procs[N];
    static struct kthread tds[N];
    static struct ps5_hv_token tok[N];
    int i, eagain = 0;

    setup();
    for (i = 0; i < N; i++) {
        mk_proc(&procs[i], &A, &B, &U);
        mk_td(&tds[i], &procs[i], &U);
        int e = ps5_hostview_enter(tds[i].td, &tok[i]);
        if (e == 35) {
            eagain++;
            CHECK(tok[i].cred == NULL);
            CHECK(g(procs[i].fdesc, OFF_FD_RDIR) == &A);
        } else {
            CHECK(e == 0);
            CHECK(g(procs[i].fdesc, OFF_FD_RDIR) == &R);
        }
    }
    CHECK(eagain == 1);                                      /* 16 filedescs fit, the 17th is EAGAIN and gave every reference back */
    CHECK(R.refs == 1 + 16 && J.refs == 1 + 16 && C.refs == 1 + 16);
    for (i = 0; i < N; i++)
        ps5_hostview_leave(tds[i].td, &tok[i]);
    CHECK(R.refs == 1 && J.refs == 1 && C.refs == 1);
    for (i = 0; i < N; i++)
        CHECK(g(procs[i].fdesc, OFF_FD_RDIR) == &A && g(tds[i].td, OFF_TD_UCRED) == &U);
}

/* Threads of two processes call in and out concurrently; at the end everything is back as it was and the reference counts balance. */
#define THREADS 8
#define ROUNDS 20000
static struct kproc sp[2];
static struct kthread sth[THREADS];
static void *stress(void *arg)
{
    const int n = (int)(intptr_t)arg;
    int i;

    for (i = 0; i < ROUNDS; i++) {
        struct ps5_hv_token t;
        int e = ps5_hostview_enter(sth[n].td, &t);

        if (e == 0) {
            CHECK(g(sth[n].td, OFF_TD_UCRED) == &C);
            CHECK(g(sp[n & 1].fdesc, OFF_FD_RDIR) == &R);   /* a call in flight always sees the user's roots */
            ps5_hostview_leave(sth[n].td, &t);
        }
    }
    return NULL;
}

static void t_stress(void)
{
    pthread_t th[THREADS];
    int i;

    setup();
    mk_proc(&sp[0], &A, &B, &U);
    mk_proc(&sp[1], &A, &B, &U);
    for (i = 0; i < THREADS; i++)
        mk_td(&sth[i], &sp[i & 1], &U);
    for (i = 0; i < THREADS; i++)
        pthread_create(&th[i], NULL, stress, (void *)(intptr_t)i);
    for (i = 0; i < THREADS; i++)
        pthread_join(th[i], NULL);
    CHECK(R.refs == 1 && J.refs == 1 && C.refs == 1);
    for (i = 0; i < 2; i++)
        CHECK(g(sp[i].fdesc, OFF_FD_RDIR) == &A && g(sp[i].fdesc, OFF_FD_JDIR) == &B);
    for (i = 0; i < THREADS; i++)
        CHECK(g(sth[i].td, OFF_TD_UCRED) == &U);
}

int main(void)
{
    t_basic();
    t_nested();
    t_refusals();
    t_table_full();
    t_stress();
    if (fails) {
        printf("ps5_hostview_host: %d FAILED\n", fails);
        return 1;
    }
    printf("ps5_hostview_host: ok\n");
    return 0;
}
