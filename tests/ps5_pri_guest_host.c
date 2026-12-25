/* Host test of the default-off LKL_PRI_GUEST (born priority of guest endpoint threads) and LKL_PRI_RESCUE (the starved lease holder is lent a priority) policies of core/target/ps5/ps5_pri.c.
 * Built twice by tests/ps5_pri_guest_host.py: -DLKL_PRI_GUEST=740 (GUEST_TEST) and -DLKL_PRI_RESCUE=710 (RESCUE_TEST). */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"                           /* the file under test, statics included */

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid,
				    struct lkl_host_priority *priority);
unsigned int lkl_host_pri_remote;                 /* core/host/host.c: ps5_pri.c clears it (own-td apply only) */
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
static char ring[1 << 16];
static const char *ring_buf_ptr(void) { return ring; }
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(ring);

    va_start(ap, fmt);
    n = (size_t)vsnprintf(ring + n, sizeof(ring) - n, fmt, ap);
    va_end(ap);
    return (int)n;
}
void lkl_host_threads_each(void (*fn)(void *, const char *, int, void *), void *arg) { (void)fn; (void)arg; }
void *lkl_host_thread_pin(void *td) { return td; }
void lkl_host_thread_unpin(void *proc) { (void)proc; }
struct lkl_host_operations lkl_core_host_ops;
#ifdef SMP_RESCUE_TEST
static void *owners[LKL_BOOT_MAX_CPUS];
static void *g_cur;
void *ps5_prof_owner_now_cpu(unsigned cpu) { return owners[cpu]; }
#else
static void *g_cur, *g_owner;
#endif
void *lkl_host_curthread(void) { return g_cur; }
#ifndef SMP_RESCUE_TEST
void *ps5_prof_owner_now(void) { return g_owner; }
#endif
static struct lkl_ktask g_kt[32];
static void *g_ktd[32];
struct lkl_ktask *vec_ktask_of(void *td)
{
    int i;

    for (i = 0; i < 32; i++)
        if (g_ktd[i] == td && td != NULL)
            return &g_kt[i];
    return NULL;
}
int vec_ktask_registered(void *td) { return vec_ktask_of(td) != NULL; }
static void unreg(void *td) { int i; for (i = 0; i < 32; i++) if (g_ktd[i] == td) g_ktd[i] = NULL; }

struct td { unsigned char b[0x700]; };
static unsigned mk_class = 10;
static struct td *mk(unsigned pri, unsigned base, unsigned user, int flag, unsigned tdflags, unsigned state)
{
    struct td *t = calloc(1, sizeof(*t));

    *(unsigned short *)(t->b + PS5_TD_PRIORITY) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_BASE_PRI) = (unsigned short)base;
    *(unsigned short *)(t->b + PS5_TD_PRI_CLASS) = (unsigned short)mk_class;
    *(unsigned short *)(t->b + PS5_TD_USER_PRI) = (unsigned short)user;
    *(unsigned short *)(t->b + PS5_TD_BASE_USER_PRI) = (unsigned short)user;
    *(int *)(t->b + PS5_TD_FLAG5A8) = flag;
    *(unsigned *)(t->b + PS5_TD_FLAGS) = tdflags;
    *(unsigned *)(t->b + PS5_TD_STATE) = state;
    {
        int i;

        for (i = 0; i < 32; i++)
            if (g_ktd[i] == NULL) {
                g_ktd[i] = t;
                memset(&g_kt[i], 0, sizeof(g_kt[i]));
                break;
            }
    }
    return t;
}
#ifndef SMP_RESCUE_TEST
static void (*real_tick)(void *, char, unsigned long long) = ps5_pri_rescue_tick;
static void tickf(void *td, char c, unsigned long long ms) { g_owner = td; real_tick(td, c, ms); }
#define ps5_pri_rescue_tick(...) tickf(__VA_ARGS__)
#endif
static unsigned short us(struct td *t, unsigned off) { return *(unsigned short *)(t->b + off); }
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static char order[64]; static int norder; static void *lock_a;
static unsigned lent_to, unlent_n, lend_n;
static void *race_td; static unsigned race_state;
static unsigned *race_priority_ptr;
static unsigned race_priority_value;
static void m_lock(void *td, int o, const char *f, int l)
{
    (void)o; (void)f; (void)l;
    order[norder++] = 'L';
    if (td == race_td) *(unsigned *)((char *)td + PS5_TD_STATE) = race_state;
    if (race_priority_ptr != NULL) {
        __atomic_store_n(race_priority_ptr, race_priority_value, __ATOMIC_RELEASE);
        race_priority_ptr = NULL;
    }
}
static void m_unlock(void *word, int o, const char *f, int l) { (void)o; (void)f; (void)l; order[norder++] = word == (void *)((char *)lock_a + PS5_MTX_LOCK_OFF) ? 'U' : 'X'; }
static void m_nop(void *td, unsigned prio) { (void)td; (void)prio; order[norder++] = '!'; }
static void m_sched(void *td, unsigned prio)
{
    order[norder++] = 's';
    *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio;
    *(unsigned short *)((char *)td + PS5_TD_BASE_PRI) = (unsigned short)prio;
}
static void m_user(void *td, unsigned prio)
{
    order[norder++] = 'u';
    *(unsigned short *)((char *)td + PS5_TD_USER_PRI) = (unsigned short)prio;
    *(unsigned short *)((char *)td + PS5_TD_BASE_USER_PRI) = (unsigned short)prio;
}
static void m_lend(void *td, unsigned prio) { order[norder++] = 'l'; lend_n++; lent_to = prio; *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio; *(unsigned *)((char *)td + PS5_TD_FLAGS) |= 1u; }
static void m_unlend(void *td, unsigned prio) { order[norder++] = 'n'; unlent_n++; (void)prio; *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = *(unsigned short *)((char *)td + PS5_TD_USER_PRI); *(unsigned *)((char *)td + PS5_TD_FLAGS) &= ~1u; }

