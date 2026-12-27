/*
 * vec_internal.h - shared internals of core/vec (not a contract).  Freestanding; the same sources are
 * compiled with -DLKL_VEC_TEST into core/vec/test with mock imports.
 */
#ifndef LKL_VEC_INTERNAL_H
#define LKL_VEC_INTERNAL_H

#ifdef _KERNEL
#include <sys/types.h>
#include <sys/_null.h>
#else
#include <stddef.h>
#endif
#include "lkl_vec.h"

#define VEC_HIDDEN __attribute__((visibility("hidden")))
typedef lkl_u8  u8;
typedef lkl_u16 u16;
typedef lkl_u32 u32;
typedef lkl_u64 u64;
typedef lkl_s32 s32;
typedef u16 __attribute__((__may_alias__)) a16;
typedef u32 __attribute__((__may_alias__)) a32;
typedef u64 __attribute__((__may_alias__)) a64;
typedef void * __attribute__((__may_alias__)) aptr;

/* The core's validated copies (core/entry/ctl.c). */
extern struct lkl_kimports lkl_core_imports VEC_HIDDEN;
extern struct lkl_kabi lkl_core_kabi VEC_HIDDEN;
#define VI (&lkl_core_imports)
#define VK (&lkl_core_kabi)

/* Field access by kabi offset. */
#define FLD64(base, off) (*(a64 *)((u8 *)(base) + (off)))
#define FLD32(base, off) (*(a32 *)((u8 *)(base) + (off)))
#define FLD16(base, off) (*(a16 *)((u8 *)(base) + (off)))
#define FLDPTR(base, off) (*(aptr *)((u8 *)(base) + (off)))
#define TF64(tf, f) FLD64((tf), VK->trapframe_##f)

#define TD_FRAME(td) FLDPTR((td), VK->thread_td_frame)
#define TD_PCB(td)   FLDPTR((td), VK->thread_td_pcb)
#define TD_PROC(td)  FLDPTR((td), VK->thread_td_proc)

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
enum {
#define PF_KIND(name, value, desc) LKL_PF_CPU_##name = value,
#include "lkl_pf_kinds_cpu.h"
#undef PF_KIND
};

static inline void *vec_curthread(void);
static inline void vec_pf_entry(struct lkl_ktask *kt, const void *tf, uint32_t kind, int syscall)
{
    uint64_t t, req;
    u64 rip, rsp;

    if (!lkl_pf_active() || kt->linux_tid <= 0)
        return;
    t = lkl_pf_now_ns();
    if (!lkl_pf_on(t))
        return;
    rip = TF64(tf, tf_rip);
    if ((TF64(tf, tf_cs) & 3) != 3 || !rip || rip >= LKL_VEC_TASK_SIZE)
        return;
    rsp = TF64(tf, tf_rsp);
    /* Clear the publication stamp before replacing its two coordinates. */
    __atomic_store_n(&kt->pf_entry_stamp, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&kt->pf_entry_rip, rip, __ATOMIC_RELAXED);
    __atomic_store_n(&kt->pf_entry_rsp, rsp, __ATOMIC_RELAXED);
    __atomic_store_n(&kt->pf_entry_stamp, t, __ATOMIC_RELEASE);
    /* A sampler request is answered here, in the sampled thread's own context
     * from its own trapframe: a valid user RIP with no cross-thread native
     * read. Every guest thread answers, target or not. */
    if (__atomic_load_n(&kt->pf_sample_req, __ATOMIC_RELAXED) &&
        (req = __atomic_exchange_n(&kt->pf_sample_req, 0, __ATOMIC_ACQ_REL)) != 0 &&
        t - req < 1000000000ULL) {
        unsigned int cpu = __atomic_load_n(&FLD32(vec_curthread(), VK->thread_td_oncpu),
                                           __ATOMIC_RELAXED);
        u64 ids = (u64)kt->native.tid << 32 | (u32)kt->linux_tgid;

        /* flags: 1 valid user RIP, 32 self-reported at an entry; CPU+1 in b[15:8] */
        lkl_pf_rec(LKL_PF_CPU_PC, (u32)kt->linux_tid, t, t, rip,
                   1u | 32u | ((u64)(cpu + 1) << 8), ids);
        lkl_pf_rec(LKL_PF_CPU_PC_STATE, (u32)kt->linux_tid, t, t, rsp,
                   t > req ? t - req : 0, 0);
    }
    /* Filter the emitted events, not the baseline used by all-thread PC sampling. */
    if ((syscall && (++kt->pf_syscall_count & 7u)) || !lkl_pf_target_for(kt))
        return;
    lkl_pf_rec(kind, (u32)kt->linux_tid, t, t, rip, rsp,
               (u64)kt->native.tid << 32 | (u32)kt->linux_tgid);
}
#endif
/* Only for curthread or a td already pinned against native exit. Verify
 * the host TID in the registry before dereferencing recycled emuldata. */
