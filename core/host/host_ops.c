/*
 * host_ops.c - the lkl_host_operations table of the kernel-resident core.
 *
 * Each entry is the in-kernel realization of the userland host op (plan 2.3):
 *   sem_*       host_sem.c    word protocol + wait buckets (_sleep/wakeup)
 *   mutex_*     host_mutex.c  futex-style mutex on the same buckets
 *   thread_*    host_thread.c kproc_kthread_add into kproc "lkl"
 *   tls_*       host_tls.c    td-keyed record hash
 *   timer_*     host_timer.c  callout -> lkl-irq kthread
 *   time        host_timer.c  nanouptime
 *   mem/shmem   host_mem.c    16 KiB wired blocks -> 4 KiB frames, kva_alloc+pmap_qenter
 *   jmp_buf_*   host_jmp.S    callee-saved setjmp/longjmp, no SSE
 *   print/panic host_log.c    log ring; panic -> DEAD + unwind
 * Deliberately NULL (not used by the kernel-resident build): fibers
 * (plan 2.3 "deleted"), mmap/page_alloc/page_free (no-MMU only), ioremap /
 * iomem_access / pci_ops / net_port (set by the virtio / network backends
 * that own them), thread_cputime/thread_rusage/sched_profile (optional).
 */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "lkl_prof.h"
#include "lkl_ft.h"
#include "lkl_pf.h"

/*
 * The XSAVE image of a user thread (standard, non-compacted format): CPUID.1:ECX[27] (OSXSAVE) -> XGETBV(0) = enabled feature mask,
 * CPUID.(0xD,0):EBX = save size for it; no XSAVE: the 512-byte FXSAVE image, x87|SSE.  Read once.  The only source of the size:
 * core/proc/proc_xstate.c get() writes this many bytes into a task's buffer, and the kernel allocates every task's buffer from the
 * same figure (lkl_host_operations.xstate_size).
 */
void
host_xstate_image(lkl_u32 *size, lkl_u64 *features)
{
    static lkl_u32 bytes;
    static lkl_u64 mask;
    lkl_u32 n = __atomic_load_n(&bytes, __ATOMIC_ACQUIRE);

    if (n == 0) {
        lkl_u32 a, b, c, d;

        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(1), "2"(0));
        if (c & (1u << 27)) {                                  /* OSXSAVE */
            lkl_u32 lo, hi;

            __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0xd), "2"(0));
            n = b;
            mask = ((lkl_u64)hi << 32) | lo;
        } else {
            n = 512;
            mask = 0x3;
        }
        __atomic_store_n(&bytes, n, __ATOMIC_RELEASE);
    }
    *size = n;
    *features = mask;
}

unsigned int
host_op_xstate_size(void)
{
    lkl_u32 size;
    lkl_u64 features;

    host_xstate_image(&size, &features);
    return size;
}

/* The jmp_buf ops. */
void
host_op_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
    _Static_assert(sizeof(struct lkl_host_jb) <= sizeof(jmpb->buf), "jmp buffer");
    if (host_setjmp((struct lkl_host_jb *)jmpb->buf) == 0)
        f();
}

void
host_op_jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
    host_longjmp((struct lkl_host_jb *)jmpb->buf, val);
}

/* Boot entropy for the guest's crng (setup_arch: add_bootloader_randomness).  arc4rand is the OPTIONAL kimport: without it the guest gathers its own (slowly,
 * holding the CPU lease).  0 = @buf filled. */
int
host_op_random_bytes(void *buf, unsigned long len)
{
    if (host_ki == NULL || host_ki->arc4rand == NULL || len > 256)
        return -1;
    host_ki->arc4rand(buf, (u32)len, 0);
    return 0;
}

#if LKL_CORE_TEST
/* Test blobs: the kernel's scheduler handoff events (switch, lease sem, fairness pass, idle entry, ...) go into the lkl_prof ring. */
static void
host_op_sched_profile_event(enum lkl_sched_profile_reason reason)
{
    lkl_prof(LKL_PROF_SCHED_BASE + (unsigned)reason, 0, 0);
}
#endif

/* Function timers (docs/PS5_FN_TIMERS.md): the host ops that can sleep or do real host work (a malloc(9) M_WAITOK, a kthread creation, the RAM mapping).  Only the table entries are timed; the
 * layer's own internal callers of the host_op_* functions are not. */