int main(void)
{
    static struct lkl_kimports ki;
    int i = 0;
    CHECK(ps5_fw_bind_golden() == 0);

    (void)i;
    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_sched_override = m_nop; ps5_pri_user_override = m_nop; ps5_pri_lend_override = m_lend; ps5_pri_unlend_override = m_unlend;
    lock_a = calloc(1, 0x40);
    ps5_pri_bind(0x1000, &ki);
#ifdef SMP_RESCUE_TEST
    {
        struct td *a = mk(740, 740, 740, 0, 0, 3), *b = mk(750, 750, 750, 0, 0, 3);

        *(void **)a = *(void **)b = lock_a;
        owners[0] = a;
        owners[1] = b;
        for (unsigned j = 0; j < LKL_PRI_RESCUE_TICKS; j++) {
            ps5_pri_rescue_tick_cpu(0, a, 'Q', 10);
            ps5_pri_rescue_tick_cpu(1, b, 'Q', 10);
        }
        CHECK(lend_n == 2 && rescue_slot(a) == 0 && rescue_slot(b) == 1);
        g_cur = a;
        lkl_core_host_ops.sleep_pri(1);
        CHECK(lend_n == 2 && !vec_ktask_of(a)->pri_slept);
        /* The holder changed CPU before leave; it still ends only its lend. */
        owners[0] = NULL;
        owners[1] = a;
        lkl_host_pri_hook(a, LKL_PRI_ROLE_LEAVE);
        CHECK(unlent_n == 1 && rescue_slot(a) == -1 && rescue_slot(b) == 1);
        lkl_host_pri_hook(b, LKL_PRI_ROLE_LEAVE);
        CHECK(unlent_n == 2 && rescue_slot(b) == -1);
        /* every acquisition of the token lends the holder (site 6), every release gives its mapped priority back (site 7); nothing else is touched */
        {
            struct td *h = mk(740, 740, 740, 0, 0, 3), *k = mk(68, 68, 700, 0, 0, 3), *f = mk(740, 740, 740, 0, 0, 3);
            struct lkl_ktask *kt = vec_ktask_of(h);
            unsigned long long n_acq = PRI_SUM(ce.acquired), n_sleeps = PRI_SUM(ce.sleeps), n_fgn = PRI_SUM(ce.foreign), n_better = PRI_SUM(ce.better), n_lend = lend_n, n_unlend = unlent_n;

            *(void **)h = lock_a; *(void **)k = lock_a; *(void **)f = lock_a;
            unreg(f);
            g_cur = h; norder = 0;
            lkl_core_host_ops.sleep_pri(6);                                             /* token taken free: no sleep happened, the holder is lent all the same */
            order[norder] = 0;
            CHECK(strcmp(order, "LlU") == 0 && lend_n == n_lend + 1 && us(h, PS5_TD_PRIORITY) == 710 && kt->pri_slept == 4u && PRI_SUM(ce.acquired) == n_acq + 1 && PRI_SUM(ce.sleeps) == n_sleeps);
            CHECK(us(h, PS5_TD_BASE_PRI) == 740 && us(h, PS5_TD_USER_PRI) == 740);
            norder = 0;
            lkl_core_host_ops.sleep_pri(6);                                             /* a second acquisition inside the entry: lock-free, nothing counted */
            CHECK(norder == 0 && lend_n == n_lend + 1 && PRI_SUM(ce.acquired) == n_acq + 1 && PRI_SUM(ce.better) == n_better);
            norder = 0;
            lkl_core_host_ops.sleep_pri(7);                                             /* the release: the thread is back at exactly the priority its mapping gives it */
            order[norder] = 0;
            CHECK(strcmp(order, "LnU") == 0 && unlent_n == n_unlend + 1 && us(h, PS5_TD_PRIORITY) == 740 && kt->pri_slept == 0);
            norder = 0;
            lkl_core_host_ops.sleep_pri(7);                                             /* a release with nothing lent: nothing, no lock */
            CHECK(norder == 0 && unlent_n == n_unlend + 1);
            /* acquire -> release -> acquire again (a host op, a blocked put): lent, restored, lent */
            lkl_core_host_ops.sleep_pri(6); lkl_core_host_ops.sleep_pri(7); lkl_core_host_ops.sleep_pri(6);
            CHECK(us(h, PS5_TD_PRIORITY) == 710 && lend_n == n_lend + 3 && unlent_n == n_unlend + 2);
            /* a sleep lend (site 1) followed by the acquisition and the release: one lend, one end */
            lkl_core_host_ops.sleep_pri(7);
            lkl_core_host_ops.sleep_pri(1); lkl_core_host_ops.sleep_pri(6);
            CHECK(kt->pri_slept == (1u | 4u) && PRI_SUM(ce.acquired) == n_acq + 3);                /* already lent by the sleep: the acquisition adds nothing */
            lkl_core_host_ops.sleep_pri(7);
            CHECK(us(h, PS5_TD_PRIORITY) == 740 && kt->pri_slept == 0);
            /* a lend that is never released is ended at the entry's LEAVE */
            lkl_core_host_ops.sleep_pri(6);
            CHECK(lkl_host_pri_hook(h, LKL_PRI_ROLE_LEAVE) == 0 && us(h, PS5_TD_PRIORITY) == 740 && kt->pri_slept == 0);
            /* threads that are not guest endpoints, a kthread at 68 and a thread with no td: no lock, no lend, no release */
            norder = 0;
            g_cur = f; lkl_core_host_ops.sleep_pri(6); lkl_core_host_ops.sleep_pri(7);
            g_cur = NULL; lkl_core_host_ops.sleep_pri(6); lkl_core_host_ops.sleep_pri(7);
            g_cur = k; lkl_core_host_ops.sleep_pri(7);
            CHECK(norder == 0 && PRI_SUM(ce.foreign) == n_fgn);
            g_cur = k; lkl_core_host_ops.sleep_pri(6);                                  /* a better thread is not lent */
            CHECK(vec_ktask_of(k)->pri_slept == 0 && us(k, PS5_TD_PRIORITY) == 68);
            CHECK(PRI_SUM(ce.lent) == PRI_SUM(ce.ended) + PRI_SUM(ce.leaked));
            /* the kernel undoes the lend of a holder (turnstile_unpend of a contested kernel mutex it owned: sched_unlend_prio puts the priority back to base and clears the flag) while it still holds the token:
             * the next acquisition inside the hold lends again; one lend and one end in the accounting */
            {
                unsigned long long l0 = PRI_SUM(ce.lent), e0 = PRI_SUM(ce.ended), r0 = PRI_SUM(ce.relent), o0 = PRI_SUM(ce.over);
                unsigned n1;
                struct td *o = mk(740, 740, 740, 0, 1, 3);                          /* the kernel lends it a priority (740) that is worse than the ceiling */

                *(void **)o = lock_a;
                g_cur = h; lkl_core_host_ops.sleep_pri(6);
                n1 = lend_n;
                *(unsigned short *)((char *)h + PS5_TD_PRIORITY) = 759; *(unsigned *)((char *)h + PS5_TD_FLAGS) &= ~1u;
                norder = 0;
                lkl_core_host_ops.sleep_pri(6);
                order[norder] = 0;
                CHECK(strcmp(order, "LlU") == 0 && lend_n == n1 + 1 && us(h, PS5_TD_PRIORITY) == 710 && PRI_SUM(ce.relent) == r0 + 1 && kt->pri_slept == 4u && PRI_SUM(ce.lent) == l0 + 1);
                norder = 0;
                lkl_core_host_ops.sleep_pri(6);                                     /* at the ceiling again: lock-free */
                CHECK(norder == 0 && PRI_SUM(ce.relent) == r0 + 1);
                *(unsigned short *)((char *)h + PS5_TD_PRIORITY) = 100;             /* the kernel lends a better priority: left alone */
                lkl_core_host_ops.sleep_pri(6);
                CHECK(norder == 0 && PRI_SUM(ce.relent) == r0 + 1);
                *(unsigned short *)((char *)h + PS5_TD_PRIORITY) = 710;
                lkl_core_host_ops.sleep_pri(7);
                CHECK(us(h, PS5_TD_PRIORITY) == 740 && kt->pri_slept == 0 && PRI_SUM(ce.ended) == e0 + 1 && PRI_SUM(ce.lent) == PRI_SUM(ce.ended) + PRI_SUM(ce.leaked));
                g_cur = o; lkl_core_host_ops.sleep_pri(6);                          /* a kernel lend worse than the ceiling is replaced by it, not a reason to skip */
                CHECK(PRI_SUM(ce.over) == o0 + 1 && us(o, PS5_TD_PRIORITY) == 710 && vec_ktask_of(o)->pri_slept == 4u);
                lkl_core_host_ops.sleep_pri(7);
                CHECK(vec_ktask_of(o)->pri_slept == 0 && PRI_SUM(ce.lent) == PRI_SUM(ce.ended) + PRI_SUM(ce.leaked));
                free(o);
            }
            lend_n = (unsigned)n_lend; unlent_n = (unsigned)n_unlend;                   /* the rescue checks below count from here */
            g_cur = a;
        }

        owners[0] = a;
        owners[1] = b;
        ps5_pri_rescue_tick_cpu(0, NULL, 'O', 0);
        race_td = a;
        race_state = 4;
        for (unsigned j = 0; j < LKL_PRI_RESCUE_TICKS; j++)
            ps5_pri_rescue_tick_cpu(0, a, 'Q', 10);
        CHECK(lend_n == 2 && rs.running == 1);
    }
#endif
#ifdef GUEST_TEST
    {
        struct td *cr = mk(68, 68, 700, 0, 0, 0), *ch;
        unsigned long long ck;

        CHECK(lkl_host_born_hook != NULL);
        CHECK(lkl_host_pri_hook == NULL);                                         /* born priority needs no per-entry hook */
        /* the 255 group: stage 0 observes, stage 1 sets all four fields to 740 */
        ch = mk(255, 255, 255, 0, 0, 0);
        ck = lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, 0);
        CHECK(ck != 0 && us(ch, PS5_TD_PRIORITY) == 255);                          /* stage 0 writes nothing */
        (void)lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, ck);
        CHECK(us(ch, PS5_TD_PRIORITY) == 740 && us(ch, PS5_TD_BASE_PRI) == 740 && us(ch, PS5_TD_USER_PRI) == 740 && us(ch, PS5_TD_BASE_USER_PRI) == 740);
        CHECK(us(ch, PS5_TD_PRI_CLASS) == 10);                                    /* the class is untouched */
        free(ch);
        /* the default 700 child is moved to 740 too (a guest thread must not tie with Sony's default-priority threads) */
        ch = mk(700, 700, 700, 0, 0, 0);
        ck = lkl_host_born_hook(LKL_BORN_FORK1, cr, ch, 0);
        (void)lkl_host_born_hook(LKL_BORN_FORK1, cr, ch, ck);
        CHECK(us(ch, PS5_TD_PRIORITY) == 740 && us(ch, PS5_TD_USER_PRI) == 740);
        free(ch);
        /* already worse: untouched; partly better (user 700, base 760): fixed */
        ch = mk(760, 760, 760, 0, 0, 0);
        ck = lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, 0);
        (void)lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, ck);
        CHECK(us(ch, PS5_TD_PRIORITY) == 760 && us(ch, PS5_TD_USER_PRI) == 760);
        free(ch);
        ch = mk(760, 760, 700, 0, 0, 0);
        ck = lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, 0);
        (void)lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, ck);
        CHECK(us(ch, PS5_TD_USER_PRI) == 740 && us(ch, PS5_TD_PRIORITY) == 740 && us(ch, PS5_TD_BASE_PRI) == 740);
        free(ch);
        /* a capped thread (0x5a8 < 0) is left alone and counted */
        ch = mk(255, 255, 255, -1, 0, 0);
        ck = lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, 0);
        (void)lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, ck);
        CHECK(us(ch, PS5_TD_PRIORITY) == 255);
        free(ch);
        /* the creator is never written */
        CHECK(us(cr, PS5_TD_PRIORITY) == 68 && us(cr, PS5_TD_USER_PRI) == 700);
        CHECK(norder == 0);                                                       /* no scheduler call, no lock */
        ring[0] = 0;
        ps5_pri_dump();
        CHECK(strstr(ring, "ps5: pri guest to=740 set=3 worse=1 refused=1 rr=0 rr_other=0\n") != NULL);
        CHECK(strstr(ring, "state=armed guest=740 rescue=0") != NULL || strstr(ring, "guest=740 rescue=0") != NULL);
    }
    {
        struct td *t = mk(740, 740, 740, 0, 0, 3);
        struct lkl_host_priority desired = {0};

        *(void **)t = lock_a;
        *(int *)(t->b + PS5_TD_TID) = 42;
        g_cur = t;
        ps5_pri_sched_override = m_sched;
        ps5_pri_user_override = m_user;
        ps5_pri_bind(0x1000, &ki);
        CHECK(lkl_host_pri_apply != NULL && lkl_host_pri_hook == NULL);
        desired.requested = 200;  /* Linux nice -20 */
        norder = 0;
        CHECK(lkl_host_pri_apply((void *)1, 42, 41, &desired) == 0);
        CHECK(lkl_host_pri_apply(t, 43, 41, &desired) == 0);
        CHECK(desired.applied == 0 && norder == 0);
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested);
        order[norder] = 0;
        CHECK(strcmp(order, "LusU") == 0 && us(t, PS5_TD_PRIORITY) == 740);       /* nice -20: the same 740 as nice 0 (nice is a share, not a strict priority) */
        desired.requested = 220;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested && us(t, PS5_TD_PRIORITY) == 740);
        desired.requested = 239;  /* Linux nice +19 */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested && us(t, PS5_TD_PRIORITY) == 740);
        desired.requested = 2;    /* FIFO/RR priority 1 */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested && us(t, PS5_TD_PRIORITY) == 719);
        desired.requested = 100;  /* FIFO/RR priority 99 */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested && us(t, PS5_TD_PRIORITY) == 712);
        desired.requested = 101;  /* deadline */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested && us(t, PS5_TD_PRIORITY) == 711);
        desired.requested = 240;  /* SCHED_IDLE */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 240 && us(t, PS5_TD_PRIORITY) == 740);
        for (unsigned nice = 200; nice <= 239; nice++) {      /* every nice, SCHED_IDLE: one priority; RT stays strict */
            desired.requested = nice;
            norder = 0;
            CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == nice && us(t, PS5_TD_PRIORITY) == 740 && us(t, PS5_TD_USER_PRI) == 740);
        }
        for (unsigned rt = 1; rt <= 101; rt++) {
            desired.requested = rt;
            norder = 0;
            CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == rt && us(t, PS5_TD_PRIORITY) < 720 && us(t, PS5_TD_PRIORITY) >= 711);
        }
        __atomic_store_n(&guest_nice_strict, 1u, __ATOMIC_RELAXED);   /* ps5_nice_prio=1: the old strict mapping */
        desired.requested = 200;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 200 && us(t, PS5_TD_PRIORITY) == 720);
        desired.requested = 239;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 239 && us(t, PS5_TD_PRIORITY) == 759);
        desired.requested = 240;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 240 && us(t, PS5_TD_PRIORITY) == 765);
        __atomic_store_n(&guest_nice_strict, 0u, __ATOMIC_RELAXED);
        desired.requested = 239;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 239 && us(t, PS5_TD_PRIORITY) == 740);
        *(unsigned *)(t->b + PS5_TD_FLAGS) = 1;
        *(unsigned short *)(t->b + PS5_TD_PRIORITY) = 710;
        desired.requested = 239;  /* don't overwrite the native turnstile/lease lend */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == desired.requested);
        CHECK(us(t, PS5_TD_PRIORITY) == 710 && us(t, PS5_TD_USER_PRI) == 740);
        *(unsigned *)(t->b + PS5_TD_FLAGS) = 0;
        desired.requested = 200;
        race_priority_ptr = &desired.requested;
        race_priority_value = 101;  /* a newer PI boost races an old nice update */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 101);
        CHECK(us(t, PS5_TD_PRIORITY) == 711 && race_priority_ptr == NULL);
        CHECK(desired.applied == 101);
        norder = 0;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 101);
        order[norder] = 0;
        CHECK(strcmp(order, "LU") == 0);   /* already applied: no native scheduler writes */
        desired.requested = 220;
        g_cur = NULL; /* remote PI work does not touch a native thread */
        norder = 0;
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 0);
        CHECK(desired.applied == 101 && norder == 0);
        g_cur = t; /* target's next kernel return delivers the pending value */
        CHECK(lkl_host_pri_apply(t, 42, 41, &desired) == 220);
        g_cur = NULL;
        free(t);
    }