struct lkl_ktask *vec_ktask_of(void *td) VEC_HIDDEN;
/* Is Linux thread `tid` of the process of `kt` on a host CPU: 1, 0 (asleep or in line for one), or -1 = not known.  A hint, takes no lock. */
int vec_tid_running(const struct lkl_ktask *kt, u32 tid) VEC_HIDDEN;

/* The thread executing this code: pcpu->pc_curthread via %gs. */
#ifdef LKL_VEC_TEST
extern void *(*vec_test_curthread)(void);
static inline void *vec_curthread(void) { return vec_test_curthread(); }
#else
static inline void *vec_curthread(void)
{
    void *td;

    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(td) : "r"((unsigned long)VK->pcpu_pc_curthread));
    return td;
}
#endif
/* The syscall/trap entry cleared PCB_FULL_IRET and the live FSBASE/KGSBASE MSRs are authoritative for the user's bases (rdfsbase/wrfsbase are usable from
 * user mode when CR4.FSGSBASE is on); pcb_fsbase/pcb_gsbase are whatever the last switch-out or write-back left.  This is FreeBSD's own protocol for "make the
 * pcb bases current" (amd64/machdep.c set_pcb_flags_fsgsbase, 11.4 set_pcb_flags: update_pcb_bases() = set_pcb_flags(PCB_FULL_IRET)): with interrupts
 * disabled (a switch-out cannot intervene), if the flag is still clear, save the live bases into the pcb and set the flag.  FreeBSD 11.4 only does so when
 * %fs/%gs hold the standard selectors (a base lives in the GDT for its 32-bit processes); the Linux model is that the hidden base is independent of the
 * selector (Wine WoW64 runs 64-bit unix code with %fs still holding the 32-bit TEB selector and a wrfsbase'd glibc base), so the live base is taken always.  A no-op when the flag is already set (the pcb is authoritative) or CR4.FSGSBASE is
 * off (nobody can change a base behind the pcb's back).  Must be called on the thread's own pcb in its own kernel context. */
/* CR4.FSGSBASE, read once and cached: identical on every CPU and constant after boot (`mov %cr4` costs ~1.1 us in a VM, so never per syscall).  The cache is
 * concurrently initialised by per-CPU vector entries: relaxed atomic load/store of an immutable value, never a plain racing write (vec_regs.c defines it). */
extern int vec_fsgsbase_cache VEC_HIDDEN;
#ifdef LKL_VEC_TEST
extern unsigned long (*vec_test_read_cr4)(void);
static inline unsigned long vec_read_cr4(void) { return vec_test_read_cr4(); }
#else
static inline unsigned long vec_read_cr4(void)
{
    unsigned long cr4;

    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    return cr4;
}
#endif
static inline int vec_fsgsbase_enabled(void)
{
    int v = __atomic_load_n(&vec_fsgsbase_cache, __ATOMIC_RELAXED);

    if (__builtin_expect(v < 0, 0)) {
        v = (int)((vec_read_cr4() >> 16) & 1);
        __atomic_store_n(&vec_fsgsbase_cache, v, __ATOMIC_RELAXED);
    }
    return v;
}

