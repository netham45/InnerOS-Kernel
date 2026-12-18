/* Host test of the default LKL_PRI_KTHREAD policy of core/target/ps5/ps5_pri.c (built by tests/ps5_pri_kthread_host.py with no priority flag at all): every LKL kthread is moved out of Sony's kernel priority range (68)
 * at its start through sched_prio under its thread lock: the IRQ pump to 700, every other kthread to 705; a thread already worse, a capped thread and a thread the kernel lends to are left alone; no other role does anything. */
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
static void *g_cur, *g_owner;
void *lkl_host_curthread(void) { return g_cur; }
void *ps5_prof_owner_now(void) { return g_owner; }
struct lkl_ktask *vec_ktask_of(void *td) { (void)td; return NULL; }
int vec_ktask_registered(void *td) { (void)td; return 0; }

struct td { unsigned char b[0x700]; };
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static struct td *mk(const char *name, unsigned pri, unsigned base, int flag, unsigned tdflags)
{
    struct td *t = calloc(1, sizeof(*t));

    *(unsigned short *)(t->b + PS5_TD_PRIORITY) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_BASE_PRI) = (unsigned short)base;
    *(unsigned short *)(t->b + PS5_TD_PRI_CLASS) = 10;
    *(unsigned short *)(t->b + PS5_TD_USER_PRI) = 700;
    *(int *)(t->b + PS5_TD_FLAG5A8) = flag;
    *(unsigned *)(t->b + PS5_TD_FLAGS) = tdflags;
    strncpy((char *)t->b + PS5_TD_NAME, name, 15);
    return t;
}
static unsigned short pri_of(struct td *t) { return *(unsigned short *)(t->b + PS5_TD_PRIORITY); }
static unsigned short base_of(struct td *t) { return *(unsigned short *)(t->b + PS5_TD_BASE_PRI); }

static char order[64];
static int norder;
static void *lock_a;
static void m_lock(void *td, int o, const char *f, int l) { (void)td; (void)o; (void)f; (void)l; order[norder++] = 'L'; }
static void m_unlock(void *word, int o, const char *f, int l) { (void)o; (void)f; (void)l; order[norder++] = word == (void *)((char *)lock_a + PS5_MTX_LOCK_OFF) ? 'U' : 'X'; }
static void m_nop(void *td, unsigned prio) { (void)td; (void)prio; }
static void m_sched(void *td, unsigned prio)
{
    order[norder++] = 's';
    *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio;
    *(unsigned short *)((char *)td + PS5_TD_BASE_PRI) = (unsigned short)prio;
}

static void run(struct td *t, int role) { norder = 0; memset(order, 0, sizeof(order)); lkl_host_pri_hook(t, role); }

int main(void)
{
    static struct lkl_kimports ki;
    struct td *t;

    CHECK(ps5_fw_bind_golden() == 0);
    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_sched_override = m_sched;
    ps5_pri_user_override = m_nop;
    ps5_pri_lend_override = m_nop;
    ps5_pri_unlend_override = m_nop;
    lock_a = calloc(1, 0x40);
    ps5_pri_bind(0x1000, &ki);
    CHECK(lkl_host_pri_hook != NULL);

    /* a guest-carrying kthread at Sony's 68: set to 680 (real-time) under its thread lock, the lock released through td_lock + mtx_lock offset */
    t = mk("lkl-task", 68, 68, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LsU") == 0);
    CHECK(pri_of(t) == 680 && base_of(t) == 680);
    CHECK(kth.set == 1 && kth.n == 1);

    /* the other roles do nothing */
    t = mk("lkl-task", 68, 68, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_ENTRY);
    CHECK(order[0] == 0 && pri_of(t) == 68);
    run(t, LKL_PRI_ROLE_LEAVE);
    CHECK(order[0] == 0 && pri_of(t) == 68);

    /* the IRQ pump goes to 680 like every other kthread, with and without an index; a name that merely starts alike is a worker (still 680) */
    t = mk("lkl-irq", 68, 68, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LsU") == 0 && pri_of(t) == 680 && base_of(t) == 680 && kth.irq == 1);
    t = mk("lkl-irq2", 68, 68, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LsU") == 0 && pri_of(t) == 680 && kth.irq == 2);
    t = mk("lkl-irqx", 68, 68, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LsU") == 0 && pri_of(t) == 680);

    /* already at or worse than 680 (the pf threads, 767; a thread the policy already placed): untouched */
    t = mk("lkl-pf", 767, 767, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LU") == 0 && pri_of(t) == 767 && kth.already == 1);
    t = mk("lkl-task", 680, 680, 0, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LU") == 0 && pri_of(t) == 680 && kth.already == 2);

    /* a thread the kernel caps (td+0x5a8 < 0) or is lending to: left alone */
    t = mk("lkl-task", 68, 68, -1, 0);
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LU") == 0 && pri_of(t) == 68 && kth.refused == 1);
    t = mk("lkl-task", 68, 68, 0, (unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT));
    *(void **)t->b = lock_a;
    run(t, LKL_PRI_ROLE_KTHREAD);
    CHECK(strcmp(order, "LU") == 0 && pri_of(t) == 68 && kth.refused == 2);

    /* the scheme: Sony's kernel threads (68) < every core kthread, pump included (680, real-time) < the guests' real-time band (711..719) < nice (720..759) < the pf threads (767); nothing of ours stays in the kernel range */
    CHECK(LKL_PRI_KTHREAD == 680 && LKL_PRI_REALTIME == 680);
    {
        static const char *const names[] = { "lkl-task", "lkl-irq", "lkl-umh", "lkl-hlock", "lkl-wait", "lkl-launcher", "lkl-prof", "lkl-pdump", "lkl-modules", "lkl-halt", "lkl-gpu", "lkl-pf", "lkl-pf-hb", "lkl-pf-gc", "lkl-pf-clock", "lkl-hostwait" };
        unsigned i;

        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            t = mk(names[i], 68, 68, 0, 0);
            *(void **)t->b = lock_a;
            run(t, LKL_PRI_ROLE_KTHREAD);
            CHECK(pri_of(t) >= 680 && base_of(t) >= 680);
        }
    }

    ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri kthread to=680 n=24 set=20 irq=3 already=2 refused=2") != NULL);

    if (fails) {
        fprintf(stderr, "ps5_pri_kthread_host: %d failures\n", fails);
        return 1;
    }
    printf("ps5_pri_kthread_host: ok\n");
    return 0;
}
