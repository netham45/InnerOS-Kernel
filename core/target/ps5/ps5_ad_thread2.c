/*
 * ps5_ad_thread2.c - see ps5_ad_thread2.h and docs/ps5_ad/thread2.md.  Position independent, no libc, no recursion, no kernel call except through `raw`.
 */
#include "ps5_ad_thread2.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#ifdef PS5_HOST_TEST
/* the host harnesses define the stand-in for %gs:0 themselves; weak for a link that also contains ps5_adapt.c */
__attribute__((weak)) void *ps5_host_curthread;
#endif

static struct ps5_ad_thread2_raw raw;
static struct ps5_ad_thread2_stats stats;

#define STAT(f) __atomic_add_fetch(&stats.f, 1, __ATOMIC_RELAXED)

void ps5_ad_thread2_bind(const struct ps5_bases *b)
{
    raw.cpu_copy_thread = (void (*)(void *, void *))ps5_fw_text(PS5_FW_KIMPORTS_CPU_COPY_THREAD, b);
    raw.thread_single = (int (*)(void *, int))ps5_fw_text(PS5_FW_KIMPORTS_THREAD_SINGLE, b);
    raw.proc_set_cred = (void *(*)(void *, void *))ps5_fw_text(PS5_FW_KIMPORTS_ENDPOINT_CRED_SET, b);
    raw.crhold = (void *(*)(void *))ps5_fw_text(PS5_FW_KIMPORTS_CRHOLD, b);
    raw.crfree = (void (*)(void *))ps5_fw_text(PS5_FW_KIMPORTS_CRFREE, b);
    raw.mtx_lock = (void (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, b);
    raw.mtx_unlock = (void (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, b);
    raw.ext_state_size = (const volatile ps5_u32 *)ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_SAVE_CAP, b);
}

void ps5_ad_thread2_bind_raw(const struct ps5_ad_thread2_raw *r)
{
    raw = *r;
}

void ps5_ad_thread2_get_raw(struct ps5_ad_thread2_raw *out)
{
    *out = raw;
}

void ps5_ad_thread2_stats(struct ps5_ad_thread2_stats *out)
{
    out->copy_calls = __atomic_load_n(&stats.copy_calls, __ATOMIC_RELAXED);
    out->copy_refused = __atomic_load_n(&stats.copy_refused, __ATOMIC_RELAXED);
    out->single_calls = __atomic_load_n(&stats.single_calls, __ATOMIC_RELAXED);
    out->single_refused = __atomic_load_n(&stats.single_refused, __ATOMIC_RELAXED);
    out->cred_calls = __atomic_load_n(&stats.cred_calls, __ATOMIC_RELAXED);
    out->cred_refused = __atomic_load_n(&stats.cred_refused, __ATOMIC_RELAXED);
}

static void *curthread(void)
{
#ifdef PS5_HOST_TEST
    return ps5_host_curthread;
#else
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
#endif
}

static ps5_u64 rd64(const void *base, ps5_u32 off)
{
    return *(const volatile ps5_u64 *)((const char *)base + off);
}

static int kptr_ok(const void *p)
{
    return PS5_KPTR_OK((ps5_u64)p);
}

/*
 * The layout cpu_thread_alloc (0xa50ae0-0xa50b23) gives a thread, recomputed exactly as the instructions do (32-bit shift of the page count, sign-extended;
 * 32-bit round-up of the ext-state size to 64): A = kstack + (pages << 14) - round64(size); pcb = A - 0x1c0; frame = A - 0x2d0.  cpu_copy_thread reads the
 * source FPU area at A(td0) and writes the destination one at pcb(td) + 0x1c0 (0xa50cb1-0xa50cd4), so both must be a thread that has it.
 */
static int td_layout_ok(const void *td, ps5_u32 ext)
{
    ps5_u64 ks = rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_KSTACK));
    ps5_u64 pcb = rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB));
    ps5_u64 frame = rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_FRAME)), a;
    ps5_u32 pages = *(const volatile ps5_u32 *)((const char *)td + ps5_fw(PS5_FW_PS5_SIZE_T2_TD_KSTACK_PAGES));
    ps5_u32 align = ps5_fw(PS5_FW_PS5_CONST_T2_FPU_ALIGN);
    ps5_u32 sz = (ext + align - 1) & ~(align - 1);

    if (!kptr_ok((const void *)ks) || pages == 0)
        return 0;
    a = ks + (ps5_u64)(long long)(int)(pages << ps5_fw(PS5_FW_PS5_SIZE_T2_PAGE_SHIFT)) - sz;
    return pcb == a - ps5_fw(PS5_FW_PS5_SIZE_T2_PCB_SIZE) &&
           frame == a - ps5_fw(PS5_FW_PS5_SIZE_T2_PCB_SIZE) - ps5_fw(PS5_FW_PS5_OFF_THREAD_FRAME_BELOW_PCB);
}