#ifdef LKL_VEC_TEST
extern void (*vec_test_sync_bases)(void *pcb);
static inline void vec_sync_user_bases(void *pcb) { if (vec_test_sync_bases) vec_test_sync_bases(pcb); }
#else
static inline void vec_sync_user_bases(void *pcb)
{
    unsigned long flags;

    if (!vec_fsgsbase_enabled())
        return;
    __asm__ volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) : : "memory", "cc");
    if (!(FLD32(pcb, VK->pcb_pcb_flags) & VK->k_PCB_FULL_IRET)) {
        u64 fsb;
        u32 lo, hi;

        /* FSBASE through its MSR, as Sony's own cpu_switch does (kernel 0x24baa8; the 10.60 image has no rdfsbase anywhere): RDMSR is valid at CPL0 whatever
         * the CPU's CR4.FSGSBASE, whereas rdfsbase is #UD there.  The cached CR4 bit is one CPU's value read once; a CPU whose CR4 differs (the PS5 kernel never
         * sets bit 16 itself) must not take a kernel #UD inside the trap path with interrupts off (the two 5.0 s double faults on pf86 and pf105: rip = the
         * rdfsbase in lkl_vec_regs_from_tf, called from lkl_sv_trap). */
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000100u));       /* MSR_FSBASE */
        fsb = ((u64)hi << 32) | lo;
        FLD64(pcb, VK->pcb_pcb_fsbase) = fsb;
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000102u));       /* MSR_KGSBASE: the user's %gs base while in the kernel */
        FLD64(pcb, VK->pcb_pcb_gsbase) = ((u64)hi << 32) | lo;
        __atomic_fetch_or(&FLD32(pcb, VK->pcb_pcb_flags), VK->k_PCB_FULL_IRET, __ATOMIC_SEQ_CST);
    }
    if (flags & 0x200)                                      /* RFLAGS.IF */
        __asm__ volatile("sti" : : : "memory");
}
#endif


/* Host-test observation point: runs right after pcb_fsbase/pcb_gsbase is stored (the test asserts PCB_FULL_IRET is already set - see vec_regs.c).  Nothing in production. */
#ifdef LKL_VEC_TEST
extern void (*vec_test_base_stored)(void *pcb);
#define VEC_BASE_STORED(pcb) do { if (vec_test_base_stored) vec_test_base_stored(pcb); } while (0)
#else
#define VEC_BASE_STORED(pcb) do { } while (0)
#endif

/* Which of the per-CPU counters the calling thread `td` uses: its host CPU.  Only a choice of cache line: a thread that moves meanwhile still adds atomically. */
#define VEC_CPU_SLOTS 16u
static inline u32 vec_cpu_slot(void *td)
{
    return __atomic_load_n(&FLD32(td, VK->thread_td_oncpu), __ATOMIC_RELAXED) % VEC_CPU_SLOTS;
}

extern struct lkl_vec_stats vec_stats VEC_HIDDEN;
#define VEC_STAT(f) __atomic_add_fetch(&vec_stats.f, 1, __ATOMIC_RELAXED)
extern const struct lkl_vec_ops *vec_ops VEC_HIDDEN;

static inline int vec_usable(const struct lkl_ktask *kt)
{
    return kt != NULL && kt->handle != NULL && kt->stack_base != 0 && kt->stack_size >= 4096;
}

u32 vec_debug_status(const struct lkl_ktask *kt) VEC_HIDDEN;

