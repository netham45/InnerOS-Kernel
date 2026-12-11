/* Host test of the default-off LKL_PRI_BORN observer of core/target/ps5/ps5_pri.c (docs/PS5_LEASE_HOLDER_PREEMPTION.md section 9): for every new guest thread the proc layer reports the creator's tuple, the new thread's
 * tuple right after it took its fields (stage 0) and after the scheduler was told (stage 1); the observer keeps a bounded lock-free histogram and prints it with the pri dump.  It reads td u16 fields only and sets
 * nothing.  Built with -DLKL_PRI_BORN=1 (the histogram, a concurrent run) and without (no hook installed, no `born` line). */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "ps5_fw_golden.h"
#ifdef PS5_PRI_BORN_MUTANT
static void split_born_increment(void);
#endif
#include "ps5_pri.c"                           /* the file under test, statics included */

#ifdef PS5_PRI_BORN_MUTANT
static pthread_barrier_t born_increment_barrier;
static int synchronize_increment;

static void split_born_increment(void)
{
    unsigned long long current = __atomic_load_n(&born_calls, __ATOMIC_RELAXED);
    /* Model a non-atomic increment without C data-race UB. In the worker
       phase, force competing calls to load before any stores complete. */
    if (synchronize_increment)
        pthread_barrier_wait(&born_increment_barrier);
    __atomic_store_n(&born_calls, current + 1, __ATOMIC_RELAXED);
}
#endif

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid,
				    struct lkl_host_priority *priority);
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

struct td { unsigned char b[0x700]; };
static void set(struct td *t, unsigned pri, unsigned base, unsigned user)
{
    *(unsigned short *)(t->b + PS5_TD_PRIORITY) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_BASE_PRI) = (unsigned short)base;
    *(unsigned short *)(t->b + PS5_TD_PRI_CLASS) = 10;
    *(unsigned short *)(t->b + PS5_TD_USER_PRI) = (unsigned short)user;
}
static struct td *mk(unsigned pri, unsigned base, unsigned user) { struct td *t = calloc(1, sizeof(*t)); set(t, pri, base, user); return t; }

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#if LKL_PRI_BORN
/* one creation as the proc layer reports it: stage 0 sees the child as the copy / fork1 left it (t0), then the scheduler step turns it into t1 */
static void born(int path, struct td *creator, struct td *child, unsigned t0_pri, unsigned t0_base, unsigned t0_user, unsigned t1_pri, unsigned t1_base, unsigned t1_user)
{
    unsigned long long ck;

    set(child, t0_pri, t0_base, t0_user);
    ck = lkl_host_born_hook(path, creator, child, 0);
    CHECK(ck != 0);
    set(child, t1_pri, t1_base, t1_user);
    CHECK(lkl_host_born_hook(path, creator, child, ck) == 0);
}

static struct td *g_cr[4], *g_ch[4];
static void *worker(void *a)
{
    long w = (long)a;
    int i;

    for (i = 0; i < 2000; i++)
        born(LKL_BORN_THREAD, g_cr[w], g_ch[w], 700, 700, 700, 255, 255, 255 - (unsigned)(i & 3));    /* 4 tuples shared by all 4 workers */
    return NULL;
}
#endif