#endif
#ifdef RESCUE_TEST
    {
        struct td *h = mk(740, 740, 740, 0, 0, 3), *h2;
        int (*hook)(void *, int);

        hook = (int (*)(void *, int))lkl_host_pri_hook;
        CHECK(hook != NULL && lkl_host_born_hook == NULL);
        *(void **)h = lock_a;
        CHECK(hook(h, LKL_PRI_ROLE_ENTRY) == 1);                                  /* the LEAVE call is requested on every entry */
        /* running or free owner samples never start a lend */
        for (i = 0; i < 20; i++) ps5_pri_rescue_tick(h, 'R', 5);
        for (i = 0; i < 20; i++) ps5_pri_rescue_tick(NULL, 'Q', 0);
        CHECK(lend_n == 0);
        /* four Q ticks of the same owner: nothing; the fifth lends once */
        norder = 0;
        for (i = 0; i < 4; i++) ps5_pri_rescue_tick(h, 'Q', 100);
        CHECK(lend_n == 0);
        ps5_pri_rescue_tick(h, 'Q', 100);
        order[norder] = 0;
        CHECK(lend_n == 1 && lent_to == 710 && strcmp(order, "LlU") == 0);
        CHECK(us(h, PS5_TD_PRIORITY) == 710);
        for (i = 0; i < 10; i++) ps5_pri_rescue_tick(h, 'Q', 200);                 /* already lent: no second lend */
        CHECK(lend_n == 1);
        /* the holder leaves its entry: the lend ends exactly once, under the thread lock */
        norder = 0;
        CHECK(hook(h, LKL_PRI_ROLE_LEAVE) == 0);
        order[norder] = 0;
        CHECK(unlent_n == 1 && strcmp(order, "LnU") == 0 && us(h, PS5_TD_PRIORITY) == 740);
        norder = 0;
        CHECK(hook(h, LKL_PRI_ROLE_LEAVE) == 0 && norder == 0 && unlent_n == 1);   /* a later LEAVE: one compare, nothing else */
        /* a running sample resets the run; an owner change restarts it; a thread no longer runnable at lock time is not lent */
        ps5_pri_rescue_tick(h, 'R', 0);
        h2 = mk(740, 740, 740, 0, 0, 4); *(void **)h2 = lock_a;
        for (i = 0; i < 4; i++) ps5_pri_rescue_tick(h, 'Q', 100);
        ps5_pri_rescue_tick(h2, 'Q', 100);                                         /* different owner: run restarts at 1 */
        for (i = 0; i < 3; i++) ps5_pri_rescue_tick(h2, 'Q', 100);
        CHECK(lend_n == 1);
        norder = 0;
        ps5_pri_rescue_tick(h2, 'Q', 100);                                         /* fifth tick of h2: it is running: refused before its thread lock is taken */
        CHECK(lend_n == 1 && rs.running == 1 && norder == 0);
        /* better, capped and kernel-lent threads are left alone and counted */
        free(h2); h2 = mk(500, 500, 500, 0, 0, 3); *(void **)h2 = lock_a;
        for (i = 0; i < 5; i++) ps5_pri_rescue_tick(h2, 'Q', 100);
        CHECK(lend_n == 1 && rs.better == 1);
        free(h2); h2 = mk(740, 740, 740, -1, 0, 3); *(void **)h2 = lock_a;
        for (i = 0; i < 5; i++) ps5_pri_rescue_tick(h2, 'Q', 100);
        CHECK(lend_n == 1 && rs.refused == 1);
        free(h2); h2 = mk(740, 740, 740, 0, 1, 3); *(void **)h2 = lock_a;
        for (i = 0; i < 5; i++) ps5_pri_rescue_tick(h2, 'Q', 100);
        CHECK(lend_n == 1 && rs.borrowed == 1);
        free(h2);
        /* one lend at a time: a second starved holder waits for the first to leave */
        h2 = mk(740, 740, 740, 0, 0, 3); *(void **)h2 = lock_a;
        ps5_pri_rescue_tick(h, 'R', 0);
        for (i = 0; i < 6; i++) ps5_pri_rescue_tick(h, 'Q', 100);                  /* lends h again */
        CHECK(lend_n == 2);
        for (i = 0; i < 6; i++) ps5_pri_rescue_tick(h2, 'Q', 100);
        CHECK(lend_n == 2 && rs.busy >= 1);
        (void)hook(h, LKL_PRI_ROLE_LEAVE);
        for (i = 0; i < 6; i++) ps5_pri_rescue_tick(h2, 'Q', 100);
        CHECK(lend_n == 3);
        /* lifetime: a sampled holder that is no longer the owner, or no longer a registered endpoint, is never locked (FableReview-2 B6) */
        (void)hook(h2, LKL_PRI_ROLE_LEAVE);                                           /* the third lend belongs to h2 */
        {
            struct td *g = mk(740, 740, 740, 0, 0, 3);
            unsigned long long n0 = lend_n;

            *(void **)g = lock_a;
            norder = 0;
            for (i = 0; i < 5; i++) { g_owner = h; real_tick(g, 'Q', 100); }       /* the lease owner is somebody else now */
            CHECK(lend_n == n0 && norder == 0 && rs.stale == 1);
            unreg(g);
            for (i = 0; i < 5; i++) tickf(g, 'Q', 100);                            /* not a registered endpoint (exited / foreign) */
            CHECK(lend_n == n0 && norder == 0 && rs.stale == 2);
            g = mk(740, 740, 740, 0, 0, 3); *(void **)g = lock_a;
            race_td = g; race_state = 4;                                           /* it gets a CPU between the lock-free check and the lock */
            norder = 0;
            for (i = 0; i < 5; i++) tickf(g, 'Q', 100);
            order[norder] = 0;
            CHECK(lend_n == n0 && strcmp(order, "LU") == 0 && rs.running >= 2);
            race_td = NULL;
            free(g);
        }
        /* kthreads: nothing */
        CHECK(hook(h, LKL_PRI_ROLE_KTHREAD) == 0);
        ring[0] = 0;
        ps5_pri_dump();
        CHECK(strstr(ring, "ps5: pri rescue to=710 lent=3 ended=3") != NULL);
        free(h2); free(h);
    }