/* A pending entry into Linux (vec_dispatch.c). */
enum vec_call_kind { VC_SYSCALL = 1, VC_PFAULT, VC_FAULT, VC_RESUME, VC_VFORK, VC_SEGEMU };
struct vec_call {
    int kind;
    struct lkl_vec_regs regs;
    int signal, code;               /* VC_FAULT: Linux numbering */
    u64 address;                    /* VC_PFAULT / VC_FAULT */
    u32 trap_number, error_code;
    struct lkl_vec_segemu segemu;   /* VC_SEGEMU */
    long action;                    /* result of the ext_user call */
    u64 t0;                         /* LKL_BOOT_F_PERF: TSC at lkl_dispatch entry (VC_SYSCALL only; other kinds stamp in vec_handle) */
#if defined(LKL_PF) && LKL_PF
    struct lkl_pf_fault *pf_fault;   /* VC_PFAULT only; NULL when not sampled */
#endif
};
#if defined(LKL_PF) && LKL_PF
void vec_pf_fault_begin(struct vec_call *c, struct lkl_pf_fault *pf,
                        const struct lkl_ktask *kt) VEC_HIDDEN;
void vec_pf_fault_end(struct vec_call *c, long action) VEC_HIDDEN;
#endif
/* Run the call on the task's LKL stack inside an entry frame, then apply the action and write the regs
 * back to td's trapframe.  Returns 0 = resume user mode, 1 = the thread left (exit1/hook took it; in the
 * kernel this never returns, the host test returns). */
int vec_handle(void *td, struct lkl_ktask *kt, struct vec_call *c) VEC_HIDDEN;
/* vec_handle also returns 2 for a VC_SEGEMU that Linux declined: nothing was changed, the registers were not written back. */
/* User #GP in 64-bit mode (vec_segemu.c): decode the single faulting instruction, complete it for Linux's selectors 0x23/0x63.  0 = not handled (the normal fault
 * path follows), 1 = handled (resume), 2 = the thread left.  Locks dropped, sleepable. */
int vec_segemu_try(void *td, struct lkl_ktask *kt, void *tf) VEC_HIDDEN;
/* User #GP(0) on a UMIP-protected instruction: emulate the dummy Linux
 * result in the native trapframe before the fault is forwarded. */
int vec_umip_try(void *td, struct lkl_ktask *kt, void *tf) VEC_HIDDEN;
/* A user `int $0x80` that arrived as a #GP (PS5 10.60: the IDT gate is DPL 0, no ia32 stub): served as the i386 ABI.  0 = not that fault, 1 = served, 2 = the thread left. */
int vec_int80_trap_try(void *td, struct lkl_ktask *kt, void *tf) VEC_HIDDEN;
int vec_int80(void *td, struct lkl_ktask *kt, void *tf) VEC_HIDDEN;
/* The syscall entered through the `int $0x80` stub (needs the ia32_syscall kimport; 0 without it).  vec_syscall.c. */
int vec_entry_is_int80(const void *tf) VEC_HIDDEN;
void vec_vdso32_unwind(const void *tf, struct lkl_vec_regs *regs, u64 ip, u32 cs32) VEC_HIDDEN;
/* For a long-mode trap in an ELF32 task, recover the i386 vDSO context. */
void vec_vdso32_signal(const struct lkl_ktask *kt, const void *tf, struct lkl_vec_regs *regs) VEC_HIDDEN;
void vec_note_user_time(void *td, struct lkl_ktask *kt) VEC_HIDDEN;   /* native user ticks -> noted ns for the next entry */
int vec_user_time_due(void *td, struct lkl_ktask *kt) VEC_HIDDEN;       /* ordinary entry must sample its baseline or charge new ticks */

/* Mutex words of the proc / sigacts locks (the imports take lock-word pointers). */
static inline void *vec_proc_lock(void *proc) { return (u8 *)proc + VK->proc_p_mtx + VK->mtx_mtx_lock; }

/* Resolve without taking a lock through a cached native pointer. Returns
 * the locked process, or NULL. The caller unlocks it after using id->td. */
