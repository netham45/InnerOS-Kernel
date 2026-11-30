/*
 * PS5 Game core placement, included by ps5_pri.c. The BOOT caller sets the
 * policy before starting Linux; PREPARE's anchor starts unrestricted.
 *
 * What is restricted, and how (docs/PS5_AFFINITY_TEST.md; docs/PS5_AFFINITY_ARGUMENT.md: starvation / killability):
 *  - every LKL kthread (the kproc `lkl`: the anchor "lkl-irq" and every "lkl-task" = the guest kernel's tasks, the devices' workers, the bell / net / gpu / bridge threads) asks for its own set
 *    first thing it runs (lkl_host_cpu_hook LKL_CPU_ROLE_KTHREAD, called by host_thread.c on the thread itself): the Sony kernel's cpuset_setthread (raw 0x847710, a six-instruction wrapper of
 *    0x847590, docs/ps5_p3/cpu_affinity.md: edi = td_tid, rsi = KERNEL pointer to the mask, whose first u64 is the only word read; refuses bits outside the thread's parent cpuset with EAGAIN)
 *    with  request = current & game.  The current set is read from the thread's own td (td+0x60 -> mask; the saved set at td+0x608 while sched_bind has it bound, docs/PS5_SCHEDULER_RE.md
 *    section 5): a thread only ever asks for a SUBSET of what it already has, so the request can never name a bit outside the parent.
 *  - every native endpoint process / thread is created from a restricted creator (fork1 from the lkl-spawn kthread, a clone thread from the creating thread) and the kernel's sched_fork_thread
 *    (0x6d0140) hands the child the creator's cpuset: the endpoint hooks (LKL_CPU_ROLE_FORK1 / THREAD, called by the proc layer after the scheduler was told) only READ the child's set and
 *    count it (`inside` / `outside`).  No kernel call is made on a thread that is not running (the target thread's lock, the scheduler's reconsideration of an INACTIVE thread: unproven).
 *
 * Fail soft, never a retry: no set readable (nomask), fewer than LKL_TARGET_GAME_CORES_MIN CPUs left (toofew), a refused call (refused + the errno); the thread keeps its old set and runs on.
 * The mask is one constant (core/include/lkl_target.h: LKL_TARGET_GAME_CORES_USER_MASK, the kernel's reversed numbering derived from it).  Counters only (never printed from a fork / mm / thread
 * creation path); the periodic dump prints them.  No call touches another process: cpuset_setthread is called with the thread's OWN tid, from that thread.
 */
#define PS5_TD_CPUSET 0x60u                    /* struct thread.td_cpuset; first u64 of the object is its mask */
#define PS5_ALL_CPUS 0xffffull


#define PS5_CPUSET_SETTHREAD_RAW 0x847710ull   /* int cpuset_setthread(int tid, cpuset *mask): `mov edx,-1; jmp 0x847590`; the kernel-resident entry the kproc constructors call */
#define PS5_TD_BOUND 0x600u                    /* u16: bit 0 = sched_bind put an inline singleton at td+0x610 and saved the normal set pointer at td+0x608 */
#define PS5_TD_SAVED_CPUSET 0x608u
/* Sony's CPU-mode admission predicate (kernel_1060.bin 0x712ee0, docs/PS5_SCHEDULER_RE.md section 5; docs/PS5_CPU_RESEARCH.md section 6, the captured normal mode): a real extra eligibility filter beyond the
 * cpuset.  td+0x384 class bits, td+0xee bit 0x20 special flag, three s16 overrides at td+0x10a/0x10c/0x10e.  Special flag clear and override sum <= 0: class 0 may run on every internal CPU EXCEPT 4 and 6
 * (the pair table row {4,6}; user CPUs 11 and 9), class 2 on every CPU, any class with bits 0x30 passes, class 0x40 on none (a positive sum: CPU 0 only).  A mask that names only CPUs the gate refuses would
 * leave the thread with no CPU to run on, so the request is judged against this model (the cpuset accepting it proves nothing: ps5/KNOWN_FACTS.md 30). */
#define PS5_TD_CPUMODE_CLASS 0x384u
#define PS5_TD_CPUMODE_FLAGS 0xeeu
#define PS5_TD_CPUMODE_OVR0 0x10au
#define PS5_CPUMODE_FLAG_SPECIAL 0x20u
#define PS5_CPUMODE_CLASS_PASS 0x30u
#define PS5_CPUMODE_CLASS_2 2u
#define PS5_CPUMODE_PAIR_EXCLUDED 0x0050ull    /* internal CPUs 4 and 6: refused to a class 0 thread in the captured mode */

enum { CC_IRQ, CC_TASK, CC_FORK1, CC_THREAD, CC_N };
static const char *const cc_name[CC_N] = { "kthread-irq", "kthread-task", "fork1", "thread" };

static struct cpu_cls {
    unsigned long long seen, inside, applied, refused, toofew, gate, cls, nomask, outside, last_errno, last_req, last_cur, cur_or, cur_and;
    unsigned long long eligible_or, eligible_and, eligible_unknown;
} cpu_c[CC_N];

