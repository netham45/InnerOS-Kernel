/* Host test of the PS5 BOOT CPU policy. A mock Sony cpuset_setthread records
 * requests and checks the calling thread, mask, and reserved words. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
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
static char pin_proc;
void *lkl_host_thread_pin(void *td) { return td ? &pin_proc : NULL; }   /* ps5_pri.c's rescue path: the process of a live thread, held */
void lkl_host_thread_unpin(void *proc) { (void)proc; }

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
    struct td *t, *u, *v;
    unsigned long long game = LKL_TARGET_GAME_CORES_MASK;
    unsigned mask;
    CHECK(ps5_fw_bind_golden() == 0);
    CHECK(ps5_fw_cpumode_pair_mask(0) == 0x50ull); /* fixed 10.60 form never dereferences text */

    /* one constant: the user mask 0..12, the kernel's reversed numbering derived from it (the resource table's `Internal reverse16` column) */
    CHECK(LKL_TARGET_GAME_CORES_USER_MASK == 0x1fffu);
    CHECK(game == 0xfff8ull);
    CHECK(LKL_TARGET_PS5_CPU_COUNT(0) == 13u && LKL_TARGET_PS5_CPU_COUNT(1) == 16u);
    CHECK(LKL_CPU_REV16(0xea00u) == 0x0057ull);             /* SYSTEM: user 9,11,13,14,15 = internal 0,1,2,4,6 */
    CHECK((game & 0x0007ull) == 0);                         /* the System-only cores (user 13,14,15 = internal 0,1,2) are not in it */
    CHECK(LKL_TARGET_GAME_CORES_MIN == 2u);
    /* All native masks, including the two-CPU floor boundary and sparse sets. */
    for (mask = 0; mask <= PS5_ALL_CPUS; mask++) {
        unsigned value = mask, count = 0;

        while (value) {
            count += value & 1u;
            value >>= 1;
        }
        CHECK(cpu_mask_popcount16(mask) == count);
    }

    ps5_cpu_set_override = mock_setthread;
    CHECK(lkl_host_cpu_hook == NULL);
    cpu_bind_text(0x1000);
    CHECK(lkl_host_cpu_hook == cpu_hook);
    CHECK(strstr(ring, "ps5: cpu-game bind") != NULL && strstr(ring, "game_mask=fff8") != NULL);
    /* PREPARE starts the anchor before BOOT; all-CPU mode must not alter it. */
    t = mk(100, PS5_ALL_CPUS); by_tid[0] = t;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-irq") == 0);
    CHECK(calls == 0 && mask_of(t) == PS5_ALL_CPUS && cpu_c[CC_IRQ].seen == 0);
    lkl_target_ps5_cpu_policy(1);

    /* a kthread with the root set: narrowed to current & game, with its own tid, tail zeroed */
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

    /* LKL_CTL_CPUSET: the calling thread narrows itself (USER numbering in and out), by the same kernel call, never beyond what it has, the Game cores and the CPU-mode gate */
    {
        unsigned long long after, allowed;
        unsigned kerrno;
        const int before = calls;

        t = mk(300, 0xfff8); by_tid[11] = t;                    /* a class 0 thread with the Game set: the gate refuses it internal 4 and 6 (user 11 and 9) */
        CHECK(lkl_target_ps5_cpu_set_self(t, 0, 0, &after, &allowed, &kerrno) == 0);
        CHECK(after == 0x1fffull && allowed == 0x15ffull && kerrno == 0 && calls == before && mask_of(t) == 0xfff8ull);   /* GET asks nothing: user 0-12, minus the gated 9 and 11 */
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0x00ffull, &after, &allowed, &kerrno) == 0);   /* user 0-7 = internal 8-15 */
        CHECK(calls == before + 1 && last_tid == 300 && last_req == 0xff00ull && mask_of(t) == 0xff00ull && after == 0x00ffull && allowed == 0x15ffull);
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0x00ffull, &after, &allowed, &kerrno) == 0 && calls == before + 1);     /* the same set again: no call */
        CHECK(allowed == 0x00ffull);                            /* what it has now is what it may use */
        CHECK(cpu_c[CC_PIN].applied == 1 && cpu_c[CC_PIN].inside == 1);
        /* bits it does not have, System-only CPUs, the gated ones: never asked */
        t = mk(301, 0xffff); by_tid[12] = t;
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0xffffull, &after, &allowed, &kerrno) == 0);
        CHECK(last_tid == 301 && last_req == 0xffa8ull && (last_req & 0x0057ull) == 0);    /* user 13-15 (internal 0-2) and the gated internal 4, 6 are not in it */
        CHECK(after == LKL_CPU_REV16(0xffa8ull));
        t = mk(302, 0xffff); by_tid[13] = t;
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0xea00ull, &after, &allowed, &kerrno) == LKL_EINVAL);   /* user 9, 11, 13-15: nothing the thread may use is left */
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0x0001ull, &after, &allowed, &kerrno) == LKL_EINVAL);   /* one CPU is below the floor */
        CHECK(lkl_target_ps5_cpu_set_self(t, 2, 0x0000ull, &after, &allowed, &kerrno) == LKL_EINVAL);   /* but none never is */
        CHECK(mask_of(t) == 0xffffull && calls == before + 2 && cpu_c[CC_PIN].toofew == 3);
        /* the probe's flag: one CPU is enough (user 5 = internal 10) */
        CHECK(lkl_target_ps5_cpu_set_self(t, 2, 0x0020ull, &after, &allowed, &kerrno) == 0 && last_req == 0x0400ull && after == 0x0020ull && calls == before + 3);
        t = mk(305, 0xffff); by_tid[14] = t;
        /* a refused kernel call: LKL_EAGAIN with the errno, the old set */
        mock_rc = 11;
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0x00ffull, &after, &allowed, &kerrno) == LKL_EAGAIN && kerrno == 11);
        CHECK(cpu_c[CC_PIN].refused == 1 && cpu_c[CC_PIN].last_errno == 11 && mask_of(t) == 0xffffull && after == LKL_CPU_REV16(0xffffull));
        mock_rc = 0;
        /* a class the gate model does not cover, and no readable set */
        t = mk(303, 0xffff); *(unsigned *)(t->b + 0x384) = 0x40;
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0x00ffull, &after, &allowed, &kerrno) == LKL_EPERM && calls == before + 4);
        t = calloc(1, sizeof(*t));
        CHECK(lkl_target_ps5_cpu_set_self(t, 1, 0x00ffull, &after, &allowed, &kerrno) == LKL_ENXIO);
        /* the policy `all CPUs`: no native affinity action */
        lkl_target_ps5_cpu_policy(0);
        CHECK(lkl_target_ps5_cpu_set_self(mk(304, 0xffff), 1, 0x00ffull, &after, &allowed, &kerrno) == LKL_EPERM && calls == before + 4);
        lkl_target_ps5_cpu_policy(1);
    }

    /* the endpoint hooks never make a kernel call: they count the inherited set, and give a guest thread that holds the Game set the class of a title's thread, so that the gate admits it on all
     * 13 CPUs.  Never one whose set is wider or narrower: Sony writes the Game mask into a class 2 thread's cpuset object when it is killed. */
    {
        const int before = calls;

        t = mk(200, 0xfff8);
        CHECK((mask_of(t) & cpu_gate_eligible(t)) == 0xffa8ull);                /* 11 CPUs before */
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_FORK1, t, NULL) == 0 && cpu_c[CC_FORK1].inside == 1);
        CHECK(*(unsigned *)(t->b + 0x384) == 2u && (mask_of(t) & cpu_gate_eligible(t)) == 0xfff8ull);
        CHECK(cpu_c[CC_FORK1].eligible_and == 0xfff8ull && mask_of(t) == 0xfff8ull);
        CHECK(cpu_mask_popcount16(mask_of(t) & cpu_gate_eligible(t)) == LKL_TARGET_PS5_CPU_COUNT(0));      /* what the guest is told */
        t = mk(202, 0xfff8);
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, t, NULL) == 0 && *(unsigned *)(t->b + 0x384) == 2u && cpu_c[CC_THREAD].inside == 1);
        t = mk(203, 0xff00);
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, t, NULL) == 0 && *(unsigned *)(t->b + 0x384) == 0u && cpu_c[CC_THREAD].inside == 2);
        t = mk(204, 0xfff8);                                    /* one of our kernel threads: its class is not ours to set */
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") == 0 && *(unsigned *)(t->b + 0x384) == 0u);
        lkl_target_ps5_cpu_policy(0);
        t = mk(205, 0xfff8);
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, t, NULL) == 0 && *(unsigned *)(t->b + 0x384) == 0u);
        lkl_target_ps5_cpu_policy(1);
        t = mk(201, 0xffff);
        CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, t, NULL) == 0 && cpu_c[CC_THREAD].outside == 1 && cpu_c[CC_THREAD].inside == 2);
        CHECK(*(unsigned *)(t->b + 0x384) == 0u);
        CHECK(calls == before && mask_of(t) == 0xffffull);
    }

    /* the counters reach the dump, per class */
    ring[0] = 0;
    cpu_dump();
    CHECK(strstr(ring, "ps5: stats: cpu-game state=game mask=fff8 user=1fff min=2") != NULL);
    CHECK(strstr(ring, "cpu-game kthread-task seen=") != NULL && strstr(ring, "refused=1") != NULL && strstr(ring, "errno=11") != NULL && strstr(ring, "toofew=3") != NULL && strstr(ring, "gate=1") != NULL && strstr(ring, "class=1") != NULL);
    CHECK(strstr(ring, "cpu-game kthread-irq seen=1") != NULL && strstr(ring, "cpu-game fork1 seen=1") != NULL && strstr(ring, "cpu-game thread seen=3") != NULL);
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
    CHECK(strstr(ring, "ps5: stats: cpu-game state=game") != NULL);
    /* Game policy may be disabled before a clean new BOOT; all takes no native affinity action. */
    lkl_target_ps5_cpu_policy(0);
    const int prev = calls;
    CHECK(lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, t, "lkl-task") == 0);
    CHECK(calls == prev && mask_of(t) == PS5_ALL_CPUS);
    /* Rebind the same wire ID with the tagged 13.60 form. Both table entries
     * and the mutable selector are read on every gate evaluation. */
    {
        unsigned char image[0x400] __attribute__((aligned(8))) = {0};
        unsigned char *wire = ps5_fw_golden_storage;
        ps5_u64 binding = (1ull << 63) | (0x100ull << 32) | 0x200ull;
        struct td thread = {0};
        ps5_u32 *selector = (ps5_u32 *)(void *)(image + 0x100);
        ps5_u32 *pair = (ps5_u32 *)(void *)(image + 0x200);

        pair[0] = 4; pair[1] = 6;
        pair[2] = 8; pair[3] = 10;
        memcpy(wire + 96 + 8 * PS5_FW_PS5_CONST_CPUMODE_PAIR_EXCLUDED, &binding, sizeof(binding));
        CHECK(ps5_fw_bind(wire, ps5_fw_golden_size()) == 0);
        cpu_bind_text((ps5_u64)(unsigned long)image);
        CHECK(ps5_fw_cpumode_pair_mask((ps5_u64)(unsigned long)image) == 0x50);
        CHECK(cpu_gate_eligible(&thread) == 0xffafull);
        *selector = 1;
        CHECK(ps5_fw_cpumode_pair_mask((ps5_u64)(unsigned long)image) == 0x500);
        CHECK(cpu_gate_eligible(&thread) == 0xfaffull);
        *selector = 2;
        CHECK(ps5_fw_cpumode_pair_mask((ps5_u64)(unsigned long)image) == 0);
        CHECK(cpu_gate_eligible(&thread) == 0); /* unknown class, never narrow */
        *selector = 1;
        pair[2] = 16;
        CHECK(ps5_fw_cpumode_pair_mask((ps5_u64)(unsigned long)image) == 0);
        CHECK(cpu_gate_eligible(&thread) == 0);
        pair[2] = pair[3];
        CHECK(ps5_fw_cpumode_pair_mask((ps5_u64)(unsigned long)image) == 0);
    }
    if (fails)
        return 1;
    printf("ps5_cpu_host: ok\n");
    return 0;
}
