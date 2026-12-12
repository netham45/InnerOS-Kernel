/*
 * Host test of the runnable-wait tracker (kernel/arch/lkl/kernel/wait_track.c, compiled unchanged against the stubs in tests/wait_track_stub): the lock-free slot table
 * and the token-free snapshot the core's wake watchdog reads.  Covers add/del/idempotence, the stamp (older one kept), pid 0, the bounded probe window and its `dropped`
 * counter, the rotating `start`/`next` cursor over more overdue tasks than one snapshot carries, and a concurrent add/del/snapshot stress that checks no entry is ever torn.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static void wt_test_hook(unsigned int n);
#define LKL_WAIT_TRACK_TEST_HOOK(n) wt_test_hook(n)
#include "../kernel/arch/lkl/kernel/wait_track.c"

static int checks, failures;
#define CHECK(c) do { __atomic_add_fetch(&checks, 1, __ATOMIC_RELAXED); if (!(c)) { __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED); printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static u64 fake_tsc = 1000;
u64 lkl_cpu_acct_tsc(void) { return __atomic_load_n(&fake_tsc, __ATOMIC_RELAXED); }

static struct task_struct mk(int pid, const char *comm, int cpu)
{
    struct task_struct t;

    memset(&t, 0, sizeof(t));
    t.pid = pid;
    t.tgid = pid / 10;
    t.cpu = cpu;
    snprintf(t.comm, sizeof(t.comm), "%s", comm);
    return t;
}

/* ABA: between the snapshot's payload reads (after tsc, before comm) the same pid is deleted and queued again with another stamp, comm and cpu.  Without the per-slot sequence the
 * snapshot would return the OLD stamp with the NEW comm (a mixed generation) because pid equality still holds; with it the slot is skipped and the next snapshot sees the new generation. */
static struct task_struct *hook_victim, *hook_new;
static int hook_fired;
static u32 hook_seq_before, hook_seq_after;
static void wt_test_hook(unsigned int n)
{
    if (!hook_victim || hook_fired)
        return;
    hook_fired = 1;
    hook_seq_before = lkl_wt[n].seq;
    lkl_wait_track_del(hook_victim);
    __atomic_store_n(&fake_tsc, 3500, __ATOMIC_RELAXED);
    lkl_wait_track_add(hook_new);
    hook_seq_after = lkl_wt[n].seq;
}

static void test_basic(void)
{
    struct lkl_wait_track_snap s;
    struct task_struct a = mk(1234, "kwin_wayland", 3), b = mk(77, "QThread", 1), idle = mk(0, "swapper/0", 0);

    __atomic_store_n(&fake_tsc, 1000, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.version == 1 && s.slots == 512 && s.tracked == 0 && s.over == 0 && s.count == 0);
    CHECK(lkl_wait_track_snapshot(NULL, 0, 0) == -EINVAL);

    lkl_wait_track_add(&idle);                          /* pid 0: never tracked */
    lkl_wait_track_add(&a);
    __atomic_store_n(&fake_tsc, 5000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&b);
    __atomic_store_n(&fake_tsc, 3000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&a);                             /* queued already (a leftover): the stamp restarts at 3000 */
    __atomic_store_n(&fake_tsc, 9000, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 2 && s.over == 2 && s.count == 2 && s.now_tsc == 9000 && s.max_age_tsc == 6000);
    {
        int ia = s.e[0].pid == 1234 ? 0 : 1, ib = 1 - ia;

        CHECK(s.e[ia].pid == 1234 && s.e[ia].tgid == 123 && s.e[ia].cpu == 3 && s.e[ia].age_tsc == 6000 && strcmp(s.e[ia].comm, "kwin_wayland") == 0);
        CHECK(s.e[ib].pid == 77 && s.e[ib].age_tsc == 4000 && strcmp(s.e[ib].comm, "QThread") == 0);
    }
    CHECK(lkl_wait_track_snapshot(&s, 5000, 0) == 0 && s.tracked == 2 && s.over == 1 && s.count == 1 && s.e[0].pid == 1234);   /* threshold */
    lkl_wait_track_del(&idle);
    lkl_wait_track_del(&a);
    lkl_wait_track_del(&a);                             /* deleting twice is harmless */
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 1 && s.e[0].pid == 77);
    lkl_wait_track_del(&b);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
}