static int (*cpuset_set_fn)(int tid, void *mask);
static unsigned cpu_game;
#ifdef PS5_PRI_HOST
int (*ps5_cpu_set_override)(int tid, void *mask);
#endif

#define CPU_ADD(x) ((void)__atomic_add_fetch(&(x), 1, __ATOMIC_RELAXED))
#define CPU_ST(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)

/* Sony exposes 16 CPUs. GCC lowers __builtin_popcountll to __popcountdi2
 * without -mpopcnt, but the freestanding core has no libgcc at link time. */
static unsigned
cpu_mask_popcount16(unsigned long long mask)
{
    unsigned x = (unsigned)mask & (unsigned)PS5_ALL_CPUS;

    x -= (x >> 1) & 0x5555u;
    x = (x & 0x3333u) + ((x >> 2) & 0x3333u);
    x = (x + (x >> 4)) & 0x0f0fu;
    return (x & 0xffu) + (x >> 8);
}

/* The thread's current allowed set, 0 when unreadable (plain loads of struct thread memory, UMA_ZONE_NOFREE as the priority snapshot; the thread is the caller itself, or a child nothing else can
 * reach yet, so the set pointer cannot be swapped under us). */
static unsigned long long
cpu_td_mask(void *td)
{
    const unsigned char *t = td;
    const unsigned short bound = __atomic_load_n((const unsigned short *)(const void *)(t + PS5_TD_BOUND), __ATOMIC_RELAXED);
    const unsigned long long *set = (const unsigned long long *)__atomic_load_n((void *const *)(const void *)(t + ((bound & 1u) ? PS5_TD_SAVED_CPUSET : PS5_TD_CPUSET)), __ATOMIC_RELAXED);

    return set == NULL ? 0ull : __atomic_load_n(set, __ATOMIC_RELAXED);
}

/* The CPUs the CPU-mode gate admits this thread on (the captured normal mode, see above); 0 = a class this model does not cover (never narrow such a thread). */
static unsigned long long
cpu_gate_eligible(void *td)
{
    const unsigned char *t = td;
    const unsigned cls = __atomic_load_n((const unsigned *)(const void *)(t + PS5_TD_CPUMODE_CLASS), __ATOMIC_RELAXED);
    const unsigned char fl = __atomic_load_n(t + PS5_TD_CPUMODE_FLAGS, __ATOMIC_RELAXED);
    const short *o = (const short *)(const void *)(t + PS5_TD_CPUMODE_OVR0);
    const int sum = (int)__atomic_load_n(&o[0], __ATOMIC_RELAXED) + (int)__atomic_load_n(&o[1], __ATOMIC_RELAXED) + (int)__atomic_load_n(&o[2], __ATOMIC_RELAXED);

    if (cls & PS5_CPUMODE_CLASS_PASS)
        return PS5_ALL_CPUS;
    if (cls == 0)
        return ((fl & PS5_CPUMODE_FLAG_SPECIAL) != 0 || sum > 0) ? PS5_ALL_CPUS : (PS5_ALL_CPUS & ~PS5_CPUMODE_PAIR_EXCLUDED);
    if (cls == PS5_CPUMODE_CLASS_2)
        return PS5_ALL_CPUS;
    return 0;                                    /* 0x40 and any other class: no model */
}

static int
cpu_hook(int role, void *td, const char *name)
{
    const unsigned c = role == LKL_CPU_ROLE_KTHREAD ? ((name != NULL && name[0] == 'l' && name[1] == 'k' && name[2] == 'l' && name[3] == '-' && name[4] == 'i' && name[5] == 'r' && name[6] == 'q' &&
                                                         name[7] == 0) ? CC_IRQ : CC_TASK)
                                                     : role == LKL_CPU_ROLE_FORK1 ? CC_FORK1 : CC_THREAD;
    struct cpu_cls *k = &cpu_c[c];
    unsigned long long cur, req, elig, mask[32];
    unsigned i;
    int rc;

    if (!__atomic_load_n(&cpu_game, __ATOMIC_ACQUIRE))
        return 0;
    CPU_ADD(k->seen);
    cur = cpu_td_mask(td);
    if (cur == 0) {
        CPU_ADD(k->nomask);
        return -1;
    }
    CPU_ST(k->last_cur, cur);
    (void)__atomic_fetch_or(&k->cur_or, cur, __ATOMIC_RELAXED);
    (void)__atomic_fetch_and(&k->cur_and, cur, __ATOMIC_RELAXED);
    elig = cpu_gate_eligible(td);
    if (elig) {
        const unsigned long long effective = cur & elig & LKL_TARGET_GAME_CORES_MASK;

        (void)__atomic_fetch_or(&k->eligible_or, effective, __ATOMIC_RELAXED);
        (void)__atomic_fetch_and(&k->eligible_and, effective, __ATOMIC_RELAXED);
    } else {
        CPU_ADD(k->eligible_unknown);
    }
    if (role != LKL_CPU_ROLE_KTHREAD) {          /* an endpoint: the set it inherited from its creator, read only */
        if ((cur & ~(unsigned long long)LKL_TARGET_GAME_CORES_MASK) == 0)
            CPU_ADD(k->inside);
        else
            CPU_ADD(k->outside);
        return 0;
    }
    req = cur & (unsigned long long)LKL_TARGET_GAME_CORES_MASK;
    CPU_ST(k->last_req, req);
    if (req == cur) {                            /* already inside the Game cores: nothing to ask */
        CPU_ADD(k->inside);
        return 0;
    }
    if (elig == 0) {
        CPU_ADD(k->cls);                         /* a CPU-mode class the gate model does not cover: never narrow it blind */
        return -1;
    }
    if (cpu_mask_popcount16(req & elig) < LKL_TARGET_GAME_CORES_MIN) {
        if (cpu_mask_popcount16(req) >= LKL_TARGET_GAME_CORES_MIN)
            CPU_ADD(k->gate);                    /* the cpuset would take it, the scheduler's CPU-mode gate would leave it no CPU to run on */
        CPU_ADD(k->toofew);                      /* narrowing would leave fewer runnable CPUs than the floor (or none): keep the old set */
        return -1;
    }
    for (i = 0; i < 32; i++)
        mask[i] = 0;
    mask[0] = req;                               /* a kernel buffer of the size the 11.4 / 14.4 cpuset_t has; the Sony path reads the first word only */
    rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);
    if (rc == 0) {
        CPU_ADD(k->applied);
    } else {
        CPU_ADD(k->refused);
        CPU_ST(k->last_errno, (unsigned long long)(unsigned)rc);
    }
    return rc;
}