static inline void *vec_native_lock(const struct lkl_native_thread *id)
{
    void *td, *proc;

    if (id->tid == 0 || VI->tdfind == NULL)
        return NULL;
    td = VI->tdfind((int)id->tid, id->pid);
    if (td == NULL)
        return NULL;
    proc = TD_PROC(td);
    if (td == id->td && FLD32(td, VK->thread_td_tid) == id->tid &&
        (id->pid == -1 || (s32)FLD32(proc, VK->proc_p_pid) == id->pid) &&
        (!id->cookie || FLDPTR(td, VK->thread_td_emuldata) == id->cookie))
        return proc;
    VI->mtx_unlock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
    return NULL;
}

static inline int vec_native_is_self(const struct lkl_native_thread *id, void *self)
{
    return self != NULL && self == id->td && id->tid != 0 &&
           FLD32(self, VK->thread_td_tid) == id->tid &&
           (id->pid == -1 || (s32)FLD32(TD_PROC(self), VK->proc_p_pid) == id->pid) &&
           (!id->cookie || FLDPTR(self, VK->thread_td_emuldata) == id->cookie);
}
static inline void *vec_ps_lock(void *ps)     { return (u8 *)ps + VK->sigacts_ps_mtx + VK->mtx_mtx_lock; }

/* ---- pending FreeBSD signals of a thread (td_siglist | p_siglist: sigset_t = 4 x u32, signal n = bit n-1) ----- */
#define VEC_BSD_SIGKILL 9
/* proc.p_flag bits, identical on 11.4 and 14.4 (sys/proc.h: 714/717 and 822/826) */
#define VEC_BSD_PS_CLDSIGIGN  0x00000004u   /* sigacts.ps_flag: SIGCHLD ignored; with PS_NOCLDWAIT (1) exit1 reparents the child to the reaper (sys/signalvar.h, both tiers; 10.60 tests `& 5`) */
#define VEC_BSD_P_SINGLE_EXIT 0x00000400u
#define VEC_BSD_P_WEXIT       0x00002000u
#define VEC_BSD_P_STOPPED_SINGLE 0x00080000u
#define VEC_BSD_P_SINGLE_BOUNDARY 0x00400000u
static inline u32 vec_pending_word(void *td, unsigned w)
{
    return FLD32(td, VK->thread_td_siglist + 4 * w) | FLD32(TD_PROC(td), VK->proc_p_siglist + 4 * w);
}
static inline int vec_kill_pending(void *td)
{
    return (vec_pending_word(td, 0) & (1u << (VEC_BSD_SIGKILL - 1))) != 0;
}
/* Another thread is single-threading the process (exit1/execve): PCATCH sleeps return EINTR/ERESTART immediately
 * (kern_thread.c thread_suspend_check, return_instead), and the process only finishes exiting when this thread leaves. */
static inline int vec_single_exit(void *td)
{
    return (FLD32(TD_PROC(td), VK->proc_p_flag) &
            (VEC_BSD_P_SINGLE_EXIT | VEC_BSD_P_STOPPED_SINGLE | VEC_BSD_P_SINGLE_BOUNDARY)) != 0;
}
/* The thread is being killed from the FreeBSD side: SIGKILL pending, or the process is exiting (P_SINGLE_EXIT). */
static inline int vec_dying(void *td)
{
    return vec_kill_pending(td) || (FLD32(TD_PROC(td), VK->proc_p_flag) & VEC_BSD_P_SINGLE_EXIT) != 0;
}
/* Any pending signal other than SIGKILL (including our own kick): it is delivered at the user boundary. */
static inline int vec_other_pending(void *td)
{
    unsigned w;

    for (w = 0; w < 4; w++) {
        u32 bits = vec_pending_word(td, w);

        if (w == 0)
            bits &= ~(1u << (VEC_BSD_SIGKILL - 1));
        if (bits != 0)
            return 1;
    }
    return 0;
}

#endif