static void *
ft_op_mem_alloc(unsigned long size)
{
    lkl_u64 t0 = lkl_ft_tsc();
    void *p = host_op_mem_alloc(size);

    LKL_FT_END("host.mem_alloc", t0);
    return p;
}

static lkl_thread_t
ft_op_thread_create(void (*f)(void *), void *arg)
{
    lkl_u64 t0 = lkl_ft_tsc();
    lkl_thread_t t = host_op_thread_create(f, arg);

    LKL_FT_END("host.thread_create", t0);
    return t;
}

static lkl_thread_t
ft_op_thread_create_on(void (*f)(void *), void *arg, struct lkl_task_stack *stack)
{
    lkl_u64 t0 = lkl_ft_tsc();
    lkl_thread_t t = host_op_thread_create_on(f, arg, stack);

    LKL_FT_END("host.thread_create", t0);
    return t;
}

static void
ft_op_shmem_init(unsigned long size)
{
    lkl_u64 t0 = lkl_ft_tsc();

    host_op_shmem_init(size);
    LKL_FT_END("host.shmem", t0);
}

static void *
ft_op_shmem_mmap(void *addr, unsigned long pg_off, unsigned long size, enum lkl_prot prot)
{
    lkl_u64 t0 = lkl_ft_tsc();
    void *p = host_op_shmem_mmap(addr, pg_off, size, prot);

    LKL_FT_END("host.shmem", t0);
    return p;
}

static int
ft_op_munmap(void *addr, unsigned long size)
{
    lkl_u64 t0 = lkl_ft_tsc();
    int r = host_op_munmap(addr, size);

    LKL_FT_END("host.shmem", t0);
    return r;
}

static int
ft_op_munmap_lazy(void *addr, unsigned long size)
{
    lkl_u64 t0 = lkl_ft_tsc();
    int r = host_op_munmap_lazy(addr, size);

    LKL_FT_END("host.shmem", t0);
    return r;
}

#ifdef LKL_SMP
static unsigned long long spin_waits, spin_unsafe, spin_max_tsc, spin_total_tsc;

void
lkl_target_spin_wait_stats(unsigned long long *waits, unsigned long long *unsafe,
                           unsigned long long *max_tsc)
{
    *waits = __atomic_load_n(&spin_waits, __ATOMIC_RELAXED);
    *unsafe = __atomic_load_n(&spin_unsafe, __ATOMIC_RELAXED);
    *max_tsc = __atomic_load_n(&spin_max_tsc, __ATOMIC_RELAXED);
}

unsigned long long
lkl_target_spin_wait_cycles(void)
{
    return __atomic_load_n(&spin_total_tsc, __ATOMIC_RELAXED);
}

/* A guest CPU that spins gives its host CPU away.  It sleeps: a yield would only pass the CPU to threads of its own or a better
 * priority, and the thread it waits for can have a worse one. */