int main(void)
{
    if (ps5_fw_bind_golden() != 0)
        return 2;
#if LKL_PRI_BORN
    struct td *cr = mk(700, 700, 700), *c255 = mk(255, 255, 255), *ch = mk(0, 0, 0), *k68 = mk(68, 68, 700);
    unsigned i;
    pthread_t th[4];

    CHECK(lkl_host_born_hook == NULL);
    ps5_pri_bind(0x1000, NULL);
    CHECK(lkl_host_born_hook != NULL);
    /* the three stories the console run has to tell apart: copied from the creator, assigned by the scheduler, a fork1 child of the 68 kthread */
    for (i = 0; i < 3; i++)
        born(LKL_BORN_THREAD, c255, ch, 255, 255, 255, 255, 255, 255);        /* copy: creator 255 -> 255 -> 255 */
    for (i = 0; i < 2; i++)
        born(LKL_BORN_THREAD, cr, ch, 700, 700, 700, 255, 255, 255);         /* assigned by sched_fork_thread: 700 -> 700 -> 255 */
    born(LKL_BORN_FORK1, k68, ch, 68, 68, 700, 700, 700, 700);                  /* a process main thread: the 68 kthread parent -> 700 */
    ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri born path=thr creator=255/255 t0=255/255 t1=255/255 n=3\n") != NULL);
    CHECK(strstr(ring, "ps5: pri born path=thr creator=700/700 t0=700/700 t1=255/255 n=2\n") != NULL);
    CHECK(strstr(ring, "ps5: pri born path=fork1 creator=68/700 t0=68/700 t1=700/700 n=1\n") != NULL);
    CHECK(strstr(ring, "ps5: pri born calls=6 other=0\n") != NULL);
    /* concurrent creators: the histogram neither loses nor double counts a creation */
    ring[0] = 0;
    for (i = 0; i < 4; i++) { g_cr[i] = mk(700, 700, 700); g_ch[i] = mk(0, 0, 0); }
#ifdef PS5_PRI_BORN_MUTANT
    if (pthread_barrier_init(&born_increment_barrier, NULL, 4) != 0)
        return 1;
    synchronize_increment = 1;
#endif
    for (i = 0; i < 4; i++) pthread_create(&th[i], NULL, worker, (void *)(long)i);
    for (i = 0; i < 4; i++) pthread_join(th[i], NULL);
#ifdef PS5_PRI_BORN_MUTANT
    synchronize_increment = 0;
    pthread_barrier_destroy(&born_increment_barrier);
#endif
    {
        unsigned long long sum = 0, other = born_other;

        for (i = 0; i < BORN_N && born_tab[i].key != 0; i++) sum += born_tab[i].n;
        CHECK(sum + other == 6u + 8000u);                                       /* every call counted exactly once */
        CHECK(born_calls == 6u + 8000u);
    }
    /* more distinct tuples than slots: the overflow is counted, never dropped silently */
    {
        unsigned used = 0, free_slots;
        unsigned long long other0 = born_other;

        for (i = 0; i < BORN_N && born_tab[i].key != 0; i++) used++;
        free_slots = BORN_N - used;
        for (i = 0; i < 40; i++)
            born(LKL_BORN_THREAD, cr, ch, 700, 700, 700 - i - 1, 700, 700, 100 + i);       /* 40 new tuples */
        CHECK(born_other - other0 == 40u - free_slots && free_slots < 40u);
        for (i = 0, used = 0; i < BORN_N && born_tab[i].key != 0; i++) used++;
        CHECK(used == BORN_N);
    }
    ring[0] = 0;
    ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri born calls=") != NULL);
    CHECK(strstr(ring, " other=0\n") == NULL);
    /* a hook never writes the threads it looks at */
    set(ch, 123, 124, 125);
    (void)lkl_host_born_hook(LKL_BORN_THREAD, cr, ch, 0);
    CHECK(*(unsigned short *)(ch->b + PS5_TD_PRIORITY) == 123 && *(unsigned short *)(ch->b + PS5_TD_BASE_PRI) == 124 && *(unsigned short *)(ch->b + PS5_TD_USER_PRI) == 125);
#else
    ps5_pri_bind(0x1000, NULL);
    CHECK(lkl_host_born_hook == NULL);                                           /* the default build installs no observer ... */
    ps5_pri_dump();
    CHECK(strstr(ring, "born") == NULL);                                         /* ... and prints nothing about it */
    CHECK(strstr(ring, "ps5: pri cfg") != NULL);
#endif
    if (fails)
        return 1;
    printf("ps5_pri_born_host: ok\n");
    return 0;
}