/* The console false positive: a task is woken (enqueued: add), arrives on a CPU (switch: del), runs, and goes to sleep.  Every way it can stop being runnable must leave the table:
 * the ordinary sleep (dequeue_task: del), the direct block (del before __block_task), and a native endpoint that was parked (TASK_RUNNING, off the runqueue) when it was switched out
 * - the switch must not add it at all.  Also a leftover entry (a path that stopped waiting without a delete) is restarted, not aged, by the next add. */
static void test_sleep_after_wake(void)
{
    struct lkl_wait_track_snap s;
    struct task_struct sl = mk(259, "systemd-resolve", 2), other = mk(300, "kwin_wayland", 1), parked = mk(593, "accounts-daemon", 3), idle = mk(0, "swapper/1", 1);

    /* wake -> arrive -> sleep (dequeue): gone */
    __atomic_store_n(&fake_tsc, 1000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&sl);                                      /* enqueue_task */
    lkl_wait_track_switch(&other, true, &sl, false);              /* prepare_task_switch: other is preempted and waits, sl arrives */
    __atomic_store_n(&fake_tsc, 400000, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 1 && s.e[0].pid == 300);   /* only the preempted task waits; the sleeper is not in the table */
    lkl_wait_track_del(&sl);                                      /* sleeps: dequeue_task / direct block */
    lkl_wait_track_switch(&sl, false, &other, false);             /* sl blocked (not running): it never enters; other arrives */
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0 && s.over == 0);

    /* a parked endpoint (TASK_RUNNING, off the rq) switched out: not added; its later direct block deletes nothing and leaves nothing */
    CHECK(!lkl_wait_track_prev_waits(false, true, 0, true));    /* parked: TASK_RUNNING, on_rq 0, flagged */
    CHECK(!lkl_wait_track_prev_waits(false, true, 0, false));   /* TASK_RUNNING but dequeued (the leak): does not wait */
    CHECK(!lkl_wait_track_prev_waits(false, true, 1, true));    /* flagged parked while still queued: still not a CPU waiter */
    CHECK(!lkl_wait_track_prev_waits(true, true, 1, false));    /* idle */
    CHECK(!lkl_wait_track_prev_waits(false, false, 1, false));  /* sleeping */
    CHECK(lkl_wait_track_prev_waits(false, true, 1, false));    /* preempted and queued: waits */
    lkl_wait_track_switch(&parked, lkl_wait_track_prev_waits(false, true, 0, true), &sl, false);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
    lkl_wait_track_del(&parked);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);

    /* the idle task is never tracked, as prev or as next */
    lkl_wait_track_switch(&idle, false, &other, false);
    lkl_wait_track_switch(&other, true, &idle, true);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 1 && s.e[0].pid == 300);
    lkl_wait_track_del(&other);

    /* leftover entry: restarted by the next add, so a later wait never inherits the age of an old one */
    __atomic_store_n(&fake_tsc, 1000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&sl);
    __atomic_store_n(&fake_tsc, 900000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&sl);                                      /* the first wait ended without a delete */
    __atomic_store_n(&fake_tsc, 900100, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 1 && s.e[0].age_tsc == 100 && s.over == 1);
    CHECK(lkl_wait_track_snapshot(&s, 1000, 0) == 0 && s.tracked == 1 && s.over == 0);
    lkl_wait_track_del(&sl);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
}

