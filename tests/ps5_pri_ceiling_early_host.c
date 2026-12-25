/* Host test of the lease ceiling's decisions that need no thread lock (core/target/ps5/ps5_pri.c, -DLKL_SMP=1 -DLKL_PRI_CEILING=680, no rescue) and of its cycle counters:
 *  - an endpoint acquiring the token at a priority worse than the ceiling is lent under its thread lock (lock, lend, unlock) and its entry's end ends the lend (lock, unlend, unlock);
 *  - an endpoint whose priority is already the ceiling or better (a kernel lend, the halt boost) is neither locked nor lent, and has nothing to end;
 *  - a re-acquire inside a hold the lend already covers takes no lock;
 *  - a thread that is not an endpoint (a kthread, the pump) takes no lock;
 *  - `ps5: pri ceiling cycles` counts exactly the locked decisions and the locked ends. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"                           /* the file under test, statics included */

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid, struct lkl_host_priority *priority);
unsigned int lkl_host_pri_remote;
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
static char ring[1 << 16];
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
static void *g_cur;
void *lkl_host_curthread(void) { return g_cur; }

static struct lkl_ktask g_kt[8];
static void *g_ktd[8];
struct lkl_ktask *vec_ktask_of(void *td)
{
    int i;

    for (i = 0; i < 8; i++)
        if (g_ktd[i] == td && td != NULL)
            return &g_kt[i];
    return NULL;
}
int vec_ktask_registered(void *td) { return vec_ktask_of(td) != NULL; }

struct td { unsigned char b[0x700]; };
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static struct td *mk(unsigned pri, int endpoint, void *lock)
{
    static int n;
    struct td *t = calloc(1, sizeof(*t));

    *(unsigned short *)(t->b + PS5_TD_PRIORITY) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_BASE_PRI) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_PRI_CLASS) = 2;
    *(unsigned short *)(t->b + PS5_TD_USER_PRI) = (unsigned short)pri;
    *(void **)t->b = lock;
    if (endpoint) {
        g_ktd[n] = t;
        memset(&g_kt[n], 0, sizeof(g_kt[n]));
        n++;
    }
    return t;
}
static unsigned short pri_of(struct td *t) { return *(unsigned short *)(t->b + PS5_TD_PRIORITY); }

static char order[64];
static int norder;
static void *lock_a;
static void m_lock(void *td, int o, const char *f, int l) { (void)td; (void)o; (void)f; (void)l; order[norder++] = 'L'; }
static void m_unlock(void *word, int o, const char *f, int l) { (void)o; (void)f; (void)l; order[norder++] = word == (void *)((char *)lock_a + PS5_MTX_LOCK_OFF) ? 'U' : 'X'; }
static void m_nop(void *td, unsigned prio) { (void)td; (void)prio; }
static void m_lend(void *td, unsigned prio) { order[norder++] = 'l'; *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio; }
static void m_unlend(void *td, unsigned prio)
{
    (void)prio;
    order[norder++] = 'n';
    *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = *(unsigned short *)((char *)td + PS5_TD_BASE_PRI);
}
static void reset(void) { norder = 0; memset(order, 0, sizeof(order)); }

int main(void)
{
    static struct lkl_kimports ki;
    struct td *a, *b, *k;

    CHECK(ps5_fw_bind_golden() == 0);
    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_sched_override = m_nop;
    ps5_pri_user_override = m_nop;
    ps5_pri_lend_override = m_lend;
    ps5_pri_unlend_override = m_unlend;
    lock_a = calloc(1, 0x40);
    ps5_pri_bind(0x1000, &ki);
    CHECK(lkl_core_host_ops.sleep_pri != NULL);

    a = mk(740, 1, lock_a);                     /* a guest endpoint at its mapping */
    b = mk(680, 1, lock_a);                     /* an endpoint the kernel lent the ceiling (or better) */
    k = mk(680, 0, lock_a);                     /* a kthread: not an endpoint */

    /* acquisition: lent under the thread lock */
    reset();
    g_cur = a;
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_ACQUIRED);
    CHECK(strcmp(order, "LlU") == 0 && pri_of(a) == 680 && PRI_SUM(ce.lent) == 1 && PRI_SUM(ce.acquired) == 1);
    CHECK(PRI_SUM(cec.lock_n) == 1);

    /* a re-acquire inside the same hold: no lock, no second lend */
    reset();
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_ACQUIRED);
    CHECK(order[0] == 0 && PRI_SUM(ce.lent) == 1 && PRI_SUM(cec.lock_n) == 1);

    /* the release ends the lend under the lock, once */
    reset();
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_RELEASED);
    CHECK(strcmp(order, "LnU") == 0 && pri_of(a) == 740 && PRI_SUM(ce.ended) == 1 && PRI_SUM(cec.end_n) == 1);
    reset();
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_RELEASED);                     /* a release with nothing lent: no lock */
    CHECK(order[0] == 0 && PRI_SUM(cec.end_n) == 1);

    /* an endpoint already at the ceiling: no lock, no lend, nothing to end, counted better */
    reset();
    g_cur = b;
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_ACQUIRED);
    lkl_core_host_ops.sleep_pri(1);                                         /* a sleep site too */
    CHECK(order[0] == 0 && PRI_SUM(ce.lent) == 1 && PRI_SUM(ce.better) == 2 && PRI_SUM(cec.lock_n) == 1);
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_RELEASED);
    CHECK(order[0] == 0 && PRI_SUM(cec.end_n) == 1 && pri_of(b) == 680);
    *(unsigned short *)(b->b + PS5_TD_PRIORITY) = 100;                      /* better than the ceiling */
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_ACQUIRED);
    CHECK(order[0] == 0 && PRI_SUM(ce.lent) == 1 && PRI_SUM(ce.better) == 3 && pri_of(b) == 100);

    /* a thread that is not an endpoint: no lock (the acquisition path returns before any decision) */
    reset();
    g_cur = k;
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_ACQUIRED);
    lkl_core_host_ops.sleep_pri(PS5_PRI_SITE_RELEASED);
    CHECK(order[0] == 0 && PRI_SUM(cec.lock_n) == 1 && PRI_SUM(cec.end_n) == 1);

    /* the cycle counters: counts match the locked decisions / ends exactly, sums only grow, the line is printed */
    CHECK(PRI_SUM(cec.lock_max) <= PRI_SUM(cec.lock_cyc) && PRI_SUM(cec.end_max) <= PRI_SUM(cec.end_cyc));
    ring[0] = 0;
    ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri ceiling cycles lock_n=1 lock_avg=") != NULL && strstr(ring, " end_n=1 end_avg=") != NULL);
    ring[0] = 0;
    ps5_pri_exit_dump();
    CHECK(strstr(ring, "ps5: pri exit ceiling cycles lock_n=1 ") != NULL);

    if (fails) {
        fprintf(stderr, "ps5_pri_ceiling_early_host: %d failures\n", fails);
        return 1;
    }
    printf("ps5_pri_ceiling_early_host: ok\n");
    return 0;
}