void
lkl_target_ps5_cpu_policy(int game)
{
    __atomic_store_n(&cpu_game, game != 0, __ATOMIC_RELEASE);
}

static void
cpu_bind_text(unsigned long long text_base)
{
    unsigned i;

    for (i = 0; i < CC_N; i++) {
        cpu_c[i].cur_and = ~0ull;
        cpu_c[i].eligible_and = ~0ull;
    }
    /* Bound like every other raw entry: the address is only stored in a function pointer and called, the kernel text is never read (ps5_text_noread_guard.py). */
    cpuset_set_fn = (int (*)(int, void *))(unsigned long)(text_base + PS5_CPUSET_SETTHREAD_RAW);
#ifdef PS5_PRI_HOST
    if (ps5_cpu_set_override != NULL)
        cpuset_set_fn = ps5_cpu_set_override;
#endif
    lkl_printf("ps5: cpu-game bind text=%llx setthread=%llx game_mask=%llx user_mask=%llx min=%u (no text read)\n", LU(text_base), LU(text_base + PS5_CPUSET_SETTHREAD_RAW),
               LU(LKL_TARGET_GAME_CORES_MASK), LU(LKL_TARGET_GAME_CORES_USER_MASK), (unsigned)LKL_TARGET_GAME_CORES_MIN);
    lkl_target_ps5_cpu_policy(0);
    lkl_host_cpu_hook = cpu_hook;
}

static void
cpu_dump(void)
{
    unsigned i;

    lkl_printf("ps5: stats: cpu-game state=%s mask=%llx user=%llx min=%u\n",
               __atomic_load_n(&cpu_game, __ATOMIC_ACQUIRE) ? "game" : "all",
               LU(LKL_TARGET_GAME_CORES_MASK), LU(LKL_TARGET_GAME_CORES_USER_MASK), (unsigned)LKL_TARGET_GAME_CORES_MIN);
    for (i = 0; i < CC_N; i++) {
        const struct cpu_cls *k = &cpu_c[i];
        const unsigned long long seen = __atomic_load_n(&k->seen, __ATOMIC_RELAXED);

        if (seen == 0)
            continue;
        lkl_printf("ps5: stats: cpu-game %s seen=%llu inside=%llu applied=%llu refused=%llu toofew=%llu gate=%llu class=%llu nomask=%llu outside=%llu errno=%llu req=%llx cur=%llx or=%llx and=%llx\n", cc_name[i],
                   LU(seen), LU(__atomic_load_n(&k->inside, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->applied, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->refused, __ATOMIC_RELAXED)),
                   LU(__atomic_load_n(&k->toofew, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->gate, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->cls, __ATOMIC_RELAXED)),
                   LU(__atomic_load_n(&k->nomask, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->outside, __ATOMIC_RELAXED)),
                   LU(__atomic_load_n(&k->last_errno, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->last_req, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->last_cur, __ATOMIC_RELAXED)),
                   LU(__atomic_load_n(&k->cur_or, __ATOMIC_RELAXED)), LU(__atomic_load_n(&k->cur_and, __ATOMIC_RELAXED)));
        lkl_printf("ps5: stats: cpu-game eligible %s or=%llx and=%llx unknown=%llu (game cpuset & CPU-mode gate model)\n",
                   cc_name[i], LU(__atomic_load_n(&k->eligible_or, __ATOMIC_RELAXED)),
                   LU(__atomic_load_n(&k->eligible_and, __ATOMIC_RELAXED)),
                   LU(__atomic_load_n(&k->eligible_unknown, __ATOMIC_RELAXED)));
    }
}

