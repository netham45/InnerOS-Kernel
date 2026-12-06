/*
 * ps5_ad_thread1.c - see ps5_ad_thread1.h and docs/ps5_ad/thread1.md (the proof of every constant and every refusal).
 * Position independent, no libc, no kernel call except through `struct ps5_thread1_raw`.
 */
#include "ps5_ad_thread1.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#ifdef PS5_HOST_TEST
extern void *ps5_host_curthread;        /* the thread `%gs:0` stands for in the host harness */
#endif

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;

static struct ps5_thread1_raw raw;
static struct ps5_thread1_stats stats;

void ps5_ad_thread1_set_raw(const struct ps5_thread1_raw *r)
{
    raw = *r;
}

void ps5_ad_thread1_bind(const struct ps5_bases *b)
{
    struct ps5_thread1_raw r;

    r.thread_alloc = (void *(*)(int))ps5_fw_text(PS5_FW_KIMPORTS_THREAD_ALLOC, b);
    r.thread_alloc_charged = (void *(*)(int))ps5_fw_text(PS5_FW_KIMPORTS_KERN_THR_ALLOC, b);
    r.thread_free = (void (*)(void *))ps5_fw_text(PS5_FW_KIMPORTS_THREAD_FREE, b);
    r.thread_link = (void (*)(void *, void *))ps5_fw_text(PS5_FW_KIMPORTS_THREAD_LINK, b);
    r.thread_cow_get = (void (*)(void *, void *))ps5_fw_text(PS5_FW_KIMPORTS_THREAD_COW_GET, b);
    r.thread_lock_flags = (void (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_KIMPORTS_THREAD_LOCK_FLAGS_, b);
    r.max_threads_per_proc = (const volatile int *)ps5_fw_text(PS5_FW_PS5_DATA_TH1_MAX_THREADS, b);
    ps5_ad_thread1_set_raw(&r);
}

const struct ps5_thread1_raw *ps5_ad_thread1_raw_get(void)
{
    return &raw;
}

void ps5_ad_thread1_stats(struct ps5_thread1_stats *out)
{
    PS5_STATS_READ(out, stats);
}

/* The slot of every adapter is stored with the exact kimports field type in view: a signature drift is a compile error here, not a kernel panic. */
#define PS5_TH1_STORE(imp, f) do { \
        _Static_assert(__builtin_types_compatible_p(__typeof__(&ps5_ki_##f), __typeof__((imp)->f)), "ps5_ki_" #f " does not have the kimports signature"); \
        *(ps5_u64a *)&(imp)->f = (ps5_u64)ps5_ki_##f; \
    } while (0)

void ps5_ad_thread1_install(struct lkl_kimports *imp)
{
    PS5_TH1_STORE(imp, thread_alloc);
    PS5_TH1_STORE(imp, thread_free);
    PS5_TH1_STORE(imp, thread_link);
    PS5_TH1_STORE(imp, kern_thr_alloc);
    PS5_TH1_STORE(imp, thread_lock_flags_);
    PS5_TH1_STORE(imp, thread_cow_get);
}

static void *curthread(void)
{
#ifdef PS5_HOST_TEST
    return ps5_host_curthread;
#else
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));         /* 0xb88c2a: mov r15, gs:[0] */
    return td;
#endif
}

static void *td_proc(void *td)
{
    return *(void *volatile *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
}

/* Sony's charge (0x5ca5cd-0x5ca61c) and credit (0x5caa58-0x5caa8d) routines special-case a process whose info object (proc+0x578) has type 0x2000100:
 * a global thread cap of 15 and a `ud2` panic stub (0x5caab8-0x5caaf0, 0x5ca77b) when the object's id is not the expected one.  Nothing proves that an
 * endpoint process can never be of that type, so such a process is never charged or credited from here. */
static int special_charge_proc(void *p)
{
    void *info = *(void *volatile *)((char *)p + ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_INFO));

    return info != 0 && *(volatile ps5_u32 *)((char *)info + ps5_fw(PS5_FW_PS5_OFF_PROC_INFO_TYPE)) ==
           ps5_fw(PS5_FW_PS5_CONST_TH1_INFO_TYPE_SPECIAL);
}

/* thread_alloc(pages): Sony's one-argument allocator, called unchanged.  `pages` is in 16 KiB units: <= 1 selects the default kstack_pages and
 * a larger value is clamped to 32 by vm_thread_new itself (0x560836-0x56084b); the core's 16 KiB-unit constants (Q12) pass through.  The thread
 * is UNcharged and carries stale td_pflags: the kthread_add convention (the caller sets TDP_KTHREAD, sets td_proc, links) applies. */
void *ps5_ki_thread_alloc(int pages)
{
    return raw.thread_alloc(pages);
}

/* thread_free(td): Sony's free dereferences td_proc (td+8) unconditionally (0xb88b5a, 0xb88b71) and uncharges that process's uid unless
 * TDP_KTHREAD is set.  A thread that has no owner yet cannot be freed: refuse (the thread is leaked, which is safe; the raw entry would fault). */
void ps5_ki_thread_free(void *td)
{
    void *p;

    if (td == 0 || (p = td_proc(td)) == 0) {
        PS5_STAT_INC(stats.free_refused);
        lkl_printf("ps5: thread_free refused td=%p (no td_proc)\n", td);
        return;
    }
    if (!(*(volatile ps5_u32 *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PFLAGS)) &
          ps5_fw(PS5_FW_PS5_CONST_TH1_TDP_KTHREAD)) && special_charge_proc(p)) {
        PS5_STAT_INC(stats.free_refused);
        lkl_printf("ps5: thread_free refused td=%p: its process is of the special charge type\n", td);
        return;
    }
    raw.thread_free(td);
}