void ps5_ki_cpu_copy_thread(lki_ptr td, lki_ptr td0)
{
    const char *why;
    ps5_u32 ext;

    if (!kptr_ok(td) || !kptr_ok(td0))
        why = "td or td0 is not a kernel pointer";
    else if (td == td0)
        why = "td == td0 (the entry copies the pcb, FPU area and frame of td0 over td)";
    else {
        ext = *raw.ext_state_size;
        if (!td_layout_ok(td0, ext))
            why = "td0 does not have the thread_alloc pcb/frame layout";
        else if (!td_layout_ok(td, ext))
            why = "td does not have the thread_alloc pcb/frame layout";
        else
            why = 0;
    }
    if (why != 0) {
        STAT(copy_refused);
        lkl_printf("ps5: cpu_copy_thread refused: %s (td=%p td0=%p) - new thread left uninitialised, the caller must not start it\n", why, td, td0);
        return;
    }
    STAT(copy_calls);
    raw.cpu_copy_thread(td, td0);
}

/*
 * thread_single.  Refusal answers 1, the value of "someone else is single-threading": the caller (core/proc/proc_exec.c retire_siblings) maps any nonzero answer
 * to EBUSY and kills the process in Linux without touching it.
 */
int ps5_ki_thread_single(lki_ptr p, int mode)
{
    const char *why;
    void *cur = curthread();
    ps5_u64 w;

    if (mode != (int)ps5_fw(PS5_FW_PS5_CONST_T2_SINGLE_EXIT))
        why = "mode is not SINGLE_EXIT (the core never asks for another mode; SINGLE_ALLPROC 3 does not exist in FreeBSD 11)";
    else if (!kptr_ok(p) || !kptr_ok(cur))
        why = "p or curthread is not a kernel pointer";
    else if ((void *)rd64(cur, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)) != p)
        why = "curthread is not a thread of p";
    else {
        w = rd64(p, ps5_fw(PS5_FW_PS5_OFF_T2_P_LOCK));
        if ((w & ~ps5_fw(PS5_FW_PS5_CONST_T2_MTX_FLAGS)) != (ps5_u64)cur)
            why = "the proc lock is not held by curthread";
        else
            why = 0;
    }
    if (why != 0) {
        STAT(single_refused);
        lkl_printf("ps5: thread_single refused: %s (p=%p mode=%d)\n", why, p, mode);
        return 1;
    }
    STAT(single_calls);
    return raw.thread_single(p, mode);
}

/* The FreeBSD 11 loader thunk over the Sony entries (native_endpoint_cred_set, kmod/lkl_loader/lkl_tables.c) in the order of the kernel's own sequence 0x55d73e-0x55d805. */
int ps5_ki_endpoint_cred_set(lki_ptr p, lki_ptr td, lki_ptr cred)
{
    const char *why;
    void *held, *old, *oldtd, *cur;
    void *lockword;

    cur = curthread();
    if (!kptr_ok(p) || !kptr_ok(td) || !kptr_ok(cred))
        why = "p, td or cred is not a kernel pointer";
    else if ((void *)rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)) != p)
        why = "td is not a thread of p";
    else if (td == cur)
        why = "td is the running thread (only a stopped child is proven)";
    else
        why = 0;
    if (why != 0) {
        STAT(cred_refused);
        lkl_printf("ps5: endpoint_cred_set refused: %s (p=%p td=%p cred=%p)\n", why, p, td, cred);
        return PS5_T2_EINVAL;
    }
    STAT(cred_calls);
    lockword = (char *)p + ps5_fw(PS5_FW_PS5_OFF_T2_P_LOCK);
    raw.mtx_lock(lockword, 0, 0, 0);
    held = raw.crhold(cred);
    old = raw.proc_set_cred(p, held);
    oldtd = (void *)rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED));
    *(void *volatile *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED)) =
        raw.crhold((void *)rd64(p, ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_UCRED)));
    raw.mtx_unlock(lockword, 0, 0, 0);
    if (oldtd != 0)                         /* the thread destructor (0xb88ae0) tests td_ucred for NULL, the kernel's own credential setup (0x55d7d2) does not */
        raw.crfree(oldtd);
    if (old != 0)
        raw.crfree(old);
    return 0;
}

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;           /* as ps5_tables.c U64(): the kimports slots are function pointers */
#define U64(p) (*(ps5_u64a *)&(p))

void ps5_ad_thread2_install(struct lkl_kimports *imp)
{
    U64(imp->cpu_copy_thread) = (ps5_u64)ps5_ki_cpu_copy_thread;
    U64(imp->thread_single) = (ps5_u64)ps5_ki_thread_single;
    U64(imp->endpoint_cred_set) = (ps5_u64)ps5_ki_endpoint_cred_set;
}