static void test_aba(void)
{
    struct lkl_wait_track_snap s;
    struct task_struct old = mk(4242, "oldcomm", 1), young = mk(4242, "newcomm", 5);

    __atomic_store_n(&fake_tsc, 1000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&old);
    __atomic_store_n(&fake_tsc, 3000, __ATOMIC_RELAXED);
    hook_victim = &old;
    hook_new = &young;
    hook_fired = 0;
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0);
    hook_victim = NULL;
    CHECK(hook_fired == 1 && hook_seq_after == hook_seq_before + 2);       /* the slot really was rewritten: same pid, next generation */
    CHECK(s.count == 0 && s.tracked == 0);                                /* the torn candidate was dropped, not returned half old / half new */
    __atomic_store_n(&fake_tsc, 5000, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 1 && s.count == 1);
    CHECK(s.e[0].pid == 4242 && s.e[0].cpu == 5 && s.e[0].tgid == 424 && strcmp(s.e[0].comm, "newcomm") == 0 && s.e[0].age_tsc == 5000 - 3500);   /* one coherent generation: the new stamp, comm and cpu */
    lkl_wait_track_del(&young);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
}

/* pids whose hash lands in the same probe window as `base` */
static int same_window(int base, int *out, int n)
{
    int found = 0, pid;

    for (pid = 1; found < n && pid < 1000000; pid++)
        if (lkl_wt_hash((u32)pid) == lkl_wt_hash((u32)base))
            out[found++] = pid;
    return found;
}

static void test_window_and_drop(void)
{
    struct lkl_wait_track_snap s;
    struct task_struct t[12];
    int pids[12], i;

    CHECK(same_window(100, pids, 12) == 12);
    for (i = 0; i < 12; i++) {
        t[i] = mk(pids[i], "w", 0);
        lkl_wait_track_add(&t[i]);
    }
    __atomic_store_n(&fake_tsc, 20000, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0);
    CHECK(s.tracked == 8 && s.dropped == 4);              /* the window holds 8; the other 4 are counted, not silently lost */
    lkl_wait_track_del(&t[0]);
    lkl_wait_track_add(&t[11]);                         /* a freed slot is reused */
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 8);
    for (i = 0; i < 12; i++)
        lkl_wait_track_del(&t[i]);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
}

/* Refreshing one pid's leftover entry must not touch its probe-window neighbours, and a delete + other-pid add after it must land in a free slot, never on the refreshed one. */
static void test_refresh_collision(void)
{
    struct lkl_wait_track_snap s;
    struct task_struct t[3];
    int pids[3], i, seen_a = 0, seen_b = 0, seen_c = 0;

    CHECK(same_window(500, pids, 3) == 3);
    for (i = 0; i < 3; i++)
        t[i] = mk(pids[i], i == 0 ? "A" : i == 1 ? "B" : "C", i);
    __atomic_store_n(&fake_tsc, 1000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&t[0]);
    lkl_wait_track_add(&t[1]);
    __atomic_store_n(&fake_tsc, 7000, __ATOMIC_RELAXED);
    lkl_wait_track_add(&t[0]);                       /* refresh A (leftover) */
    lkl_wait_track_del(&t[1]);                       /* B leaves */
    lkl_wait_track_add(&t[2]);                       /* C reuses B's slot, not A's */
    __atomic_store_n(&fake_tsc, 9000, __ATOMIC_RELAXED);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 2 && s.count == 2);
    for (i = 0; i < (int)s.count; i++) {
        if (s.e[i].pid == (u32)pids[0]) { seen_a++; CHECK(strcmp(s.e[i].comm, "A") == 0 && s.e[i].age_tsc == 2000 && s.e[i].cpu == 0); }
        if (s.e[i].pid == (u32)pids[2]) { seen_c++; CHECK(strcmp(s.e[i].comm, "C") == 0 && s.e[i].age_tsc == 2000 && s.e[i].cpu == 2); }
        if (s.e[i].pid == (u32)pids[1])
            seen_b++;
    }
    CHECK(seen_a == 1 && seen_c == 1 && seen_b == 0);
    lkl_wait_track_del(&t[0]);
    lkl_wait_track_del(&t[2]);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
}

