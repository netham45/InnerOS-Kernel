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
 *    (0x6d0140) hands the child the creator's cpuset: the endpoint hooks (LKL_CPU_ROLE_FORK1 / THREAD, called by the proc layer after the scheduler was told) READ the child's set, count it
 *    (`inside` / `outside`) and give it a title's CPU-mode class (cpu_title_class).  No kernel call is made on a thread that is not running (the target thread's lock, the scheduler's
 *    reconsideration of an INACTIVE thread: unproven).
 *
 * Fail soft, never a retry: no set readable (nomask), fewer than LKL_TARGET_GAME_CORES_MIN CPUs left (toofew), a refused call (refused + the errno); the thread keeps its old set and runs on.
 * The mask is one constant (core/include/lkl_target.h: LKL_TARGET_GAME_CORES_USER_MASK, the kernel's reversed numbering derived from it).  Counters only (never printed from a fork / mm / thread
 * creation path); the periodic dump prints them.  No call touches another process: cpuset_setthread is called with the thread's OWN tid, from that thread.
 */
#define PS5_TD_CPUSET ps5_fw(PS5_FW_PS5_OFF_TD_CPUSET)
#define PS5_ALL_CPUS ps5_fw(PS5_FW_PS5_CONST_ALL_CPUS)
#define PS5_TD_BOUND ps5_fw(PS5_FW_PS5_OFF_TD_BOUND)
#define PS5_TD_SAVED_CPUSET ps5_fw(PS5_FW_PS5_OFF_TD_SAVED_CPUSET)
/* Sony's CPU-mode admission predicate is bound per firmware. */
#define PS5_TD_CPUMODE_CLASS ps5_fw(PS5_FW_PS5_OFF_TD_CPUMODE_CLASS)
#define PS5_TD_CPUMODE_FLAGS ps5_fw(PS5_FW_PS5_OFF_TD_CPUMODE_FLAGS)
#define PS5_TD_CPUMODE_OVR0 ps5_fw(PS5_FW_PS5_OFF_TD_CPUMODE_OVR0)
#define PS5_CPUMODE_FLAG_SPECIAL ps5_fw(PS5_FW_PS5_CONST_CPUMODE_FLAG_SPECIAL)
#define PS5_CPUMODE_CLASS_PASS ps5_fw(PS5_FW_PS5_CONST_CPUMODE_CLASS_PASS)
#define PS5_CPUMODE_CLASS_2 ps5_fw(PS5_FW_PS5_CONST_CPUMODE_CLASS_2)

enum { CC_IRQ, CC_TASK, CC_FORK1, CC_THREAD, CC_PIN, CC_N };
static const char *const cc_name[CC_N] = { "kthread-irq", "kthread-task", "fork1", "thread", "pin" };

static struct cpu_cls {
    unsigned long long seen, inside, applied, refused, toofew, gate, cls, nomask, outside, last_errno, last_req, last_cur, cur_or, cur_and;
    unsigned long long eligible_or, eligible_and, eligible_unknown;
} cpu_c[CC_N];

static int (*cpuset_set_fn)(int tid, void *mask);
static unsigned long long cpu_text_base;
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
    if (cls == 0) {
        if ((fl & PS5_CPUMODE_FLAG_SPECIAL) != 0 || sum > 0)
            return PS5_ALL_CPUS;
        const unsigned long long pair = ps5_fw_cpumode_pair_mask(cpu_text_base);
        return pair ? (PS5_ALL_CPUS & ~pair) : 0;
    }
    if (cls == PS5_CPUMODE_CLASS_2)
        return PS5_ALL_CPUS;
    return 0;                                    /* 0x40 and any other class: no model */
}

/* A new guest thread gets the CPU-mode class Sony's own exec hook gives every thread of a title (10.60 0x714f01, 13.60 0x6f9ef3): with class 0 the scheduler's admission predicate refuses it
 * internal CPUs 4 and 6 while a title has them, and the guest has 11 of its 13 CPUs.  The mode itself is Sony's and stays untouched: when Sony gives the pair back to the system, class 2 is the
 * one it takes the pair from (docs/PS5_SCHEDULER_RE.md section 2).
 * Only a thread whose set is exactly the Game CPUs: a native SIGKILL writes the Game mask into the cpuset object of a class 2 thread IN PLACE (0x7143a0 -> 0x847730), and that object is shared
 * with the creator.  Here the write changes nothing; on a wider set (the root set, PS5WL_CPUS=all) it would take the system CPUs from every thread that shares it.
 * The caller holds the thread's lock and has not queued it yet, so the scheduler has not judged it. */