#endif
#ifdef RR_TEST
    {
        struct td *cr = mk(68, 68, 700, 0, 0, 0), *ch;
        unsigned long long ck;
        int k;
        struct { unsigned pri, flag, cls, want_cls, want_pri; } v[] = {
            { 255, 0, 10, 2, 740 },     /* the 255 group: FIFO -> RR, priority 740 */
            { 700, 0, 10, 2, 740 },     /* the default thread */
            { 740, 0, 10, 2, 740 },     /* already at the guest priority (the `worse` branch): its class is still fixed */
            { 760, 0, 10, 2, 760 },     /* worse than the guest priority: untouched priority, class fixed */
            { 255, -1, 10, 2, 255 },    /* capped (0x5a8 < 0): priority refused, class still fixed */
            { 740, 0, 3, 3, 740 },      /* timeshare: left alone (counted rr_other) */
            { 740, 0, 4, 4, 740 },      /* idle: left alone */
            { 740, 0, 2, 2, 740 },      /* already RR: left alone, not counted */
        };

        CHECK(lkl_host_born_hook != NULL && lkl_host_pri_hook == NULL);
        for (k = 0; k < (int)(sizeof(v) / sizeof(v[0])); k++) {
            mk_class = v[k].cls;
            ch = mk(v[k].pri, v[k].pri, v[k].pri, (int)v[k].flag, 0, 0);
            ck = lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, 0);
            CHECK(us(ch, PS5_TD_PRI_CLASS) == v[k].cls);                       /* stage 0 writes nothing */
            (void)lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, ck);
            CHECK(us(ch, PS5_TD_PRI_CLASS) == v[k].want_cls && us(ch, PS5_TD_PRIORITY) == v[k].want_pri);
            free(ch);
        }
        mk_class = 10;
        CHECK(us(cr, PS5_TD_PRI_CLASS) == 10);                                  /* the creator is never written */
        CHECK(norder == 0);                                                    /* still no scheduler call, no lock */
        ring[0] = 0;
        ps5_pri_dump();
        CHECK(strstr(ring, "ps5: pri guest to=740 set=2 worse=5 refused=1 rr=5 rr_other=2\n") != NULL && strstr(ring, "guest=740 rescue=0 ceiling=0 rr=1") != NULL);
    }