static void test_rotation(void)
{
    struct lkl_wait_track_snap s;
    struct task_struct t[40];
    unsigned char seen[41];
    u32 start = 0;
    int i, rounds = 0, got = 0;

    __atomic_store_n(&fake_tsc, 1000, __ATOMIC_RELAXED);
    memset(seen, 0, sizeof(seen));
    for (i = 0; i < 40; i++) {
        t[i] = mk(2000 + i * 37, "r", 0);
        lkl_wait_track_add(&t[i]);
    }
    __atomic_store_n(&fake_tsc, 5000, __ATOMIC_RELAXED);
    do {
        int k;

        CHECK(lkl_wait_track_snapshot(&s, 100, start) == 0 && s.tracked == 40 && s.over == 40 && s.dropped == 4);
        for (k = 0; k < (int)s.count; k++) {
            int idx = ((int)s.e[k].pid - 2000) / 37;

            CHECK(idx >= 0 && idx < 40 && ((int)s.e[k].pid - 2000) % 37 == 0);
            if (idx >= 0 && idx < 40) {
                CHECK(seen[idx] == 0);                  /* nothing twice */
                seen[idx] = 1;
                got++;
            }
        }
        start = s.next;
        rounds++;
    } while (start != 0 && rounds < 10);
    CHECK(got == 40 && rounds == 3);                    /* 16 + 16 + 8: every overdue task reached, none repeated, and the cursor returned to 0 */
    for (i = 0; i < 40; i++)
        lkl_wait_track_del(&t[i]);
}

/* concurrent add/del of private pid ranges while one thread snapshots: a published entry always carries its own pid's comm and tgid */
struct stress { int base; int n; int stop; };
static void *stress_thread(void *p)
{
    struct stress *c = p;
    struct task_struct t[8];
    int i, round;

    for (i = 0; i < 8; i++) {
        char name[16];

        snprintf(name, sizeof(name), "p%d", c->base + i);
        t[i] = mk(c->base + i, name, i);
    }
    for (round = 0; round < c->n; round++) {
        for (i = 0; i < 8; i++)
            lkl_wait_track_add(&t[i]);
        for (i = 0; i < 8; i++)
            lkl_wait_track_del(&t[i]);
    }
    __atomic_store_n(&c->stop, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void test_concurrent(void)
{
    pthread_t th[4];
    struct stress st[4];
    struct lkl_wait_track_snap s;
    int i, torn = 0, scans = 0, running = 1;

    __atomic_store_n(&fake_tsc, 100000, __ATOMIC_RELAXED);
    for (i = 0; i < 4; i++) {
        st[i].base = 100000 + i * 1000;
        st[i].n = 20000;
        st[i].stop = 0;
        pthread_create(&th[i], NULL, stress_thread, &st[i]);
    }
    while (running) {
        int k;

        __atomic_add_fetch(&fake_tsc, 10, __ATOMIC_RELAXED);
        lkl_wait_track_snapshot(&s, 0, (u32)scans);
        scans++;
        for (k = 0; k < (int)s.count; k++) {
            char want[16];

            snprintf(want, sizeof(want), "p%u", s.e[k].pid);
            if (strcmp(want, s.e[k].comm) != 0 || s.e[k].tgid != s.e[k].pid / 10 || s.e[k].cpu != s.e[k].pid % 1000 % 8)
                torn++;
        }
        running = 0;
        for (i = 0; i < 4; i++)
            if (!__atomic_load_n(&st[i].stop, __ATOMIC_ACQUIRE))
                running = 1;
    }
    for (i = 0; i < 4; i++)
        pthread_join(th[i], NULL);
    CHECK(torn == 0 && scans > 10);
    CHECK(lkl_wait_track_snapshot(&s, 0, 0) == 0 && s.tracked == 0);
}

int main(void)
{
    test_basic();
    test_sleep_after_wake();
    test_aba();
    test_window_and_drop();
    test_refresh_collision();
    test_rotation();
    test_concurrent();
    printf("wait_track_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