static void
cpu_title_class(void *td)
{
    __atomic_store_n((unsigned *)(void *)((unsigned char *)td + PS5_TD_CPUMODE_CLASS), (unsigned)PS5_CPUMODE_CLASS_2, __ATOMIC_RELAXED);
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
    if (role != LKL_CPU_ROLE_KTHREAD && cur == (unsigned long long)LKL_TARGET_GAME_CORES_MASK)
        cpu_title_class(td);
    elig = cpu_gate_eligible(td);
    if (elig) {
        const unsigned long long effective = cur & elig & LKL_TARGET_GAME_CORES_MASK;

        (void)__atomic_fetch_or(&k->eligible_or, effective, __ATOMIC_RELAXED);
        (void)__atomic_fetch_and(&k->eligible_and, effective, __ATOMIC_RELAXED);
    } else {
        CPU_ADD(k->eligible_unknown);
    }
    if (role != LKL_CPU_ROLE_KTHREAD) {          /* an endpoint: the set it inherited from its creator is only counted */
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

/* LKL_CTL_CPUSET (lkl_core_abi.h): the calling thread asks for a narrower set by a control call, because the console refuses a payload's own pthread_setaffinity_np / cpuset_setaffinity (EPERM;
 * pf244: the Venus ring thread changed CPU 1800 times a second, half across the CCXs).  The same kernel call cpu_hook makes on a kthread, on the caller's own td and tid, with
 * request = wanted & the thread's current set & the Game CPUs & what the CPU-mode gate lets it run on, so it never names a bit outside what the thread has (no EAGAIN from the parent set), a
 * System-only CPU or a gated one, and it keeps the old set below the floor.  `want_user` and the results are USER numbering; LKL errno values (BSD numbers).  `set` 0 = only report, 1 = narrow (the floor is LKL_TARGET_GAME_CORES_MIN CPUs), 2 = narrow with a floor of one CPU (a short-lived probe thread). */
int
lkl_target_ps5_cpu_set_self(void *td, int set, unsigned long long want_user, unsigned long long *after_user, unsigned long long *allowed_user, unsigned *kerrno)
{
    struct cpu_cls *k = &cpu_c[CC_PIN];
    unsigned long long cur, elig, allowed, req, mask[32];
    unsigned i;
    int rc;

    *after_user = *allowed_user = 0;
    *kerrno = 0;
    if (!__atomic_load_n(&cpu_game, __ATOMIC_ACQUIRE))
        return LKL_EPERM;                        /* PS5WL_CPUS=all: no native affinity action at all */
    if (cpuset_set_fn == NULL)
        return LKL_ENXIO;
    CPU_ADD(k->seen);
    cur = cpu_td_mask(td);
    if (cur == 0) {
        CPU_ADD(k->nomask);
        return LKL_ENXIO;
    }
    CPU_ST(k->last_cur, cur);
    (void)__atomic_fetch_or(&k->cur_or, cur, __ATOMIC_RELAXED);
    (void)__atomic_fetch_and(&k->cur_and, cur, __ATOMIC_RELAXED);
    *after_user = LKL_CPU_REV16(cur) & 0xffffull;
    elig = cpu_gate_eligible(td);
    if (elig == 0) {
        CPU_ADD(k->cls);                         /* a CPU-mode class the gate model does not cover: never narrow it blind */
        return LKL_EPERM;
    }
    allowed = cur & elig & (unsigned long long)LKL_TARGET_GAME_CORES_MASK;
    *allowed_user = LKL_CPU_REV16(allowed) & 0xffffull;
    if (!set)
        return 0;
    req = LKL_CPU_REV16(want_user & 0xffffull) & allowed;
    CPU_ST(k->last_req, req);
    if (cpu_mask_popcount16(req) < (set == 2 ? 1u : LKL_TARGET_GAME_CORES_MIN)) {
        CPU_ADD(k->toofew);                      /* fewer runnable CPUs than the floor (or none): the old set stays */
        return LKL_EINVAL;
    }
    if (req == cur) {
        CPU_ADD(k->inside);                      /* already exactly that set: nothing to ask */
        return 0;
    }
    for (i = 0; i < 32; i++)
        mask[i] = 0;
    mask[0] = req;
    rc = cpuset_set_fn(*(const int *)(const void *)((const unsigned char *)td + PS5_TD_TID), mask);
    if (rc != 0) {
        CPU_ADD(k->refused);
        CPU_ST(k->last_errno, (unsigned long long)(unsigned)rc);
        *kerrno = (unsigned)rc;
        return LKL_EAGAIN;
    }
    CPU_ADD(k->applied);
    *after_user = LKL_CPU_REV16(cpu_td_mask(td)) & 0xffffull;
    return 0;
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
    cpu_text_base = text_base;

    for (i = 0; i < CC_N; i++) {
        cpu_c[i].cur_and = ~0ull;
        cpu_c[i].eligible_and = ~0ull;
    }
    /* Store the resolved entry without reading kernel text. */
    cpuset_set_fn = (int (*)(int, void *))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_CPUSET_SETTHREAD));
#ifdef PS5_PRI_HOST
    if (ps5_cpu_set_override != NULL)
        cpuset_set_fn = ps5_cpu_set_override;
#endif
    lkl_printf("ps5: cpu-game bind text=%llx setthread=%llx game_mask=%llx user_mask=%llx min=%u (no text read)\n", LU(text_base),
               LU(text_base + ps5_fw(PS5_FW_PS5_FUNC_CPUSET_SETTHREAD)), LU(LKL_TARGET_GAME_CORES_MASK), LU(LKL_TARGET_GAME_CORES_USER_MASK), (unsigned)LKL_TARGET_GAME_CORES_MIN);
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