static unsigned long long
host_op_thread_yield(unsigned int usec)
{
    unsigned long long start, elapsed, max;

    /* Virtual Linux IRQ state permits sleep; native pins and locks do not. */
    if (!HK(thread_unwind_safe) || !HK(thread_unwind_safe)()) {
        __atomic_add_fetch(&spin_unsafe, 1, __ATOMIC_RELAXED);
        return ~0ull;
    }
    /* C_PREL(7) (11.4 and 14.x): request sub-microsecond timer precision
     * for 5-us lock-held naps, rather than coalescing with tick timers.
     * Scheduling latency may still dominate; the caller measures cycles. */
    start = __builtin_ia32_rdtsc();
    (void)HK(_sleep)(&start, NULL, 0, "lklsmp",
                    (unsigned long long)usec * 4295ull, 0,
                    usec <= 5 ? 16 /* C_PREL(7) */ : 0);
    elapsed = __builtin_ia32_rdtsc() - start;
    __atomic_add_fetch(&spin_waits, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&spin_total_tsc, elapsed, __ATOMIC_RELAXED);
    max = __atomic_load_n(&spin_max_tsc, __ATOMIC_RELAXED);
    while (elapsed > max && !__atomic_compare_exchange_n(&spin_max_tsc, &max, elapsed, 1,
                                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    return elapsed;
}

static unsigned int
host_op_thread_set_priority(void *handle, unsigned long long generation,
			    struct lkl_host_priority *priority)
{
    if (lkl_host_pri_apply == NULL || handle == NULL || generation == 0)
        return 0;
    return lkl_proc_guest_priority_apply(handle, generation, priority);
}

int
lkl_host_register_smp_ops(void)
{
    static struct lkl_smp_host_operations ops = {
        .version = LKL_SMP_HOST_OPS_VERSION,
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
        .thread_cur_record = host_op_thread_cur_record,
#endif
        .mutex_trylock = host_op_mutex_trylock,
        .sem_down_cleanup = host_op_sem_down_cleanup,
        .sem_down_carrier = host_op_sem_down_carrier,
        .dead_unwind = host_dead_unwind,
        .thread_yield = host_op_thread_yield,
        .thread_set_priority = host_op_thread_set_priority,
        .thread_priority_remote = &lkl_host_pri_remote,
    };

    ops.pc_curthread_off = host_kabi->pcpu_pc_curthread;
    ops.td_emuldata_off = host_kabi->thread_td_emuldata;

    return lkl_register_smp_host_ops(&ops, sizeof(ops));
}
#endif

struct lkl_host_operations lkl_core_host_ops = {
#if LKL_CORE_TEST
    .sched_profile_event = host_op_sched_profile_event,
#endif
    .print = host_op_print,
    .panic = host_op_panic,

    .sem_alloc = host_op_sem_alloc,
    .sem_free = host_op_sem_free,
    .sem_up = host_op_sem_up,
    .sem_down = host_op_sem_down,

    .mutex_alloc = host_op_mutex_alloc,
    .mutex_free = host_op_mutex_free,
    .mutex_lock = host_op_mutex_lock,
    .mutex_unlock = host_op_mutex_unlock,

    .thread_create = ft_op_thread_create,
    .thread_create_on = ft_op_thread_create_on,
    .thread_detach = host_op_thread_detach,
    .thread_exit = host_op_thread_exit,
    .thread_join = host_op_thread_join,
    .thread_self = host_op_thread_self,
    .thread_equal = host_op_thread_equal,
    .thread_stack = host_op_thread_stack,

    .tls_alloc = host_op_tls_alloc,
    .tls_free = host_op_tls_free,
    .tls_set = host_op_tls_set,
    .tls_get = host_op_tls_get,

    .mem_alloc = ft_op_mem_alloc,
    .mem_free = host_op_mem_free,

    .time = host_op_time,
    .wall_time = host_op_wall_time,
    .set_wall_time = host_op_set_wall_time,
    .random_bytes = host_op_random_bytes,
    .host_dirty_cap = host_op_dirty_cap,
    .xstate_size = host_op_xstate_size,

    .timer_alloc = host_op_timer_alloc,
    .timer_set_oneshot = host_op_timer_set_oneshot,
    .timer_free = host_op_timer_free,

    .jmp_buf_set = host_op_jmp_buf_set,
    .jmp_buf_longjmp = host_op_jmp_buf_longjmp,

    .memcpy = lkl_host_memcpy,
    .memset = lkl_host_memset,
    .memmove = lkl_host_memmove,

    .munmap = ft_op_munmap,
    .munmap_lazy = ft_op_munmap_lazy,
    .tlb_flush_kernel = host_op_tlb_flush_kernel,
    .shmem_init = ft_op_shmem_init,
    .shmem_mmap = ft_op_shmem_mmap,
    .vmalloc_base = LKL_TARGET_RAM_DONATION ? host_op_vmalloc_base : 0,
#if LKL_TARGET_PF
    .pf_now_ns = lkl_pf_now_ns,
    .pf_tsc_ns = lkl_pf_tsc_ns,
    .pf_on = lkl_pf_on,
    .pf_rec = lkl_pf_rec,
    .pf_path = lkl_pf_path,
    .pf_btid = lkl_pf_btid,
    .pf_td_tid = lkl_pf_td_tid,
    .pf_window = lkl_pf_window,
    .pf_sem_bind = host_op_pf_sem_bind,
    .pf_active = lkl_pf_active,
#endif
};