#endif
#ifdef HALT_TEST
    {
        /* a process of five threads (td_plist chain at +0x10): 740 FIFO, 740 (another), better (700), capped (0x5a8 < 0), kernel-lent; plus a second process */
        struct td *t0 = mk(740, 740, 740, 0, 0, 3), *t1 = mk(740, 740, 740, 0, 0, 2), *t2 = mk(700, 700, 700, 0, 0, 4), *t3 = mk(740, 740, 740, -1, 0, 3), *t4 = mk(740, 740, 740, 0, 1, 3);
        struct td *u0 = mk(760, 760, 760, 0, 0, 3);
        int (*hook)(void *, int) = (int (*)(void *, int))lkl_host_pri_hook;
        struct td *cyc[3];

        CHECK(hook != NULL);
        *(void **)(t0->b + PS5_TD_PLIST_NEXT) = t1; *(void **)(t1->b + PS5_TD_PLIST_NEXT) = t2; *(void **)(t2->b + PS5_TD_PLIST_NEXT) = t3;
        *(void **)(t3->b + PS5_TD_PLIST_NEXT) = t4; *(void **)(t4->b + PS5_TD_PLIST_NEXT) = NULL; *(void **)(u0->b + PS5_TD_PLIST_NEXT) = NULL;
        *(void **)t0 = lock_a; *(void **)t1 = lock_a; *(void **)t2 = lock_a; *(void **)t3 = lock_a; *(void **)t4 = lock_a; *(void **)u0 = lock_a;
        lend_n = unlent_n = 0; norder = 0;
        CHECK(hook(t0, LKL_PRI_ROLE_DYING) == 0);
        order[norder] = 0;
        CHECK(strcmp(order, "LlULlU") == 0 && lend_n == 2 && lent_to == 710);                              /* exactly the two worse, uncapped, un-lent threads: each under its own thread lock */
        CHECK(us(t0, PS5_TD_PRIORITY) == 710 && us(t1, PS5_TD_PRIORITY) == 710 && us(t2, PS5_TD_PRIORITY) == 700 && us(t3, PS5_TD_PRIORITY) == 740 && us(t4, PS5_TD_PRIORITY) == 740);
        CHECK(us(t0, PS5_TD_BASE_PRI) == 740 && us(t0, PS5_TD_USER_PRI) == 740);                          /* base and user priority are untouched */
        CHECK(unlent_n == 0);                                                                              /* never unlent: the thread is being killed */
        norder = 0;
        CHECK(hook(t0, LKL_PRI_ROLE_DYING) == 0 && norder == 0 && lend_n == 2);                            /* a second pass (the sweep repeats): nothing more to do */
        CHECK(hook(u0, LKL_PRI_ROLE_DYING) == 0 && lend_n == 3 && us(u0, PS5_TD_PRIORITY) == 710);          /* another process */
        CHECK(hook(NULL, LKL_PRI_ROLE_DYING) == 0 && lend_n == 3);                                         /* no thread */
        /* a corrupt (cyclic) list is bounded */
        cyc[0] = mk(740, 740, 740, 0, 1, 3); cyc[1] = mk(740, 740, 740, 0, 1, 3); cyc[2] = mk(740, 740, 740, 0, 1, 3);
        *(void **)(cyc[0]->b + PS5_TD_PLIST_NEXT) = cyc[1]; *(void **)(cyc[1]->b + PS5_TD_PLIST_NEXT) = cyc[2]; *(void **)(cyc[2]->b + PS5_TD_PLIST_NEXT) = cyc[0];
        {
            unsigned long long th0 = hb.threads;

            CHECK(hook(cyc[0], LKL_PRI_ROLE_DYING) == 0);
            CHECK(hb.bounded == 1 && hb.threads - th0 == PS5_HALT_BOOST_MAX);
        }
        /* the other roles are untouched by the boost */
        norder = 0;
        CHECK(hook(t0, LKL_PRI_ROLE_ENTRY) == 0 && hook(t0, LKL_PRI_ROLE_LEAVE) == 0 && hook(t0, LKL_PRI_ROLE_KTHREAD) == 0 && norder == 0);
        ring[0] = 0;
        ps5_pri_dump();
        CHECK(strstr(ring_buf_ptr(), "ps5: pri halt boost to=710 procs=5 ") != NULL && strstr(ring_buf_ptr(), "lent=3 better=") != NULL);
        CHECK(strstr(ring_buf_ptr(), "haltboost=710") != NULL);
    }
