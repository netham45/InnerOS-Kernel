/* Host test of LKL_TARGET_GAME_CORES_ONLY (core/target/ps5/ps5_cpu.inc, included by ps5_pri.c): the Game-cores restriction of the core's threads.
 * A struct thread is a byte array with the fields the policy reads (td_tid, td_cpuset -> mask, the bound flag and saved set); cpuset_setthread is a mock that records the call and applies the
 * mask like the kernel (bits outside the parent -> EAGAIN 11).  Built with -DLKL_TARGET_GAME_CORES_ONLY=1 (the policy) and without (nothing bound, nothing counted, nothing printed).
 * Checks: the mask constant (user 0x1fff -> kernel 0xfff8, one source), every thread class, current & game, the floor, a refused call (kept old mask, counted, no retry), a bound thread, the
 * endpoint roles only read, the counters reach the dump, and the default build touches nothing. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_pri.c"                           /* the file under test, statics included */

int (*lkl_host_pri_hook)(void *td, int role);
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

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

struct td { unsigned char b[0x700]; };
static unsigned long long sets[64];
static unsigned nsets;
static struct td *mk(int tid, unsigned long long mask)
{
    struct td *t = calloc(1, sizeof(*t));

    *(int *)(t->b + PS5_TD_TID) = tid;
    sets[nsets] = mask;
    *(unsigned long long **)(t->b + 0x60) = &sets[nsets++];
    return t;
}
static unsigned long long mask_of(struct td *t) { return **(unsigned long long **)(t->b + 0x60); }

/* the kernel mock */
static int calls, mock_rc, last_tid;
static unsigned long long last_req;
static struct td *by_tid[16];
static int mock_setthread(int tid, void *mask)
{
    unsigned long long req = ((unsigned long long *)mask)[0];
    unsigned i;

    calls++;
    last_tid = tid;
    last_req = req;
    for (i = 1; i < 32; i++)
        if (((unsigned long long *)mask)[i] != 0)
            return 22;                          /* a dirty tail would be read by a larger cpuset_t: the policy must zero it */
    if (mock_rc != 0)
        return mock_rc;
    for (i = 0; i < 16; i++)
        if (by_tid[i] != NULL && *(int *)(by_tid[i]->b + PS5_TD_TID) == tid) {
            **(unsigned long long **)(by_tid[i]->b + 0x60) = req;
            return 0;
        }
    return 3;                                   /* ESRCH */
}

