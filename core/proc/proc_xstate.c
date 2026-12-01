/*
 * proc_xstate.c - lazy FPU/SSE/AVX transport between FreeBSD and Linux (ext_user xstate ops).
 *
 * The user FPU image of a thread lives in its pcb save area (td->td_pcb->pcb_save, the user save area while the
 * thread is in the kernel).  get: fpugetregs(td) makes that area current (it saves the live registers when the
 * thread owns the FPU); the XSAVE image is copied out as-is (standard, non-compacted format).  set: fpusetregs(td,
 * legacy 512 bytes, xsave header + extended area, size) as sysarch/sigreturn do. Both imports
 * may write the save area. Native FreeBSD ptrace accesses a stopped tracee under its PROC_LOCK;
 * the PS5 transport is restricted to self, where the save-area/FPU ownership contract is known.
 *
 * Size and feature mask come from the CPU: CPUID.1:ECX[27] (OSXSAVE) -> XGETBV(0) = enabled feature mask,
 * CPUID.(0xD,0):EBX = save size for it.  No XSAVE: 512-byte FXSAVE image, features x87|SSE.
 */
#include "proc_internal.h"
#include "../dev/lkl_dev.h"
#include "lkl_mem.h"
#include "lkl_target.h"

#define XF_FPSSE 0x3ull
#define LINUX_ESRCH 3

#ifdef LKL_PROC_TEST
unsigned proc_test_xsave_size = 832;
unsigned long long proc_test_xcr0 = 0x7;
static void
probe(u32 *size, u64 *xf)
{
    *size = proc_test_xsave_size;
    *xf = proc_test_xcr0;
}
#else
static void
probe(u32 *size, u64 *xf)
{
    u32 a, b, c, d;

    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(1), "2"(0));
    if (c & (1u << 27)) {                                  /* OSXSAVE */
        u32 lo, hi;

        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0xd), "2"(0));
        *size = b;
        *xf = ((u64)hi << 32) | lo;
    } else {
        *size = 512;
        *xf = XF_FPSSE;
    }
}
#endif

/* True for self (lifetime held by execution) or for a pinned FreeBSD
 * tracee. Never follow the saved td into the PCB before this check. */
static int
xstate_pin(const struct lkl_native_thread *id, void **proc)
{
    *proc = NULL;
    if (vec_native_is_self(id, vec_curthread()))
        return 1;
#if LKL_TARGET_REMOTE_XSTATE
    *proc = vec_native_lock(id);
    if (*proc != NULL && !(FLD32(*proc, VK->proc_p_flag) & VEC_BSD_P_WEXIT))
        return 1;
    if (*proc != NULL)
        proc_punlock(*proc);
#endif
    return 0;
}

static int
xstate_get(const struct lkl_native_thread *id, struct lkl_et_xstate *out)
{
    void *td = id->td, *proc;
    const u8 *src;
    u32 size, i;
    u64 xf;
    int err;

    probe(&size, &xf);
    if (size < 512 || size > LKL_ET_XSAVE_MAX)
        return -LKL_EINVAL;
    if (!xstate_pin(id, &proc))
        return -LINUX_ESRCH;
    err = VI->fpugetregs(td);
    if (err != 0 && (unsigned)(err - 0x20000) > 2) {
        err = -LKL_EINVAL;
        goto out;
    }
    src = FLDPTR(TD_PCB(td), VK->pcb_pcb_save);
    if (src == NULL) {
        err = -LKL_EFAULT;
        goto out;
    }
    if (LKL_TARGET_MEM_FAST) {          /* PS5: a size-dispatched copy, not a byte loop (the core is built -mno-sse -fno-builtin) */
        (void)lkl_target_mem_cpy(out->data, src, size);
    } else {
        for (i = 0; i < size; i++)
            out->data[i] = src[i];
    }
    out->size = size;
    out->reserved = 0;
    out->xfeatures = xf;
    err = 0;
out:
    if (proc != NULL)
        proc_punlock(proc);
    return err;
}

static int
xstate_set(const struct lkl_native_thread *id, const struct lkl_et_xstate *in)
{
    void *td = id->td, *proc;
    u8 zero_header[64];
    u32 size, i;
    u64 xf;
    int err;

    probe(&size, &xf);
    if (in->reserved != 0 || in->size < 512 || in->size > size)
        return -LKL_EINVAL;
    if (!xstate_pin(id, &proc))
        return -LINUX_ESRCH;
    if (in->size == 512 && size > 512) {
        /* An FXSAVE-only image on an XSAVE machine: an empty xsave header (all components in their init state). */
        for (i = 0; i < sizeof(zero_header); i++)
            zero_header[i] = 0;
        err = VI->fpusetregs(td, (void *)in->data, (char *)zero_header, sizeof(zero_header));
    } else {
        err = VI->fpusetregs(td, (void *)in->data, (char *)in->data + 512, in->size - 512);
    }
    if (proc != NULL)
        proc_punlock(proc);
    return err == 0 ? 0 : -lkl_dev_errno_bsd_to_linux(err);
}

const struct lkl_et_xstate_ops proc_xstate_ops = {
    .get = xstate_get,
    .set = xstate_set,
};

/*
 * LDT transport (modify_ldt, docs/KERNEL_LKL_SEGMENT_ABI.md 6.1): the Linux mm's LDT is authoritative; the kernel hands every changed range here and it is
 * written into the FreeBSD per-process LDT of the calling task's process by the loader's ldt_set thunk (amd64_set_ldt).  `ctx` is the task's own thread
 * (the xstate cookie), called inside its entry with the CPU lease held.  Without the import (older loader, a kernel without the LDT code) every write is
 * refused -ENOSYS and Linux keeps no LDT.
 */