#endif
#if defined(CEILING_TEST) || defined(BOTH_TEST)
    {
        struct td *a = mk(740, 740, 740, 0, 0, 4), *k = mk(68, 68, 700, 0, 0, 4), *c = mk(740, 740, 740, -1, 0, 4), *b = mk(740, 740, 740, 0, 1, 4), *f = mk(740, 740, 740, 0, 0, 4);
        struct lkl_ktask *kt = vec_ktask_of(a);
        int (*hook)(void *, int) = (int (*)(void *, int))lkl_host_pri_hook;

        CHECK(hook != NULL && lkl_core_host_ops.sleep_pri != NULL);
        *(void **)a = lock_a; *(void **)k = lock_a; *(void **)c = lock_a; *(void **)b = lock_a; *(void **)f = lock_a;
        unreg(f);
        lend_n = unlent_n = 0;
        /* the thread lends ITSELF before it sleeps: one lend, thread locked, its own td only */
        g_cur = a; norder = 0;
        lkl_core_host_ops.sleep_pri(1);
        order[norder] = 0;
        CHECK(strcmp(order, "LlU") == 0 && lend_n == 1 && lent_to == 710 && us(a, PS5_TD_PRIORITY) == 710 && kt->pri_slept == (1u | 4u));          /* flagged with its sleep site */
        CHECK(us(a, PS5_TD_BASE_PRI) == 740 && us(a, PS5_TD_USER_PRI) == 740);        /* base and user priority are untouched */
        norder = 0;
        lkl_core_host_ops.sleep_pri(1);                                                 /* a second sleep in the same entry: already as good, nothing to end twice */
        CHECK(norder == 0 && lend_n == 1 && PRI_SUM(ce.better) == 1);
#ifdef BOTH_TEST
        CHECK(hook(a, LKL_PRI_ROLE_ENTRY) == 1);                                       /* the rescue asks for LEAVE on every entry */
        for (i = 0; i < 8; i++) { g_owner = a; real_tick(a, 'Q', 100); }              /* the rescue never lends a thread that is already at its priority */
        CHECK(lend_n == 1 && rs.better >= 1);
#else
        CHECK(hook(a, LKL_PRI_ROLE_ENTRY) == 0);
#endif
        /* LEAVE ends it exactly once, under the thread lock, by the thread itself */
        norder = 0;
        CHECK(hook(a, LKL_PRI_ROLE_LEAVE) == 0);
        order[norder] = 0;
        CHECK(strcmp(order, "LnU") == 0 && unlent_n == 1 && us(a, PS5_TD_PRIORITY) == 740 && kt->pri_slept == 0 && PRI_SUM(ce.ended) == 1);
        norder = 0;
        CHECK(hook(a, LKL_PRI_ROLE_LEAVE) == 0 && norder == 0 && unlent_n == 1);       /* a LEAVE with nothing lent: nothing */
        /* a lend that LEAVE did not end is ended at the next entry's LEAK call and counted */
        lkl_core_host_ops.sleep_pri(3);                                                 /* the bind wait */
        CHECK(kt->pri_slept == (3u | 4u) && lend_n == 2);
        CHECK(hook(a, LKL_PRI_ROLE_LEAK) == 0);
        CHECK(kt->pri_slept == 0 && unlent_n == 2 && PRI_SUM(ce.leaked) == 1 && PRI_SUM(ce.ended) == 1 && us(a, PS5_TD_PRIORITY) == 740);
        CHECK(PRI_SUM(ce.leak_site[3]) == 1 && PRI_SUM(ce.leak_site[0]) == 0 && PRI_SUM(ce.leak_site[1]) == 0 && PRI_SUM(ce.leak_site[2]) == 0);       /* the leak is attributed to the site that lent */
        /* refusals: nothing is lent, nothing is flagged */
        norder = 0;
        g_cur = k; lkl_core_host_ops.sleep_pri(1);                                      /* a kthread at 68: better */
        g_cur = c; lkl_core_host_ops.sleep_pri(1);                                      /* the 0x5a8 cap: refused */
        g_cur = f; lkl_core_host_ops.sleep_pri(1);                                      /* not an endpoint: foreign */
        g_cur = NULL; lkl_core_host_ops.sleep_pri(1);
        CHECK(norder == 0 && lend_n == 2 && PRI_SUM(ce.better) == 2 && PRI_SUM(ce.refused) == 1 && PRI_SUM(ce.borrowed) == 0 && PRI_SUM(ce.foreign) == 1);
        /* a thread the kernel lends a priority worse than the ceiling to (a 740 waiter on a mutex it owns) is lent over it; the end of the entry ends it */
        g_cur = b; lkl_core_host_ops.sleep_pri(1);
        CHECK(lend_n == 3 && PRI_SUM(ce.over) == 1 && us(b, PS5_TD_PRIORITY) == 710 && vec_ktask_of(b)->pri_slept == (1u | 4u));
        CHECK(hook(b, LKL_PRI_ROLE_LEAVE) == 0 && vec_ktask_of(b)->pri_slept == 0 && PRI_SUM(ce.ended) == 2 && us(b, PS5_TD_PRIORITY) == 740);
        CHECK(vec_ktask_of(k)->pri_slept == 0 && vec_ktask_of(c)->pri_slept == 0 && vec_ktask_of(b)->pri_slept == 0);
        norder = 0;
        CHECK(hook(k, LKL_PRI_ROLE_KTHREAD) == 0 && norder == 0);
        /* no thread keeps a lend: every sleep that lent is matched by exactly one end */
        CHECK(PRI_SUM(ce.lent) == PRI_SUM(ce.ended) + PRI_SUM(ce.leaked));
        ring[0] = 0;
        ps5_pri_dump();
        CHECK(strstr(ring, "ps5: pri ceiling to=710 sleeps=") != NULL && strstr(ring, "lent=3 ended=2 leaked=1 better=2 refused=1 borrowed=0 foreign=1 leak_by_site=0/0/0/1") != NULL);
        CHECK(strstr(ring, "ceiling=710") != NULL);
        CHECK(strstr(ring, "ps5: pri leak #1 tid=") != NULL && strstr(ring, " site=3\n") != NULL && strstr(ring, "ps5: pri leak #2 ") == NULL);       /* WHO leaked: the first leak's tid, comm and site, once */
        ring[0] = 0;
        ps5_pri_exit_dump();
        CHECK(strstr(ring, "ps5: pri exit leak #1 tid=") != NULL);
        free(a); free(k); free(c); free(b); free(f);
    }
#endif
    if (fails)
        return 1;
    printf("ps5_pri_guest_host: ok\n");
    return 0;
}