int main(void)
{
#if LKL_TARGET_GAME_CORES_ONLY
    struct td *t, *u, *v;
    unsigned long long game = LKL_TARGET_GAME_CORES_MASK;

    /* one constant: the user mask 0..12, the kernel's reversed numbering derived from it (the resource table's `Internal reverse16` column) */
    CHECK(LKL_TARGET_GAME_CORES_USER_MASK == 0x1fffu);
    CHECK(game == 0xfff8ull);
    CHECK(LKL_CPU_REV16(0xea00u) == 0x0057ull);             /* SYSTEM: user 9,11,13,14,15 = internal 0,1,2,4,6 */
    CHECK((game & 0x0007ull) == 0);                         /* the System-only cores (user 13,14,15 = internal 0,1,2) are not in it */
    CHECK(LKL_TARGET_GAME_CORES_MIN == 2u);

    ps5_cpu_set_override = mock_setthread;
    CHECK(lkl_host_cpu_hook == NULL);
    cpu_bind_text(0x1000);
    CHECK(lkl_host_cpu_hook == cpu_hook);
    CHECK(strstr(ring, "ps5: cpu-game bind") != NULL && strstr(ring, "game_mask=fff8") != NULL);

    /* a kthread with the root set: narrowed to current & game, with its own tid, tail zeroed */
    t = mk(100, 0xffff); by_tid[0] = t;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") == 0);
    CHECK(calls == 1 && last_tid == 100 && last_req == 0xfff8ull && mask_of(t) == 0xfff8ull);
    CHECK(cpu_c[CC_TASK].applied == 1 && cpu_c[CC_TASK].seen == 1 && cpu_c[CC_IRQ].seen == 0);

    /* the anchor is its own class; a set that is already inside the Game cores asks nothing */
    u = mk(101, 0x0ff0); by_tid[1] = u;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, u, "lkl-irq") == 0);
    CHECK(calls == 1 && cpu_c[CC_IRQ].inside == 1 && mask_of(u) == 0x0ff0ull);
    CHECK(strcmp(cc_name[CC_IRQ], "kthread-irq") == 0);
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, u, "lkl-irq-x") == 0 && cpu_c[CC_TASK].seen == 2);    /* only the exact name is the anchor */

    /* the kproc's inherited set is the SYSTEM class (internal 0,1,2,4,6): current & game = {4,6}, exactly the two CPUs the CPU-mode gate refuses a class 0 thread: the cpuset would take it and the
     * thread would have no CPU to run on.  Refused by the gate model, no kernel call, the old set kept. */
    v = mk(102, 0x0057); by_tid[2] = v;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, v, "lkl-task") != 0);
    CHECK(calls == 1 && cpu_c[CC_TASK].gate == 1 && cpu_c[CC_TASK].toofew == 1 && mask_of(v) == 0x0057ull);
    /* the same set on a class 2 thread (the gate admits every CPU): current & game = {4,6}: two CPUs = the floor, allowed */
    v = mk(108, 0x0057); by_tid[6] = v;
    *(unsigned *)(v->b + 0x384) = 2;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, v, "lkl-task") == 0);
    CHECK(calls == 2 && last_req == 0x0050ull && mask_of(v) == 0x0050ull);
    /* class 0 with the special flag, or a positive override sum, or class bits 0x30: the gate admits every CPU */
    v = mk(109, 0x0057); by_tid[7] = v; v->b[0xee] = 0x20;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, v, "lkl-task") == 0 && mask_of(v) == 0x0050ull);
    v = mk(110, 0x0057); by_tid[8] = v; *(short *)(v->b + 0x10c) = 1;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, v, "lkl-task") == 0 && mask_of(v) == 0x0050ull);
    v = mk(111, 0x0057); by_tid[9] = v; *(unsigned *)(v->b + 0x384) = 0x30;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, v, "lkl-task") == 0 && mask_of(v) == 0x0050ull);
    CHECK(calls == 5);
    /* class 0x40 (and any class the model does not cover): never narrowed blind */
    v = mk(112, 0xffff); by_tid[10] = v; *(unsigned *)(v->b + 0x384) = 0x40;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, v, "lkl-task") != 0 && cpu_c[CC_TASK].cls == 1 && calls == 5 && mask_of(v) == 0xffffull);

    /* fewer than the floor: kept, counted, no call (a System-only thread, or one CPU of the Game cores) */
    t = mk(103, 0x0007);
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") != 0);
    CHECK(calls == 5 && cpu_c[CC_TASK].toofew == 2 && cpu_c[CC_TASK].gate == 1 && mask_of(t) == 0x0007ull);
    t = mk(104, 0x0058);                                    /* internal 3,4,6: already inside the Game cores: no call */
    by_tid[3] = t;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") == 0 && mask_of(t) == 0x0058ull && calls == 5);
    t = mk(105, 0x0009);                                    /* bits 0 and 3: game & cur = {3}: one CPU: below the floor */
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") != 0 && cpu_c[CC_TASK].toofew == 3 && mask_of(t) == 0x0009ull && calls == 5);

    /* a refused call: counted with the errno, the thread keeps its set and runs on, no retry */
    t = mk(106, 0xffff); by_tid[4] = t;
    mock_rc = 11;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") == 11);
    CHECK(calls == 6 && cpu_c[CC_TASK].refused == 1 && cpu_c[CC_TASK].last_errno == 11 && mask_of(t) == 0xffffull);
    mock_rc = 0;

    /* no readable set */
    t = calloc(1, sizeof(*t));
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") != 0 && cpu_c[CC_TASK].nomask == 1 && calls == 6);

    /* a thread that sched_bind bound: its normal set is the saved one (td+0x608), not the inline singleton */
    t = mk(107, 0xffff); by_tid[5] = t;
    {
        static unsigned long long singleton = 0x4000;
        unsigned long long *normal = *(unsigned long long **)(t->b + 0x60);

        *(unsigned short *)(t->b + 0x600) = 1;
        *(unsigned long long **)(t->b + 0x608) = normal;
        *(unsigned long long **)(t->b + 0x60) = &singleton;
        CHECK(cpu_td_mask(t) == 0xffffull);
    }

    /* the endpoint hooks only read: inherited inside / outside, never a kernel call */
    {
        const int before = calls;

        t = mk(200, 0xfff8);
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_FORK1, t, NULL) == 0 && cpu_c[CC_FORK1].inside == 1);
        t = mk(201, 0xffff);
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, t, NULL) == 0 && cpu_c[CC_THREAD].outside == 1 && cpu_c[CC_THREAD].inside == 0);
        CHECK(calls == before && mask_of(t) == 0xffffull);
    }

    /* the counters reach the dump, per class */
    ring[0] = 0;
    cpu_dump();
    CHECK(strstr(ring, "ps5: stats: cpu-game state=armed mask=fff8 user=1fff min=2") != NULL);
    CHECK(strstr(ring, "cpu-game kthread-task seen=") != NULL && strstr(ring, "refused=1") != NULL && strstr(ring, "errno=11") != NULL && strstr(ring, "toofew=3") != NULL && strstr(ring, "gate=1") != NULL && strstr(ring, "class=1") != NULL);
    CHECK(strstr(ring, "cpu-game kthread-irq seen=1") != NULL && strstr(ring, "cpu-game fork1 seen=1") != NULL && strstr(ring, "cpu-game thread seen=1") != NULL);
    CHECK(strstr(ring, "outside=1") != NULL);
    {   /* every line fits the 199-byte lkl_printf buffer */
        char *l = ring;

        while (*l) {
            char *e = strchr(l, '\n');

            CHECK(e != NULL && (size_t)(e - l) < 199);
            if (e == NULL)
                break;
            l = e + 1;
        }
    }
    ring[0] = 0;
    ps5_pri_dump();                                         /* the 15 s dump carries it */
    CHECK(strstr(ring, "ps5: stats: cpu-game state=armed") != NULL);
#else
    /* default build: nothing bound, nothing counted, nothing printed */
    cpu_bind_text(0x1000);
    CHECK(lkl_host_cpu_hook == NULL);
    cpu_dump();
    ps5_pri_dump();
    CHECK(strstr(ring, "cpu-game") == NULL);
    CHECK(strstr(ring, "ps5: cpu-game") == NULL);
#endif
    if (fails)
        return 1;
    printf("ps5_cpu_host: ok\n");
    return 0;
}
