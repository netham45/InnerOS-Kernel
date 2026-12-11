/* Host test of the default-off LKL_PRI_CLAMP policy of core/target/ps5/ps5_pri.c: a guest endpoint thread whose priority is better than the clamp is set back through sched_user_prio + sched_prio
 * (thread locked, unlock word of the CURRENT thread lock); threads at or worse than the clamp, capped (0x5a8 < 0) threads and threads the kernel lends to are left alone and counted; kthreads and
 * LEAVE are never touched; the hook never asks for a LEAVE (returns 0). */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"                           /* the file under test, statics included */

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid,
				    struct lkl_host_priority *priority);
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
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

struct td { unsigned char b[0x700]; };
static struct td *mk(unsigned pri, unsigned base, unsigned user, int flag, unsigned tdflags)
{
    struct td *t = calloc(1, sizeof(*t));

    *(unsigned short *)(t->b + PS5_TD_PRIORITY) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_BASE_PRI) = (unsigned short)base;
    *(unsigned short *)(t->b + PS5_TD_PRI_CLASS) = 10;
    *(unsigned short *)(t->b + PS5_TD_USER_PRI) = (unsigned short)user;
    *(int *)(t->b + PS5_TD_FLAG5A8) = flag;
    *(unsigned *)(t->b + PS5_TD_FLAGS) = tdflags;
    return t;
}
static unsigned short us(struct td *t, unsigned off) { return *(unsigned short *)(t->b + off); }

static char order[32]; static int norder; static void *lock_a;
static void m_lock(void *td, int o, const char *f, int l) { (void)td; (void)o; (void)f; (void)l; order[norder++] = 'L'; }
static void m_unlock(void *word, int o, const char *f, int l) { (void)o; (void)f; (void)l; order[norder++] = word == (void *)((char *)lock_a + PS5_MTX_LOCK_OFF) ? 'U' : 'X'; }
static void m_user(void *td, unsigned prio) { order[norder++] = 'u'; *(unsigned short *)((char *)td + PS5_TD_USER_PRI) = (unsigned short)prio; }
static void m_sched(void *td, unsigned prio)
{
    order[norder++] = 'S';
    *(unsigned short *)((char *)td + PS5_TD_BASE_PRI) = (unsigned short)prio;
    *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio;
}
static void m_nop(void *td, unsigned prio) { (void)td; (void)prio; order[norder++] = '!'; }


static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(void)
{
    static struct lkl_kimports ki;
    struct td *t;
    int (*hook)(void *, int);
    CHECK(ps5_fw_bind_golden() == 0);

    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_sched_override = m_sched; ps5_pri_user_override = m_user; ps5_pri_lend_override = m_nop; ps5_pri_unlend_override = m_nop;
    lock_a = calloc(1, 0x40);
    ps5_pri_bind(0x1000, &ki);
    hook = (int (*)(void *, int))lkl_host_pri_hook;
    CHECK(hook != NULL);
    if (hook == NULL)
        return 1;

    /* the K/L/M group: priority 255 everywhere -> clamped to 720 through user_prio then prio under the thread lock */
    t = mk(255, 255, 255, 0, 0); *(void **)t = lock_a; norder = 0;
    CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0);
    order[norder] = 0;
    CHECK(strcmp(order, "LuSU") == 0);
    CHECK(us(t, PS5_TD_USER_PRI) == 720 && us(t, PS5_TD_BASE_PRI) == 720 && us(t, PS5_TD_PRIORITY) == 720);
    norder = 0; CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 0);                    /* the next entry: already at the clamp, nothing */
    free(t);
    /* a thread only partly better (user_pri 255, base 720) is also fixed */
    t = mk(720, 720, 255, 0, 0); *(void **)t = lock_a; norder = 0;
    CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 4 && us(t, PS5_TD_USER_PRI) == 720);
    free(t);
    /* worse than the clamp, equal to the clamp, the default 700 is BETTER than 720: 700 is clamped too (the guest must not tie with the compositor) */
    t = mk(760, 760, 760, 0, 0); norder = 0; CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 0 && us(t, PS5_TD_PRIORITY) == 760); free(t);
    t = mk(720, 720, 720, 0, 0); norder = 0; CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 0); free(t);
    t = mk(700, 700, 700, 0, 0); *(void **)t = lock_a; norder = 0; CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 4 && us(t, PS5_TD_PRIORITY) == 720); free(t);
    /* a capped thread (0x5a8 < 0) is refused, a thread the kernel lends to is left alone */
    t = mk(255, 255, 255, (int)0x80000000u, 0); norder = 0; CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 0 && us(t, PS5_TD_PRIORITY) == 255); free(t);
    t = mk(255, 700, 700, 0, 1); norder = 0; CHECK(hook(t, LKL_PRI_ROLE_ENTRY) == 0 && norder == 0 && us(t, PS5_TD_PRIORITY) == 255); free(t);
    /* kthread role and LEAVE never touch anything */
    t = mk(68, 68, 700, 0, 0); norder = 0; CHECK(hook(t, LKL_PRI_ROLE_KTHREAD) == 0 && hook(t, LKL_PRI_ROLE_LEAVE) == 0 && norder == 0 && us(t, PS5_TD_PRIORITY) == 68); free(t);
    ring[0] = 0; ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri cfg elev=0 clamp=720 state=armed") != NULL);
    CHECK(strstr(ring, "ps5: pri clamp to=720 n=3 refused=1 borrowed=1") != NULL);
    return fails ? 1 : (printf("ps5_pri_clamp_host: ok\n"), 0);
}