static int
ldt_apply(void *ctx, u32 start, u32 num, const u64 *descs)
{
    int err;

    if (ctx != NULL && VI->ldt_set == NULL) {
        static const char msg[] = "core: ldt_set not bound: the native LDT is unavailable, an ELF32 exec / modify_ldt is refused (-ENOSYS)\n";
        static u32 said;

        if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED) == 0)      /* once: every ELF32 exec of a loader without the import lands here, and the kill that follows names no cause */
            lkl_host_log_write(msg, (int)sizeof(msg) - 1);
    }
    if (ctx == NULL || VI->ldt_set == NULL)
        return -lkl_dev_errno_bsd_to_linux(LKL_ENOSYS);   /* the kernel's ops contract is a LINUX errno (-ENOSYS = 38): LKL_ENOSYS is FreeBSD's 78 (EREMCHG on Linux) */
    err = VI->ldt_set(ctx, start, num, descs);
    return err == 0 ? 0 : -lkl_dev_errno_bsd_to_linux(err);
}

static struct lkl_et_ldt_ops proc_ldt_ops = {
    .apply = ldt_apply,
};

#ifdef LKL_SMP
static int
proc_native_runnable(unsigned long owner)
{
    int state = lkl_host_thread_runstate((void *)owner);

    /* CAN_RUN, RUNQ or RUNNING (never an inhibited FreeBSD thread). */
    return state >= 2 && state <= 4;
}
#endif

static struct lkl_et_cputime_ops proc_cputime_ops = {
    .sample_user_time = lkl_vec_sample_user_time,
#ifdef LKL_SMP
    .owner_runnable = proc_native_runnable,
#endif
};

void
proc_cputime_register(void)
{
    (void)lkl_ext_user_register_cputime_ops(&proc_cputime_ops);
}

/*
 * membarrier(2): the process's threads run natively on every host CPU, Linux is one CPU.  The barrier is an IPI round trip to every host CPU (smp_rendezvous with an
 * empty action: each CPU takes an interrupt, a serialising event, before the call returns).  Registered only with the optional import present; without it the kernel's
 * membarrier QUERY reports no command.
 */
static void
membarrier_ipi_action(void *arg)
{
    (void)arg;
}

static void
membarrier_barrier(void)
{
    VI->smp_rendezvous(NULL, membarrier_ipi_action, NULL, NULL);
}

static struct lkl_et_membarrier_ops proc_membarrier_ops = {
    .host_barrier = membarrier_barrier,
};

/*
 * The CPUs the guest reports are the host's (kernel asm/vcpu.h): getcpu answers with the host CPU the caller's native thread is on (td_oncpu, the calling thread's own, valid
 * until it is next preempted like Linux's), sched_setaffinity confines the target's native thread with the optional cpuset_setthread (virtual CPU i = host CPU i).  With one
 * virtual CPU (--one-host-cpu, or a one-CPU host) there is nothing to confine and the host CPU is not the guest's CPU 0: both answer 0 / accept.
 */
static unsigned int
cpu_host_cpu(void)
{
    return lkl_vec_host_vcpu(lkl_host_curthread());
}

static unsigned long
cpu_owner_tid(unsigned long owner)
{
    return owner ? FLD32((void *)owner, VK->thread_td_tid) : 0;
}

static int
cpu_set_affinity(unsigned long owner, lkl_u64 mask)
{
    lkl_u64 buf[32];
    unsigned i;
    unsigned long tid;

    if (VI->cpuset_setthread == NULL || proc_g.vcpus <= 1 || !owner)
        return -lkl_dev_errno_bsd_to_linux(LKL_ENOSYS);  /* Linux -ENOSYS (38), not FreeBSD's 78: recorded by the guest, not enforced */
#ifdef LKL_SMP
    tid = owner;
#else
    tid = cpu_owner_tid(owner);
#endif
    for (i = 0; i < 32; i++)
        buf[i] = 0;
    buf[0] = mask;
    i = (unsigned)VI->cpuset_setthread((int)tid, buf);
    return i == 0 ? 0 : -lkl_dev_errno_bsd_to_linux((int)i);
}

static struct lkl_et_cpu_ops proc_cpu_ops = {
    .host_cpu = cpu_host_cpu,
    .set_affinity = cpu_set_affinity,
#ifdef LKL_SMP
    .owner_tid = cpu_owner_tid,
#endif
};

void
proc_cpu_register(void)
{
    (void)lkl_ext_user_register_cpu_ops(&proc_cpu_ops);
}

void
proc_membarrier_register(void)
{
    (void)lkl_ext_user_register_membarrier_ops(VI->smp_rendezvous != NULL ? &proc_membarrier_ops : NULL);
}

void
proc_ldt_register(void)
{
    proc_ldt_ops.max_entries = VK->k_LDT_MAX;       /* the tunable the loader READ (never set by us); 0 = the loader did not know it */
    proc_ldt_ops.native_tls = VI->update_gdt_fsbase != NULL && VI->update_gdt_gsbase != NULL;
    proc_ldt_ops.native_cs64 = (u32)VK->k_UCODESEL;
    proc_ldt_ops.native_ss64 = (u32)VK->k_UDATASEL;
    (void)lkl_ext_user_register_ldt_ops(&proc_ldt_ops);     /* EBUSY: the same table registered by an earlier BOOT */
}