/* thread_link(td, p): identical call shape (RDI = td, RSI = p, proc lock held: Sony's callers 0x477c0a-0x477c2e and 0x92b389-0x92b4ab hold p+0x148). */
void ps5_ki_thread_link(void *td, void *p)
{
    raw.thread_link(td, p);
}

/* kern_thr_alloc(p, pages, &newtd): the allocation half of Sony's thread_create (0x477afe-0x477b2e), which has no stand-alone entry. */
int ps5_ki_kern_thr_alloc(void *p, int pages, void **newtd)
{
    void *cur, *curp, *td;

    if (newtd == 0) {
        PS5_STAT_INC(stats.kern_refused);
        lkl_printf("ps5: kern_thr_alloc refused: no result pointer\n");
        return LKL_EINVAL;
    }
    *newtd = 0;
    if (p == 0) {
        PS5_STAT_INC(stats.kern_refused);
        lkl_printf("ps5: kern_thr_alloc refused: no process\n");
        return LKL_EINVAL;
    }
    /* Sony's charged allocator bills the CURRENT process's uid (proc+0x5c4 of gs:0->td_proc, 0xb88c2a-0xb88c44) while thread_free later credits the
     * uid of td_proc (0xb88b71).  The two balance only when both processes carry the same uid word; a creator that is not that thread is refused. */
    cur = curthread();
    curp = cur != 0 ? td_proc(cur) : 0;
    if (curp == 0 || *(volatile ps5_u32 *)((char *)curp + ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_UIDCHARGE)) !=
                     *(volatile ps5_u32 *)((char *)p + ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_UIDCHARGE))) {
        PS5_STAT_INC(stats.kern_refused);
        lkl_printf("ps5: kern_thr_alloc refused: creator and target process are charged to different uids\n");
        return LKL_EINVAL;
    }
    if (special_charge_proc(curp) || special_charge_proc(p)) {
        PS5_STAT_INC(stats.kern_refused);
        lkl_printf("ps5: kern_thr_alloc refused: a process of the special charge type\n");
        return LKL_EINVAL;
    }
    if (*(volatile int *)((char *)p + ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_NUMTHREADS)) >= *raw.max_threads_per_proc) {
        PS5_STAT_INC(stats.kern_proclim);
        return ps5_fw(PS5_FW_PS5_CONST_TH1_EPROCLIM);
    }
    td = raw.thread_alloc_charged(pages);
    if (td == (void *)-1) {                                 /* 0x477b18-0x477b1c, 0x477bff: EPERM */
        PS5_STAT_INC(stats.kern_charge_refused);
        return LKL_EPERM;
    }
    if (td == 0) {                                          /* 0x477b2b-0x477b2e: ENOMEM */
        PS5_STAT_INC(stats.kern_nomem);
        return LKL_ENOMEM;
    }
    /* A charged thread must be uncharged by thread_free: TDP_KTHREAD (stale in the recycled zone item, never cleared by thread_ctor) would skip that.
     * Sony's thread_create zeroes td_startzero..td_endzero (which holds td_pflags) right after this allocation (0x477b3f-0x477b50); the one bit that
     * matters for the charge is cleared here so the guarantee does not depend on the caller doing the same zeroing before any failure path. */
    *(volatile ps5_u32 *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PFLAGS)) &=
        ~ps5_fw(PS5_FW_PS5_CONST_TH1_TDP_KTHREAD);
    *newtd = td;
    PS5_STAT_INC(stats.kern_alloc_ok);
    return 0;
}

/* thread_lock_flags_(td, opts, file, line): identical shape; Sony reads only RDI (0x4efaf0-0x4efe51), so opts/file/line are forwarded and never interpreted. */
void ps5_ki_thread_lock_flags_(void *td, int opts, const char *file, int line)
{
    raw.thread_lock_flags(td, opts, file, line);
}

/* thread_cow_get(newtd, td): identical shape and effect (0xb88d50-0xb88d94: crhold(td_ucred), lim_hold(td_limit), td_cowgen). */
void ps5_ki_thread_cow_get(void *newtd, void *td)
{
    raw.thread_cow_get(newtd, td);
}
