/*
 * ps5_epladder.c - see ps5_epladder.h.  Position independent, no libc, no static initialiser that needs a relocation.
 *
 * Raw Sony 10.60 offsets used here without a kabi name (docs/ps5_p3/endpoint_readiness.md, own disassembly of kernel_1060.bin):
 *   proc+0x589 (byte, the copyin/copyout gate: Sony's copyin/copyout answer EFAULT while it is nonzero, 0x28e52d-0x28e541), proc+0x570 (Sony per-process object read by the vmspace_exec event handler 0xa02740),
 *   proc+0x3c0 (proc descriptor: P_ALL waits skip children that carry one), proc+0xb8 (p_state, 2 = zombie), vmspace+0x2e0 (vm_refcnt), vmspace+0x20/+0x28 (map min/max), sigacts+0xc60 (the 128-bit "caught" set, 0x583a8c-0x583ae7).
 * Kernel globals (image offsets, relative to the text base): 0x3424620 = a process pointer the PASID bind compares against (0x31f2bf), 0x33ed8f0 = the pointer to the PASID allocator state read by 0x51ffc0
 * (`mov r13,[rip+0x2ecd91b]` at 0x51ffce; bitmap at +0x60948..+0x60960 = three qwords, device list head at +0xb8, next = first qword of a node, [dev+0x6084] = active flag), 0x1a9e1b8 = max_threads_per_proc.
 */
#include "ps5_epladder.h"
#include "ps5_fw.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_ad_fpu.h"
#include "ps5_cfi.h"
#include "lkl_vec.h"
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include <stddef.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
#ifdef PS5_HOST_TEST
extern void *ps5_host_curthread;
/* The standalone host test overrides this; a packed host blob uses the real CPUID path. */
__attribute__((weak)) unsigned ps5_epladder_host_xsize;
#endif

#define LOG(...) lkl_printf("ps5: epladder " __VA_ARGS__)

#define EL_RFPROC ps5_fw(PS5_FW_PS5_CONST_RFPROC)
#define EL_RFCFDG ps5_fw(PS5_FW_PS5_CONST_RFCFDG)
#define EL_RFSTOPPED ps5_fw(PS5_FW_PS5_CONST_RFSTOPPED)
#define EL_P_PID ps5_fw(PS5_FW_PS5_CONST_P_PID)
#define EL_WEXITED ps5_fw(PS5_FW_PS5_CONST_WEXITED)
#define EL_WNOHANG ps5_fw(PS5_FW_PS5_CONST_WNOHANG)
#define EL_SRQ_BORING  0

#define EL_G           ((lkl_u64)LKL_TARGET_PMAP_GRANULE)
#define EL_TASK_SIZE   0x00007ffffffff000ull    /* LKL_VEC_TASK_SIZE (core/vec/lkl_vec.h, not on this include path; tests/ps5_epladder_host.c pins the equality) */
#define EL_UVA         PS5_EPLADDER_UVA         /* the rung-4 / rung-6 group: 16 KiB aligned, inside the placeholder, away from ps5_sig_scratch.c's 0x7fffffff8000 */
#define EL_USER_TOP    (1ull << 47)
#define EL_SIGMAX ((int)ps5_fw(PS5_FW_PS5_CONST_SIGRTMAX))
#define EL_SIGKILL ((int)ps5_fw(PS5_FW_PS5_CONST_SIGKILL))
#define EL_SIGSTOP ((int)ps5_fw(PS5_FW_PS5_CONST_SIGSTOP))
#define EL_PROG_NR     0x2a                     /* rung 6: any number, the Linux vector has ONE dispatcher entry */
#define EL_RUN_MS      200                      /* rung 6: how long the parent lets the child run in user mode before the kill */
#define EL_KILL_MS     3000                     /* rung 6: how long after the kill the child may take to become a zombie */

#define EL_PROC_GATE ps5_fw(PS5_FW_PS5_OFF_PROC_GATE)
#define EL_PROC_P570 ps5_fw(PS5_FW_PS5_OFF_PROC_P570)
#define EL_PROC_P3C0 ps5_fw(PS5_FW_PS5_OFF_PROC_P3C0)
#define EL_PROC_STATE ps5_fw(PS5_FW_PS5_OFF_PROC_STATE)
#define EL_PROC_ZOMBIE ps5_fw(PS5_FW_PS5_CONST_PROC_ZOMBIE)
#define EL_VM_MIN ps5_fw(PS5_FW_PS5_OFF_VMSPACE_MIN)
#define EL_VM_MAX ps5_fw(PS5_FW_PS5_OFF_VMSPACE_MAX)
#define EL_VM_REFCNT ps5_fw(PS5_FW_PS5_OFF_VMSPACE_REFCNT)
#define EL_SIGACTS_CAUGHT ps5_fw(PS5_FW_PS5_OFF_SIGACTS_CAUGHT)

#define EL_G_PASID_PROC ps5_fw(PS5_FW_PS5_DATA_EL_G_PASID_PROC)
#define EL_G_PASID_STATE ps5_fw(PS5_FW_PS5_DATA_EL_G_PASID_STATE)
#define EL_PASID_BITMAP ps5_fw(PS5_FW_PS5_OFF_PASID_BITMAP)
#define EL_PASID_DEVLIST ps5_fw(PS5_FW_PS5_OFF_PASID_DEVLIST)
#define EL_PASID_DEVFLAG ps5_fw(PS5_FW_PS5_OFF_PASID_DEVFLAG)
#define EL_G_MAX_THREADS ps5_fw(PS5_FW_PS5_DATA_TH1_MAX_THREADS)

static struct ps5_bases bases;

static struct {
    lkl_u32 done;                 /* runner finished */
    lkl_u32 child_ran;            /* the child's start function ran */
    lkl_u32 child_done;           /* the child finished its rung (set right before exit1) */
    lkl_u32 result;
    lkl_u32 child_result;
    unsigned rung, level;         /* level = cumulative rung (1, 2, 3, 4, 5, 6, 7); 6 is its own chain */
    int after;                    /* rung 41: the parent releases */
    int pid;
    void *p2, *td2;
    lkl_u64 minuser, maxuser, ph_start, ph_end;
    /* rung 41 hand-over (child -> parent) */
    void *held_ref, *held_desc;
    lkl_u64 held_resident0;
    /* rung 6 */
    struct lkl_vec_stats stats0;  /* dispatcher counters before the child could run */
    lkl_u32 r6_result;            /* the parent's verdict on the user-mode run (0 = ok), reported after the reap */
    lkl_u64 r6_entries, r6_no_task;
} el;

static lkl_u8 zero_header[512];
static lkl_u8 fpu_img[4096] __attribute__((aligned(64)));

static inline lkl_u8 *fld(void *base, lkl_u64 off)
{
    return (lkl_u8 *)base + off;
}

static int kp(const void *p)
{
    const lkl_u64 v = (lkl_u64)(unsigned long)p;

#ifdef PS5_HOST_TEST
    return v != 0 && v != ~0ull;
#else
    return v >= 0xffff800000000000ull && v != ~0ull;
#endif
}

static lkl_u64 rd64(const void *base, lkl_u64 off)
{
    return *(const volatile lkl_u64 *)((const lkl_u8 *)base + off);
}

static lkl_u32 rd32(const void *base, lkl_u64 off)
{
    return *(const volatile lkl_u32 *)((const lkl_u8 *)base + off);
}

static lkl_u32 rd8(const void *base, lkl_u64 off)
{
    return *(const volatile lkl_u8 *)((const lkl_u8 *)base + off);
}

static void *rdp(const void *base, lkl_u64 off)
{
    return (void *)(unsigned long)rd64(base, off);
}

static int pid_of(void *proc)
{
    return kp(proc) ? (int)(lkl_s32)rd32(proc, kab->proc_p_pid) : -1;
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

static const char *pte_tag = "r4";     /* the ring prefix of pte_check / pte_apply: r6 reuses them for its program group */

static lkl_u32 fail(lkl_u32 code, lkl_u32 step, lkl_u32 detail)
{
    return code | (step << 8) | (detail << 16);
}

void ps5_epladder_bases(const struct ps5_bases *b)
{
    bases.text = b->text;
    bases.data = b->data;
}

/* ---------------------------------------------------------------- rung 1: read-only probes ---------------------------------------------------------------- */

static void *kglobal(lkl_u64 off)
{
    return bases.text ? (void *)(unsigned long)(bases.text + off) : NULL;
}

static lkl_u32 popcount64(lkl_u64 v)
{
    lkl_u32 n = 0;

    for (; v; v &= v - 1)
        n++;
    return n;
}

static void probe_vec(const char *what, void *vec)
{
    if (!kp(vec)) {
        LOG("r1: %s vector %p not a kernel pointer\n", what, vec);
        return;
    }
    LOG("r1: %s vector %p sv_minuser=%#llx sv_maxuser=%#llx\n", what, vec, rd64(vec, kab->sysentvec_sv_minuser), rd64(vec, kab->sysentvec_sv_maxuser));
}

static void probe_proc(const char *tag, void *proc)
{
    void *vm = kp(proc) ? rdp(proc, kab->proc_p_vmspace) : NULL;
    void *ps = kp(proc) ? rdp(proc, kab->proc_p_sigacts) : NULL;

    if (!kp(proc)) {
        LOG("r1: %s proc %p not a kernel pointer\n", tag, proc);
        return;
    }
    LOG("r1: %s proc=%p pid=%d state=%u p_flag=%#x gate[+%#llx]=%#x\n", tag, proc, pid_of(proc), rd32(proc, EL_PROC_STATE), rd32(proc, kab->proc_p_flag), (unsigned long long)EL_PROC_GATE, rd8(proc, EL_PROC_GATE));
    LOG("r1: %s [+%#llx]=%p [+%#llx]=%p emuldata[+%#x]=%p\n", tag, (unsigned long long)EL_PROC_P570, rdp(proc, EL_PROC_P570), (unsigned long long)EL_PROC_P3C0, rdp(proc, EL_PROC_P3C0), (unsigned)kab->proc_p_emuldata, rdp(proc, kab->proc_p_emuldata));
    LOG("r1: %s p_sysent=%p vmspace=%p sigacts=%p\n", tag, rdp(proc, kab->proc_p_sysent), vm, ps);
    if (kp(vm)) {
        void *pmap = fld(vm, kab->vmspace_vm_pmap);

        LOG("r1: %s vmspace %p refcnt=%u map [%#llx, %#llx) pmap=%p resident=%lld\n", tag, vm, rd32(vm, EL_VM_REFCNT), rd64(vm, EL_VM_MIN), rd64(vm, EL_VM_MAX), pmap,
            kab->pmap_pm_stats == LKL_KABI_ABSENT ? -1ll : (long long)rd64(pmap, kab->pmap_pm_stats));
    }
    if (kp(ps))
        LOG("r1: %s sigacts caught[+%#x]=%016llx %016llx ps_flag=%#x\n", tag, (unsigned)EL_SIGACTS_CAUGHT, rd64(ps, EL_SIGACTS_CAUGHT), rd64(ps, EL_SIGACTS_CAUGHT + 8), rd32(ps, kab->sigacts_ps_flag));
}

static void probe_thread(const char *tag, void *td2)
{
    void *kstack, *pcb;
    lkl_u32 pages;

    if (!kp(td2)) {
        LOG("r1: %s thread %p not a kernel pointer\n", tag, td2);
        return;
    }
    kstack = rdp(td2, kab->thread_td_kstack);
    pages = rd32(td2, kab->thread_td_kstack_pages);
    pcb = rdp(td2, kab->thread_td_pcb);
    LOG("r1: %s thread=%p tid=%d state=%u td_pflags=%#x emuldata[+%#x]=%p\n", tag, td2, (int)(lkl_s32)rd32(td2, kab->thread_td_tid), rd32(td2, kab->thread_td_state),
        rd32(td2, kab->thread_td_pflags), (unsigned)kab->thread_td_emuldata, rdp(td2, kab->thread_td_emuldata));
    LOG("r1: %s lock=%p pcb=%p frame=%p\n", tag, rdp(td2, kab->thread_td_lock), pcb, rdp(td2, kab->thread_td_frame));
    LOG("r1: %s kstack=%p pages=%u (%u bytes) top=%p\n", tag, kstack, pages, pages * (unsigned)LKL_TARGET_KSTACK_UNIT, pages ? (void *)((lkl_u8 *)kstack + (lkl_u64)pages * LKL_TARGET_KSTACK_UNIT) : NULL);
    LOG("r1: %s pcb is %s the stack, pcb+0x1c0 (fpu save) is %s the stack\n", tag,
        (kp(kstack) && kp(pcb) && pages && (lkl_u8 *)pcb >= (lkl_u8 *)kstack && (lkl_u8 *)pcb < (lkl_u8 *)kstack + (lkl_u64)pages * LKL_TARGET_KSTACK_UNIT) ? "inside" : "OUTSIDE",
        (kp(kstack) && kp(pcb) && pages && (lkl_u8 *)pcb + ps5_fw(PS5_FW_PS5_OFF_FPU_PCB_SAVE) < (lkl_u8 *)kstack + (lkl_u64)pages * LKL_TARGET_KSTACK_UNIT) ? "inside" : "OUTSIDE");
}

static void probe_globals(void)
{
    void *g, *pproc, *dev, *maxthr;
    lkl_u64 w0, w1, w2;
    lkl_u32 nodes = 0, active = 0;

    if (bases.text == 0) {
        LOG("r1: kernel globals skipped: no image base was handed to the ladder\n");
        return;
    }
    pproc = rdp(kglobal(EL_G_PASID_PROC), 0);
    LOG("r1: [%#llx] PASID-bind process=%p pid=%d\n", EL_G_PASID_PROC, pproc, pid_of(pproc));
    g = rdp(kglobal(EL_G_PASID_STATE), 0);
    if (!kp(g)) {
        LOG("r1: [%#llx] PASID allocator state %p not a kernel pointer\n", EL_G_PASID_STATE, g);
    } else {
        w0 = rd64(g, EL_PASID_BITMAP);
        w1 = rd64(g, EL_PASID_BITMAP + 8);
        w2 = rd64(g, EL_PASID_BITMAP + 16);
        dev = rdp(g, EL_PASID_DEVLIST);
        while (kp(dev) && nodes < 16) {
            nodes++;
            if (rd32(dev, EL_PASID_DEVFLAG) != 0)
                active++;
            dev = rdp(dev, 0);
        }
        LOG("r1: [%#llx] PASID state=%p bitmap=%016llx %016llx %016llx used=%u of 192 devices=%u active=%u%s\n", EL_G_PASID_STATE, g, w0, w1, w2, popcount64(w0) + popcount64(w1) + popcount64(w2), nodes,
            active, nodes >= 16 ? " (list walk stopped at 16)" : "");
    }
    maxthr = kglobal(EL_G_MAX_THREADS);
    LOG("r1: [%#llx] max_threads_per_proc=%d\n", EL_G_MAX_THREADS, (int)(lkl_s32)rd32(maxthr, 0));
}

static void probe_kproc(void *kproc)
{
    LOG("r1: kproc proc=%p pid=%d p_flag=%#x gate[+%#llx]=%#x [+%#llx]=%p [+%#llx]=%p p_sysent=%p ucred=%p\n", kproc, pid_of(kproc), rd32(kproc, kab->proc_p_flag), (unsigned long long)EL_PROC_GATE, rd8(kproc, EL_PROC_GATE),
        (unsigned long long)EL_PROC_P570, rdp(kproc, EL_PROC_P570), (unsigned long long)EL_PROC_P3C0, rdp(kproc, EL_PROC_P3C0), rdp(kproc, kab->proc_p_sysent), rdp(kproc, kab->proc_p_ucred));
    probe_vec("kproc", rdp(kproc, kab->proc_p_sysent));
    probe_vec("linux64", (void *)(unsigned long)lkl_keep.linux64_vec);
}

/* ---------------------------------------------------------------- child side ---------------------------------------------------------------- */

static void ep_sig_dummy(int sig)
{
    (void)sig;                       /* never executed: nothing delivers a signal to the ladder's child */
}

/* rung 2: vmspace_exec with the values proc_new_vmspace reads from the vector the process will carry (the core's Linux vector: the child's own p_sysent is the kproc's) */
static lkl_u32 c_exec(void *td, void *proc)
{
    void *cvec = rdp(proc, kab->proc_p_sysent), *lvec = (void *)(unsigned long)lkl_keep.linux64_vec, *vec = kp(lvec) ? lvec : cvec;
    void *oldvm = rdp(proc, kab->proc_p_vmspace), *newvm;
    lkl_u32 oldref, pflags;
    int err;

    if (!kp(vec) || !kp(oldvm)) {
        LOG("r2: no usable vector (%p) / vmspace (%p)\n", vec, oldvm);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_EXEC_BOUNDS, 22);
    }
    el.minuser = rd64(vec, kab->sysentvec_sv_minuser);
    el.maxuser = rd64(vec, kab->sysentvec_sv_maxuser);
    if (el.maxuser < 2 * EL_G) {
        LOG("r2: sv_maxuser %#llx of the vector %p is not a user range\n", el.maxuser, vec);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_EXEC_BOUNDS, 22);
    }
    LOG("r2: vmspace_exec(proc=%p, minuser=%#llx, maxuser=%#llx) from the %s vector %p (the child's own p_sysent %p)\n", proc, el.minuser, el.maxuser, kp(lvec) ? "linux64" : "child", vec, cvec);
    err = lki->vmspace_exec(proc, el.minuser, el.maxuser);
    newvm = rdp(proc, kab->proc_p_vmspace);
    LOG("r2: vmspace_exec rc=%d p_vmspace old=%p new=%p td_pflags=%#x\n", err, oldvm, newvm, rd32(td, kab->thread_td_pflags));
    if (err != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_EXEC, (lkl_u32)err);
    /* exec_cleanup(): vmspace_exec marked the CALLING thread TDP_EXECVMSPC (a second exec by it would trip the KASSERT) and left the old vmspace to us */
    pflags = rd32(td, kab->thread_td_pflags);
    *(volatile lkl_u32 *)fld(td, kab->thread_td_pflags) = pflags & ~(lkl_u32)kab->k_TDP_EXECVMSPC;
    if (!kp(newvm) || newvm == oldvm) {
        LOG("r2: p_vmspace after exec is not a new vmspace: the old one is NOT freed\n");
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_EXEC_VM, 22);
    }
    oldref = rd32(oldvm, EL_VM_REFCNT);                 /* read before the free: after the last reference the object is gone */
    LOG("r2: td_pflags %#x -> %#x; old vmspace %p refcnt=%u (1 = ours: vmspace_free destroys it), new vmspace %p refcnt=%u map [%#llx, %#llx)\n", pflags, rd32(td, kab->thread_td_pflags), oldvm, oldref,
        newvm, rd32(newvm, EL_VM_REFCNT), rd64(newvm, EL_VM_MIN), rd64(newvm, EL_VM_MAX));
    lki->vmspace_free(oldvm);
    LOG("r2: vmspace_free(old %p) returned\n", oldvm);
    return PS5_EPLADDER_OK;
}

/* rung 3: the placeholder, bounds exactly as core/proc/proc_start.c proc_new_vmspace (F2: the kernel's own teardown hands the ENTRY bounds to pmap_remove) */
static lkl_u32 c_placeholder(void *proc)
{
    void *vm = rdp(proc, kab->proc_p_vmspace), *map = fld(vm, kab->vmspace_vm_map);
    lkl_u64 start = EL_G, end = (EL_TASK_SIZE + EL_G - 1) & ~(EL_G - 1);
    int err;

    if (end > el.maxuser)
        end = el.maxuser & ~(EL_G - 1);
    el.ph_start = start;
    el.ph_end = end;
    if (end <= start) {
        LOG("r3: placeholder [%#llx, %#llx) is empty\n", start, end);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_MAP_RANGE, 22);
    }
    LOG("r3: vm_map_insert(map=%p, NONE/NONE, [%#llx, %#llx)) under vm_map_lock_\n", map, start, end);
    lki->vm_map_lock_(map, "lkl", 0);
    err = lki->vm_map_insert(map, NULL, 0, start, end, 0 /* VM_PROT_NONE */, 0 /* max VM_PROT_NONE */, 0 /* NOT MAP_NOFAULT */);
    lki->vm_map_unlock_(map, "lkl", 0);
    LOG("r3: vm_map_insert rc=%d (0 = inserted); map unlocked\n", err);
    if (err != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_MAP_INSERT, (lkl_u32)err);
    return PS5_EPLADDER_OK;
}

static lkl_u64 resident(void *pmap)
{
    return kab->pmap_pm_stats == LKL_KABI_ABSENT ? 0 : rd64(pmap, kab->pmap_pm_stats);
}

/* pte_check: every slot of the group at EL_UVA grants exactly want[i] (R=1, W=2, X=4); logs the four raw PTEs */
static lkl_u32 pte_check(void *pmap, unsigned phase, const char *what, const unsigned char want[4])
{
    ps5_u64 pte[4];
    unsigned acc = 0, i;
    int e = ps5_pte_read(pmap, EL_UVA, pte, &acc);

    if (e != 0) {
        LOG("%s: %s: ps5_pte_read rc=%d\n", pte_tag, what, e);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_PTE, (lkl_u32)(-e) & 0xffff);
    }
    LOG("%s: %s: PTEs %016llx %016llx %016llx %016llx accessible=%#x\n", pte_tag, what, pte[0], pte[1], pte[2], pte[3], acc);
    for (i = 0; i < 4; i++) {
        const unsigned got = ps5_pte_access(pte[i]);

        if (got != want[i]) {
            LOG("%s: %s: slot %u grants access %u, wanted %u\n", pte_tag, what, i, got, (unsigned)want[i]);
            return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ACCESS, (phase << 8) | (i << 4) | got);
        }
    }
    return PS5_EPLADDER_OK;
}

static lkl_u32 pte_apply(void *pmap, const char *what, unsigned mask, const unsigned char want[4])
{
    unsigned acc = 0;
    int e = ps5_pte_set(pmap, EL_UVA, mask, want, &acc);

    LOG("%s: ps5_pte_set(%s, mask %#x) rc=%d accessible=%#x\n", pte_tag, what, mask, e, acc);
    if (e < 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_PTE, (lkl_u32)(-e) & 0xffff);
    return PS5_EPLADDER_OK;
}

/* the release of rung 4: ps5_mm_remove(0, 2^47) (what mm_release does), the group back to the allocator, the projector's vmspace reference.  Used by the child (rung 4/5/7) and the parent (rung 41). */
static lkl_u32 r4_release(const char *tag, void *ref, void *desc, lkl_u64 res0, lkl_u32 stepRemove, lkl_u32 stepRes)
{
    void *pmap = fld(ref, kab->vmspace_vm_pmap);
    lkl_u64 resBefore = resident(pmap), resAfter;
    lkl_u32 r = PS5_EPLADDER_OK;
    int e;

    e = ps5_mm_remove(pmap, 0, EL_USER_TOP);
    resAfter = resident(pmap);
    LOG("%s: ps5_mm_remove(0, 2^47) rc=%d; resident before=%llu after=%llu baseline=%llu\n", tag, e, resBefore, resAfter, res0);
    if (e != 0)
        r = fail(PS5_EPLADDER_RUNG, stepRemove, (lkl_u32)e);
    else if (resAfter != res0)
        r = fail(PS5_EPLADDER_RUNG, stepRes, (lkl_u32)(resAfter - res0) & 0xffff);
    if (desc != NULL && e == 0) {
        lki->page_block_free(desc, 4);
        LOG("%s: page_block_free(%p) returned\n", tag, desc);
    } else if (desc != NULL) {
        LOG("%s: the group %p is NOT freed: it may still be mapped\n", tag, desc);       /* a freed frame that a pmap still maps is worse than a leak */
    }
    lki->vmspace_free(ref);
    LOG("%s: vmspace_free(%p) (the projector's reference) returned\n", tag, ref);
    return r;
}

/* rung 4: vmspace_acquire_ref, one 16 KiB group at EL_UVA with R, RW, RX, a hole, then the release (before exit1; rung 41 hands it to the parent) */
static lkl_u32 c_pmap(void *proc)
{
    static const unsigned char wantR[4] = { 1, 1, 1, 1 }, wantRW[4] = { 3, 3, 3, 3 }, wantRX[4] = { 5, 5, 5, 5 }, wantHole[4] = { 5, 5, 5, 0 }, holeSlot[4] = { 0, 0, 0, 0 };
    void *ref, *pmap, *desc = NULL;
    lkl_u64 res0, resMapped;
    lkl_u32 r = PS5_EPLADDER_OK;
    int e;

    if (el.ph_end < EL_UVA + EL_G) {
        LOG("r4: the placeholder ends at %#llx, below the test group at %#llx\n", el.ph_end, EL_UVA);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_MAP_RANGE, 22);
    }
    ref = lki->vmspace_acquire_ref(proc);
    LOG("r4: vmspace_acquire_ref(proc %p) = %p (p_vmspace %p) refcnt=%u\n", proc, ref, rdp(proc, kab->proc_p_vmspace), kp(ref) ? rd32(ref, EL_VM_REFCNT) : 0);
    if (!kp(ref))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 22);
    if (ref != rdp(proc, kab->proc_p_vmspace)) {
        lki->vmspace_free(ref);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 1);
    }
    pmap = fld(ref, kab->vmspace_vm_pmap);
    res0 = resident(pmap);
    LOG("r4: pmap=%p resident baseline=%llu\n", pmap, res0);
    desc = lki->page_block_alloc(4, EL_G);
    LOG("r4: page_block_alloc(4 pages, align %llu) = %p\n", EL_G, desc);
    if (!kp(desc)) {
        lki->vmspace_free(ref);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ALLOC, 12);
    }
    e = ps5_mm_enter(pmap, EL_UVA, desc, 1 /* R */, 0);
    resMapped = resident(pmap);
    LOG("r4: ps5_mm_enter(va %#llx, R) rc=%d resident=%llu\n", EL_UVA, e, resMapped);
    if (e != 0) {
        r = fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ENTER, (lkl_u32)e);
        goto out;
    }
    if ((r = pte_check(pmap, 1, "R", wantR)) != 0)
        goto out;
    if ((r = pte_apply(pmap, "RW", 0xf, wantRW)) != 0 || (r = pte_check(pmap, 2, "RW", wantRW)) != 0)
        goto out;
    if ((r = pte_apply(pmap, "RX", 0xf, wantRX)) != 0 || (r = pte_check(pmap, 3, "RX", wantRX)) != 0)
        goto out;
    if ((r = pte_apply(pmap, "hole in slot 3", 0x8, holeSlot)) != 0 || (r = pte_check(pmap, 4, "RX+hole", wantHole)) != 0)
        goto out;
    r = PS5_EPLADDER_OK;
out:
    if (r == PS5_EPLADDER_OK && el.after) {          /* rung 41: the parent releases after the child exited; the group stays mapped until then */
        el.held_ref = ref;
        el.held_desc = desc;
        el.held_resident0 = res0;
        LOG("r4: release deferred to after exit1 (rung 41): ref=%p group=%p\n", ref, desc);
        return PS5_EPLADDER_OK;
    }
    {
        const lkl_u32 rr = r4_release("r4", ref, desc, res0, PS5_ELS_PMAP_REMOVE, PS5_ELS_PMAP_RESIDENT);

        return r != PS5_EPLADDER_OK ? r : rr;
    }
}

/* rung 5: catch_all_signals through the installed adapter: signals 1..126 except SIGKILL (9) and SIGSTOP (17), handler != SIG_DFL/SIG_IGN, SA_NODEFER, empty mask */
static lkl_u32 c_sig(void *td, void *proc)
{
    static const int probe_sigs[] = { 1, 2, 15, 20, 64, 65, 126 };
    lkl_u64 act[8], oact[8], c0 = 0, c1 = 0, b0 = 0, b1 = 0;
    void *ps = rdp(proc, kab->proc_p_sigacts);
    lkl_u32 nfail = 0, ncall = 0, first = 0, miss = 0, extra = 0;
    unsigned i;
    int sig, rc;

    if (kab->sizeof_sigaction == 0 || kab->sizeof_sigaction > sizeof(act)) {
        LOG("r5: sizeof(struct sigaction) %u is not usable\n", (unsigned)kab->sizeof_sigaction);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_SIG_ACT, 22);
    }
    if (kp(ps)) {
        b0 = rd64(ps, EL_SIGACTS_CAUGHT);
        b1 = rd64(ps, EL_SIGACTS_CAUGHT + 8);
    }
    for (i = 0; i < 8; i++)
        act[i] = 0;
    *(void *volatile *)fld(act, kab->sigaction_sa_handler) = (void *)&ep_sig_dummy;
    *(volatile lkl_u32 *)fld(act, kab->sigaction_sa_flags) = kab->k_SA_NODEFER;
    LOG("r5: catch_all_signals: kern_sigaction(td=%p, 1..%d without 9 and 17, handler %p, SA_NODEFER %#x)\n", td, (int)EL_SIGMAX, (void *)&ep_sig_dummy, (unsigned)kab->k_SA_NODEFER);
    LOG("r5: sigacts caught[+%#x] before %016llx %016llx\n", (unsigned)EL_SIGACTS_CAUGHT, b0, b1);
    for (sig = 1; sig <= EL_SIGMAX; sig++) {
        if (sig == EL_SIGKILL || sig == EL_SIGSTOP)
            continue;
        rc = lki->kern_sigaction(td, sig, act, NULL, 0);
        ncall++;
        if (rc != 0) {
            if (nfail == 0)
                first = (lkl_u32)rc;
            if (nfail++ < 3)
                LOG("r5: kern_sigaction(sig %d) rc=%d\n", sig, rc);
            if (nfail >= 8)
                break;                              /* bounded: the first refusals say what is wrong */
        }
    }
    LOG("r5: %u kern_sigaction calls, %u refused%s, first errno %u\n", ncall, nfail, nfail >= 8 ? " (stopped after 8 refusals)" : "", first);
    if (nfail != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_SIG_ACT, first);
    if (kp(ps)) {
        c0 = rd64(ps, EL_SIGACTS_CAUGHT);
        c1 = rd64(ps, EL_SIGACTS_CAUGHT + 8);
        for (sig = 1; sig <= 128; sig++) {
            const lkl_u64 w = sig <= 64 ? c0 : c1, bit = 1ull << ((sig - 1) & 63);
            const int want = sig <= EL_SIGMAX && sig != EL_SIGKILL && sig != EL_SIGSTOP;

            if (want && !(w & bit))
                miss++;
            else if (!want && (w & bit) && !((sig <= 64 ? b0 : b1) & bit))
                extra++;
        }
        LOG("r5: sigacts caught[+%#x] after %016llx %016llx: %u of 124 registered signals missing, %u unexpected new bits\n", (unsigned)EL_SIGACTS_CAUGHT, c0, c1, miss, extra);
    } else {
        LOG("r5: sigacts %p is not a kernel pointer: caught bits not read\n", ps);
        miss++;
    }
    for (i = 0; i < sizeof(probe_sigs) / sizeof(probe_sigs[0]); i++) {
        unsigned j;
        void *h;
        lkl_u32 f;

        for (j = 0; j < 8; j++)
            oact[j] = 0;
        rc = lki->kern_sigaction(td, probe_sigs[i], NULL, oact, 0);
        h = *(void *volatile *)fld(oact, kab->sigaction_sa_handler);
        f = *(volatile lkl_u32 *)fld(oact, kab->sigaction_sa_flags);
        LOG("r5: oact readback sig %d rc=%d handler=%p flags=%#x\n", probe_sigs[i], rc, h, f);
        if (rc != 0 || h != (void *)&ep_sig_dummy || (f & kab->k_SA_NODEFER) == 0)
            miss++;
    }
    if (miss != 0 || extra != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_SIG_CAUGHT, (miss + extra) & 0xffff);
    return PS5_EPLADDER_OK;
}


/* rung 6 ---------------------------------------------------------------------- the first user entry WITHOUT Linux ---------------------------------------------------------------------- */

/* The user program: `mov eax, EL_PROG_NR; syscall; jmp .-9` (the loop is 9 bytes: 5 + 2 + 2). */
static const lkl_u8 el_prog[9] = { 0xb8, EL_PROG_NR, 0x00, 0x00, 0x00, 0x0f, 0x05, 0xeb, 0xf7 };

/* The Linux vector must be exactly what a user process may carry: the kernel range-checks the dispatcher slot, sv_fetch_syscall_args, sv_set_syscall_retval, sv_sendsig and sv_trap against
 * CFI thunk tables (a miss is the violation handler 0x48e100 and a ud2), so every one of them must hold the thunk of its route (ps5_stage.c ps5_linux_vec_route, installed by PREPARE with routes).
 * Returns 0 or the PS5_ELS_USER_VEC detail. */
static lkl_u32 vec_routed(void *lvec)
{
    static const unsigned ids[4] = { PS5_ROUTE_FETCH, PS5_ROUTE_RETVAL, PS5_ROUTE_SENDSIG, PS5_ROUTE_TRAP };
    const lkl_u64 offs[4] = { kab->sysentvec_sv_fetch_syscall_args, kab->sysentvec_sv_set_syscall_retval, kab->sysentvec_sv_sendsig, kab->sysentvec_sv_trap };
    void *table;
    unsigned i;

    if (!kp(lvec))
        return 1;
    table = rdp(lvec, kab->sysentvec_sv_table);
    if (!kp(table) || ps5_cfi_thunk(PS5_ROUTE_DISPATCH) == 0 || rd64(table, kab->sysent_sy_call) != ps5_cfi_thunk(PS5_ROUTE_DISPATCH))
        return 2;
    for (i = 0; i < 4; i++)
        if (ps5_cfi_thunk(ids[i]) == 0 || rd64(lvec, offs[i]) != ps5_cfi_thunk(ids[i]))
            return 3 + i;
    return 0;
}

static void *proc_lock_word(void *proc)
{
    return (lkl_u8 *)proc + kab->proc_p_mtx + kab->mtx_mtx_lock;
}

/* The first trapframe, as core/proc/proc_start.c proc_frame_init builds it for an endpoint (same fields, the real lkl_vec_regs_to_tf): nothing of the creating thread's frame survives, the native user
 * selectors, TF_HASSEGS, the registers from a lkl_vec_regs image, PCB_FULL_IRET set by the write-back before any base is stored.  Reads every field back. */
static lkl_u32 c_frame(void *td)
{
    void *tf = rdp(td, kab->thread_td_frame), *pcb = rdp(td, kab->thread_td_pcb);
    struct lkl_vec_regs r;
    unsigned i;
    int refused;

    if (!kp(tf) || !kp(pcb) || kab->sizeof_trapframe == 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 22);
    for (i = 0; i < kab->sizeof_trapframe; i++)
        *(volatile lkl_u8 *)fld(tf, i) = 0;
    *(volatile lkl_u64 *)fld(tf, kab->trapframe_tf_cs) = kab->k_UCODESEL;
    *(volatile lkl_u64 *)fld(tf, kab->trapframe_tf_ss) = kab->k_UDATASEL;
    *(volatile lkl_u16 *)fld(tf, kab->trapframe_tf_ds) = (lkl_u16)kab->k_UDATASEL;
    *(volatile lkl_u16 *)fld(tf, kab->trapframe_tf_es) = (lkl_u16)kab->k_UDATASEL;
    *(volatile lkl_u32 *)fld(tf, kab->trapframe_tf_flags) = kab->k_TF_HASSEGS;
    lkl_zero(&r, sizeof(r));
    r.rip = EL_UVA;
    r.rsp = EL_UVA + EL_G - 0x100;               /* inside the RX group: the loop never touches the stack, a stray push would fault instead of writing */
    r.rflags = 0x202;
    r.cs = kab->k_UCODESEL;
    r.ss = kab->k_UDATASEL;
    refused = lkl_vec_regs_to_tf(tf, pcb, &r, 0);
    LOG("r6: first frame: rip=%#llx rsp=%#llx cs=%#llx ss=%#llx rflags=%#llx tf_flags=%#x pcb_flags=%#x fs=%#x gs=%#x (bases refused %d)\n", rd64(tf, kab->trapframe_tf_rip), rd64(tf, kab->trapframe_tf_rsp),
        rd64(tf, kab->trapframe_tf_cs), rd64(tf, kab->trapframe_tf_ss), rd64(tf, kab->trapframe_tf_rflags), rd32(tf, kab->trapframe_tf_flags), rd32(pcb, kab->pcb_pcb_flags),
        (unsigned)*(volatile lkl_u16 *)fld(tf, kab->trapframe_tf_fs), (unsigned)*(volatile lkl_u16 *)fld(tf, kab->trapframe_tf_gs), refused);
    if (refused != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 7);
    if (rd64(tf, kab->trapframe_tf_cs) != kab->k_UCODESEL)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 1);
    if (rd64(tf, kab->trapframe_tf_ss) != kab->k_UDATASEL)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 2);
    if (rd64(tf, kab->trapframe_tf_rip) != EL_UVA)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 3);
    if (rd64(tf, kab->trapframe_tf_rsp) != r.rsp)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 4);
    if ((rd64(tf, kab->trapframe_tf_rflags) & ~0x40dd5ull) != 0x202)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 5);
    if ((rd32(pcb, kab->pcb_pcb_flags) & kab->k_PCB_FULL_IRET) == 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_FRAME, 6);
    return PS5_EPLADDER_OK;
}

/* rung 6, child side, last step before the start function returns: the program group (kept until the PARENT releases it after the reap), p_sysent = the Linux vector, the first frame. */
static lkl_u32 c_user(void *td, void *proc)
{
    static const unsigned char wantRX[4] = { 5, 5, 5, 5 };
    void *lvec = (void *)(unsigned long)lkl_keep.linux64_vec, *ref, *pmap, *desc, *kva;
    lkl_u32 r, v;
    lkl_u64 pa, res0;
    unsigned i;
    int e;

    if ((v = vec_routed(lvec)) != 0) {
        LOG("r6: the Linux vector %p is not usable by a user process: check %u (1 vector 2 dispatcher 3 fetch 4 retval 5 sendsig 6 trap)\n", lvec, v);
        LOG("r6: CFI routes missing? the stage must PREPARE with routes for rung 6 (ps5_stage.c)\n");
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_VEC, v);
    }
    if (el.ph_end < EL_UVA + EL_G) {
        LOG("r6: the placeholder ends at %#llx, below the program group at %#llx\n", el.ph_end, EL_UVA);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_MAP_RANGE, 22);
    }
    pte_tag = "r6";
    ref = lki->vmspace_acquire_ref(proc);
    LOG("r6: vmspace_acquire_ref(proc %p) = %p (p_vmspace %p)\n", proc, ref, rdp(proc, kab->proc_p_vmspace));
    if (!kp(ref))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 22);
    if (ref != rdp(proc, kab->proc_p_vmspace)) {
        lki->vmspace_free(ref);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_REF, 1);
    }
    pmap = fld(ref, kab->vmspace_vm_pmap);
    res0 = resident(pmap);
    desc = lki->page_block_alloc(4, EL_G);
    LOG("r6: page_block_alloc(4 pages, align %llu) = %p; resident baseline=%llu\n", EL_G, desc, res0);
    if (!kp(desc)) {
        lki->vmspace_free(ref);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_PMAP_ALLOC, 12);
    }
    el.held_ref = ref;                          /* from here on the PARENT releases (after the reap): the group may be mapped and the child may run on it */
    el.held_desc = desc;
    el.held_resident0 = res0;
    e = ps5_mm_enter(pmap, EL_UVA, desc, 3 /* R|W: the program is written through the DMAP alias, then the group becomes RX */, 0);
    LOG("r6: ps5_mm_enter(va %#llx, RW) rc=%d resident=%llu\n", EL_UVA, e, resident(pmap));
    if (e != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_MAP, (lkl_u32)e);
    pa = rd64(desc, kab->vm_page_phys_addr);
    kva = ps5_mm_raw_get()->dmap(pa);
    if (!kp(kva))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_MAP, 14);
    for (i = 0; i < sizeof(el_prog); i++)
        *(volatile lkl_u8 *)fld(kva, i) = el_prog[i];
    for (i = 0; i < sizeof(el_prog); i++)
        if (rd8(kva, i) != el_prog[i])
            return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_MAP, 5);
    LOG("r6: program written through the DMAP alias %p (pa %#llx): %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", kva, pa, el_prog[0], el_prog[1], el_prog[2], el_prog[3], el_prog[4], el_prog[5],
        el_prog[6], el_prog[7], el_prog[8]);
    if ((r = pte_apply(pmap, "RX", 0xf, wantRX)) != 0 || (r = pte_check(pmap, 6, "RX", wantRX)) != 0)
        return r;
    /* p_sysent last among the steps that can fail cleanly: from here on a syscall of the child goes through the Linux vector (every slot is a routed thunk: checked above) */
    {
        void *lw = proc_lock_word(proc);

        lki->mtx_lock_flags_(lw, 0, "lkl", 0);
        *(void *volatile *)fld(proc, kab->proc_p_sysent) = lvec;
        lki->mtx_unlock_flags_(lw, 0, "lkl", 0);
    }
    LOG("r6: p_sysent = the Linux vector %p\n", lvec);
    if ((r = c_frame(td)) != 0)
        return r;
    return PS5_EPLADDER_OK;
}

/* rung 6, parent side, after the child's start function returned into user mode: let it run, count the dispatcher entries, SIGKILL it under the proc lock (the process lock must be held by the
 * caller of tdsignal: the adapter refuses otherwise).  Always kills, whatever the count says: a child must never be left spinning in user mode. */
static lkl_u32 r6_kill_and_judge(void *p2, void *td2)
{
    struct lkl_vec_stats s1;
    void *lw = proc_lock_word(p2);
    lkl_u32 waited;

    for (waited = 0; waited < EL_RUN_MS; waited += 20)
        (void)lkl_host_wait_ms(&el.done, 0, 20);
    lkl_vec_stats_get(&s1);
    el.r6_entries = s1.syscalls - el.stats0.syscalls;
    el.r6_no_task = s1.no_task - el.stats0.no_task;
    LOG("r6: after %u ms in user mode: dispatcher entries=%llu no_task=%llu; tdsignal(%p, SIGKILL) under the proc lock\n", (unsigned)EL_RUN_MS, el.r6_entries, el.r6_no_task, td2);
    lki->mtx_lock_flags_(lw, 0, "lkl", 0);
    lki->tdsignal(td2, EL_SIGKILL);
    lki->mtx_unlock_flags_(lw, 0, "lkl", 0);
    if (el.r6_entries < 2 || el.r6_no_task < 2)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_ENTRIES, (lkl_u32)el.r6_entries & 0xffff);
    return PS5_EPLADDER_OK;
}

/* rung 7 -------------------------------------------------------------------- */

static void put32(lkl_u8 *p, lkl_u32 v)
{
    p[0] = (lkl_u8)v;
    p[1] = (lkl_u8)(v >> 8);
    p[2] = (lkl_u8)(v >> 16);
    p[3] = (lkl_u8)(v >> 24);
}

static lkl_u32 get32(const lkl_u8 *p)
{
    return (lkl_u32)p[0] | (lkl_u32)p[1] << 8 | (lkl_u32)p[2] << 16 | (lkl_u32)p[3] << 24;
}

static lkl_u32 xsave_size(int xsave)
{
    lkl_u32 a, b, c, d;

#ifdef PS5_HOST_TEST
    if (ps5_epladder_host_xsize != 0)
        return ps5_epladder_host_xsize;
#endif
    if (!xsave)
        return 512;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0xd), "2"(0)); /* CPUID.(0xD,0).EBX: standard enabled-feature size */
    return b;
}

/* The default Linux image: FCW 0x37f, the given MXCSR, a pattern in xmm0..15 and (AVX) in the high halves of ymm0..15, xstate_bv = xbv, the rest zero. */
static void fpu_build(lkl_u8 *img, lkl_u32 size, lkl_u64 xbv, lkl_u32 mxcsr)
{
    unsigned i, j;

    lkl_zero(img, size);
    img[0] = 0x7f;
    img[1] = 0x03;
    put32(img + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF), mxcsr);
    for (i = 0; i < 16; i++)
        for (j = 0; j < 16; j++)
            img[160 + i * 16 + j] = (lkl_u8)(i * 16 + j + 1);
    put32(img + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE), (lkl_u32)xbv);
    put32(img + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) + 4, (lkl_u32)(xbv >> 32));
    if ((xbv & 4) && size >= 832)
        for (i = 0; i < 16; i++)
            for (j = 0; j < 16; j++)
                img[576 + i * 16 + j] = (lkl_u8)(0xa0 + i * 16 + j);
}

/* 0 = the save area S holds the image; else a code naming the first difference: 1 FCW, 2 FTW, 3 MXCSR, 4 xmm, 5 ymm high halves, 6 xstate_bv lacks a requested component */
static lkl_u32 fpu_diff(const lkl_u8 *s, const lkl_u8 *img, lkl_u32 size, lkl_u64 xbv, lkl_u32 mxcsr_expected)
{
    unsigned i;

    if (s[0] != img[0] || s[1] != img[1])
        return 1;
    if (s[4] != img[4])
        return 2;
    if (get32(s + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF)) != mxcsr_expected)
        return 3;
    for (i = 0; i < 256; i++)
        if (s[160 + i] != img[160 + i])
            return 4;
    if ((xbv & 4) && size >= 832)
        for (i = 0; i < 256; i++)
            if (s[576 + i] != img[576 + i])
                return 5;
    if (size > ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) && ((get32(s + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE)) & (lkl_u32)xbv) != (lkl_u32)xbv))
        return 6;
    return 0;
}

/* One set+get cycle.  zero_hdr: pass a zero xsave header (xstate_bv = 0).  Fills *s_out with the save area after fpugetregs. */
static int fpu_cycle(void *td, int xsave, lkl_u32 size, int zero_hdr, const char *what, lkl_u8 **s_out, int *set_rc, int *get_rc)
{
    void *pcb = rdp(td, kab->thread_td_pcb);
    lkl_u8 *s;

    *set_rc = lki->fpusetregs(td, fpu_img, xsave ? (char *)(zero_hdr ? zero_header : fpu_img + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE)) : NULL,
                              xsave ? (zero_hdr ? ps5_fw(PS5_FW_PS5_SIZE_FPU_HDR_SIZE) : size - ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE)) : 0);
    LOG("r7: %s: fpusetregs rc=%d%s\n", what, *set_rc, *set_rc == 0 ? "" : " (refused)");
    *get_rc = lki->fpugetregs(td);
    s = kp(pcb) ? (lkl_u8 *)rdp(pcb, kab->pcb_pcb_save) : NULL;
    LOG("r7: %s: fpugetregs rc=%#x (%#llx owned by the FPU, %#llx in the pcb); pcb_save=%p (pcb %p, +%#llx)\n", what, (unsigned)*get_rc,
        (unsigned long long)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_FPU), (unsigned long long)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_PCB), (void *)s, pcb,
        kp(s) && kp(pcb) ? (unsigned long long)(s - (lkl_u8 *)pcb) : 0ull);
    *s_out = s;
    return *get_rc == (int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_FPU) || *get_rc == (int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_PCB);
}

static lkl_u32 c_fpu(void *td)
{
    struct ps5_ad_fpu_info fi;
    lkl_u32 size, mask, rb, d;
    lkl_u64 xbv;
    lkl_u8 *s;
    int sr, gr;

    ps5_ad_fpu_info(&fi);
    size = xsave_size((int)fi.xsave);
    xbv = fi.xsave ? (fi.xcr0 & 7) : 0;
    mask = fi.mxcsr_mask;
    LOG("r7: kernel: xsave=%u xcr0=%#llx cpu_mxcsr_mask=%#x save_capacity=%u; the Linux image is %u bytes (xstate_bv %#llx)\n", (unsigned)fi.xsave, (unsigned long long)fi.xcr0, (unsigned)mask,
        (unsigned)fi.save_capacity, size, (unsigned long long)xbv);
    if (size < ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) || size > sizeof(fpu_img) || size > fi.save_capacity || ps5_fw(PS5_FW_PS5_SIZE_FPU_HDR_SIZE) > sizeof(zero_header) || mask == 0) {
        LOG("r7: image size %u does not fit the kernel's save area (%u bytes) or the MXCSR mask is 0\n", size, (unsigned)fi.save_capacity);
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_SIZE, size & 0xffff);
    }
    lkl_zero(zero_header, (lkl_u32)ps5_fw(PS5_FW_PS5_SIZE_FPU_HDR_SIZE));

    /* A: the default image (what xstate_set gets from a Linux 832-byte image) */
    fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));
    if (!fpu_cycle(td, (int)fi.xsave, size, 0, "default", &s, &sr, &gr))
        return fail(PS5_EPLADDER_RUNG, sr != 0 ? PS5_ELS_FPU_SET : PS5_ELS_FPU_GET, (lkl_u32)(sr != 0 ? sr : gr) & 0xffff);
    if (sr != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_SET, (lkl_u32)sr);
    if (!kp(s))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_GET, 14);
    d = fpu_diff(s, fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));
    LOG("r7: default: image read back %s (first difference code %u: 1 FCW 2 FTW 3 MXCSR 4 xmm 5 ymm 6 xstate_bv); FCW=%#x MXCSR=%#x xstate_bv=%#x\n", d == 0 ? "identical" : "DIFFERENT", d,
        (unsigned)(s[0] | s[1] << 8), get32(s + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF)), size > ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) ? get32(s + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE)) : 0);
    if (d != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_COMPARE, (1u << 8) | d);

    /* B: MXCSR with reserved bits 16 and 31: the adapter masks it (Sony's setter does not; an unmasked value is a #GP in XRSTOR) */
    fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) | 0x00010000u | 0x80000000u);
    if (!fpu_cycle(td, (int)fi.xsave, size, 0, "reserved-MXCSR", &s, &sr, &gr))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_MXCSR, (lkl_u32)(sr != 0 ? sr : gr) & 0xffff);
    if (sr != 0)
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_MXCSR, (lkl_u32)sr & 0xffff);
    if (!kp(s))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_GET, 14);
    rb = get32(s + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF));
    LOG("r7: reserved-MXCSR: set %#x, read back %#x, expected %#x (set & cpu_mxcsr_mask %#x)\n", (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) | 0x00010000u | 0x80000000u, rb, ((lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) | 0x00010000u | 0x80000000u) & mask, (unsigned)mask);
    if (rb != (((lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) | 0x00010000u | 0x80000000u) & mask))
        return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_MXCSR, 0x100 | (rb & 0xff));

    /* C: a zero xsave header (xstate_bv = 0), the 512-byte-image path of proc_xstate.c xstate_set: XRSTOR puts the components in the INIT state; reported, not judged beyond "accepted" */
    if (fi.xsave) {
        fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));
        if (!fpu_cycle(td, 1, size, 1, "zero-header", &s, &sr, &gr))
            return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_ZERO, (lkl_u32)(sr != 0 ? sr : gr) & 0xffff);
        if (sr != 0)
            return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_ZERO, (lkl_u32)sr & 0xffff);
        if (!kp(s))
            return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_GET, 14);
        LOG("r7: zero-header: read back FCW=%#x MXCSR=%#x xmm0[0..3]=%08x xstate_bv=%#x\n", (unsigned)(s[0] | s[1] << 8), get32(s + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF)), get32(s + 160),
            size > ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) ? get32(s + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE)) : 0);
        LOG("r7: zero-header: the legacy image %s the one passed (XRSTOR with xstate_bv 0 loads INIT state, docs/ps5_ad/fpu.md)\n", fpu_diff(s, fpu_img, size, 0, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT)) == 0 ? "equals" : "differs from");
        /* back to the default image: the thread leaves the ladder with an ordinary FPU state */
        fpu_build(fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT));
        if (!fpu_cycle(td, 1, size, 0, "restore-default", &s, &sr, &gr) || sr != 0 || !kp(s) || fpu_diff(s, fpu_img, size, xbv, (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT)) != 0)
            return fail(PS5_EPLADDER_RUNG, PS5_ELS_FPU_COMPARE, (2u << 8) | 1);
    }
    LOG("r7: round trips ok\n");
    return PS5_EPLADDER_OK;
}

/* the rung's steps, in order; the first failure ends the rung (the function that failed already cleaned up after itself) */
static lkl_u32 child_body(void *td)
{
    void *proc = rdp(td, kab->thread_td_proc);
    lkl_u32 r;

    LOG("child: rung %u level %u running on td=%p proc=%p pid=%d\n", el.rung, el.level, td, proc, pid_of(proc));
    if (el.level >= 2 && (r = c_exec(td, proc)) != 0)
        return r;
    if (el.level >= 3 && (r = c_placeholder(proc)) != 0)
        return r;
    if (el.level >= 4 && el.level != 6 && (r = c_pmap(proc)) != 0)
        return r;
    if (el.level >= 5 && (r = c_sig(td, proc)) != 0)
        return r;
    if (el.level == 6 && (r = c_user(td, proc)) != 0)
        return r;
    if (el.level >= 7 && (r = c_fpu(td)) != 0)
        return r;
    return PS5_EPLADDER_OK;
}

/* The child's first (and last) code: runs the rung, then exit1.  It NEVER returns, except rung 6 after a complete setup (the frame is built): any other thread that returned from here would leave the
 * kernel with no user context. */
static void child_start(void *arg)
{
    void *td = curthread();

    (void)arg;
    __atomic_store_n(&el.child_ran, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&el.child_ran);
    el.child_result = child_body(td);
    if (el.level == 6 && el.child_result == PS5_EPLADDER_OK) {
        /* the only rung whose child does not exit1: it returns from its start function, fork_exit's tail and the common return path (iretq: PCB_FULL_IRET) take it to the user program.  The parent kills it. */
        LOG("child: rung 6 ready; returning into user mode at %#llx\n", EL_UVA);
        __atomic_store_n(&el.child_done, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&el.child_done);
        return;
    }
    LOG("child: rung %u finished with result %08x; exit1\n", el.rung, el.child_result);
    __atomic_store_n(&el.child_done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&el.child_done);
    lki->exit1(td, 0, 0);               /* never returns: the process becomes a zombie of the kproc */
}

/* ---------------------------------------------------------------- parent side ---------------------------------------------------------------- */

static lkl_u32 runner_body(void *td)
{
    void *kproc = lkl_host_kproc(), *p2 = NULL, *td2, *ps, *cred;
    lkl_u64 frbuf[16];
    unsigned i;
    int err, rc = 1, zombie = 0;
    lkl_u32 waited, f;

    if (kproc == NULL || !kp(td) || rdp(td, kab->thread_td_proc) != kproc)
        return fail(PS5_EPLADDER_NOHOST, 1, 0);
    if (kab->sizeof_fork_req == 0 || kab->sizeof_fork_req > sizeof(frbuf))
        return fail(PS5_EPLADDER_FORK, 1, 22);
    for (i = 0; i < sizeof(frbuf) / sizeof(frbuf[0]); i++)
        frbuf[i] = 0;
    *(lkl_u32 *)fld(frbuf, kab->fork_req_fr_flags) = EL_RFPROC | EL_RFCFDG | EL_RFSTOPPED;
    *(lkl_u32 *)fld(frbuf, kab->fork_req_fr_pages) = 0;
    *(void **)fld(frbuf, kab->fork_req_fr_procp) = &p2;
    probe_kproc(kproc);
    probe_globals();
    /* exit1 reparents a child to the reaper when the parent's sigacts carry PS_NOCLDWAIT (1) | PS_CLDSIGIGN (4): clear them as do_fork does (console 2026-11-20, ps5_proctest.c) */
    ps = rdp(kproc, kab->proc_p_sigacts);
    {
        void *lw = (lkl_u8 *)ps + kab->sigacts_ps_mtx + kab->mtx_mtx_lock;

        lki->mtx_lock_flags_(lw, 0, "lkl", 0);
        f = rd32(ps, kab->sigacts_ps_flag);
        *(volatile lkl_u32 *)fld(ps, kab->sigacts_ps_flag) = f & ~(kab->k_PS_NOCLDWAIT | ps5_fw(PS5_FW_PS5_CONST_PS_CLDSIGIGN));
        lki->mtx_unlock_flags_(lw, 0, "lkl", 0);
        LOG("kproc sigacts flag %#x -> cleared\n", f);
    }
    err = lki->fork1(td, frbuf);
    LOG("fork1 rc=%d child proc=%p\n", err, p2);
    if (err != 0 || p2 == NULL)
        return fail(PS5_EPLADDER_FORK, 2, (lkl_u32)(err ? err : 22));
    el.p2 = p2;
    td2 = rdp(p2, kab->proc_p_threads);
    el.td2 = td2;
    el.pid = (int)(lkl_s32)rd32(p2, kab->proc_p_pid);
    LOG("child pid=%d thread=%p state=%u\n", el.pid, td2, kp(td2) ? rd32(td2, kab->thread_td_state) : 0xffffffffu);
    probe_proc("before-run child", p2);
    probe_thread("before-run child", td2);
    if (!kp(td2))
        return fail(PS5_EPLADDER_FORK, 2, 22);
    cred = rdp(td, kab->thread_td_ucred);
    err = lki->endpoint_cred_set(p2, td2, cred);
    LOG("endpoint_cred_set rc=%d\n", err);
    if (err != 0)
        return fail(PS5_EPLADDER_FORK, 3, (lkl_u32)err);
    if (el.level == 6)
        lkl_vec_stats_get(&el.stats0);              /* the dispatcher counters before the child can possibly run: the delta is this child's */
    lki->cpu_fork_kthread_handler(td2, child_start, NULL);
    lki->thread_lock_flags_(td2, 0, "lkl", 0);
    if (rd32(td2, kab->thread_td_state) == 0) {
        *(volatile lkl_u32 *)fld(td2, kab->thread_td_state) = kab->k_TDS_CAN_RUN;
        lki->sched_add(td2, EL_SRQ_BORING | (int)kab->k_SRQ_HOLDTD);
    }
    lki->mtx_unlock_spin_flags_((lkl_u8 *)rdp(td2, kab->thread_td_lock) + kab->mtx_mtx_lock, 0, "lkl", 0);
    LOG("child made runnable\n");
    for (waited = 0; waited < 3000 && !__atomic_load_n(&el.child_ran, __ATOMIC_SEQ_CST); waited += 10)
        (void)lkl_host_wait_ms(&el.child_ran, 0, 10);
    if (!__atomic_load_n(&el.child_ran, __ATOMIC_SEQ_CST))
        return fail(PS5_EPLADDER_CHILD, 1, 0);
    LOG("child ran\n");
    for (waited = 0; waited < 5000 && !__atomic_load_n(&el.child_done, __ATOMIC_SEQ_CST); waited += 10)
        (void)lkl_host_wait_ms(&el.child_done, 0, 10);
    if (!__atomic_load_n(&el.child_done, __ATOMIC_SEQ_CST))
        return fail(PS5_EPLADDER_CHILD, 2, 0);
    if (el.level == 6 && el.child_result == PS5_EPLADDER_OK)
        el.r6_result = r6_kill_and_judge(p2, td2);       /* the child is in user mode: SIGKILL it (always), the zombie wait below is the proof that it died */
    for (waited = 0; waited < 3000; waited += 20) {         /* exit1 is on its way: wait for the zombie state before the second probe */
        if (rd32(p2, EL_PROC_STATE) == EL_PROC_ZOMBIE) {
            zombie = 1;
            break;
        }
        (void)lkl_host_wait_ms(&el.done, 0, 20);              /* nobody wakes it: a 20 ms bounded pause */
    }
    if (zombie) {
        probe_proc("after-exit child", p2);
        probe_thread("after-exit child", td2);
    } else {
        LOG("child did not reach the zombie state within 3 s; reaping anyway\n");
    }
    if (el.level == 6 && el.child_result == PS5_EPLADDER_OK && !zombie) {
        LOG("r6: the child is still not a zombie %u ms after SIGKILL: it may be spinning in user mode; NOTHING is released (its group may still be mapped)\n", (unsigned)EL_KILL_MS);
        return fail(PS5_EPLADDER_CHILD, 4, 0);
    }
    for (waited = 0; waited < 3000; waited += 20) {
        int status = 0;

        rc = lki->kern_wait6(td, EL_P_PID, el.pid, &status, EL_WEXITED | EL_WNOHANG, NULL, NULL);
        if (rc == 0 && *(long *)fld(td, kab->thread_td_retval) == el.pid) {
            LOG("reaped pid %d status %#x after %u ms\n", el.pid, (unsigned)status, waited);
            if (el.level == 6 && el.child_result == PS5_EPLADDER_OK && el.r6_result == PS5_EPLADDER_OK && (status & 0x7f) != EL_SIGKILL) {
                LOG("r6: the child did not die of SIGKILL: wait status %#x\n", (unsigned)status);
                el.r6_result = fail(PS5_EPLADDER_RUNG, PS5_ELS_USER_STATUS, (lkl_u32)status & 0xffff);
            }
            if (el.after && el.held_ref != NULL) {
                const lkl_u32 rr = r4_release(el.level == 6 ? "r6" : "r41", el.held_ref, el.held_desc, el.held_resident0, PS5_ELS_REL_REMOVE, PS5_ELS_REL_RESIDENT);

                if (el.child_result != PS5_EPLADDER_OK)
                    return el.child_result;
                if (el.r6_result != PS5_EPLADDER_OK)
                    return el.r6_result;
                if (el.level == 6 && rr == PS5_EPLADDER_OK)
                    LOG("r6: user mode entered: dispatcher entries=%llu (no_task=%llu), killed, reaped\n", el.r6_entries, el.r6_no_task);
                return rr;
            }
            return el.child_result;
        }
        if (rc != 0) {
            LOG("kern_wait6 rc=%d\n", rc);
            return fail(PS5_EPLADDER_REAP, 1, (lkl_u32)rc);
        }
        (void)lkl_host_wait_ms(&el.done, 0, 20);
    }
    return fail(PS5_EPLADDER_CHILD, 3, 0);                  /* finished its rung but did not become a zombie in time */
}

static void runner(void *arg)
{
    (void)arg;
    el.result = runner_body(curthread());
    __atomic_store_n(&el.done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&el.done);
}

/* rung number -> cumulative level; 0 = not a rung of this ladder */
static unsigned rung_level(unsigned rung)
{
    switch (rung) {
    case 1: case 2: case 3: case 4: case 5: case 6: case 7:
        return rung;
    case 41:
        return 4;
    default:
        return 0;
    }
}

ps5_u32 ps5_epladder(void *td, unsigned rung)
{
    lkl_thread_t t;
    lkl_u32 waited;
    const unsigned level = rung_level(rung);

    (void)td;                                 /* the runner thread is the kproc's own: it takes curthread() itself, as ps5_proctest.c */

    if (level == 0) {
        LOG("rung %u is not implemented (known rungs: 1 2 3 4 5 6 7 41)\n", rung);
        return fail(PS5_EPLADDER_UNSUPPORTED, rung & 0xff, rung);
    }
    lkl_zero(&el, sizeof(el));
    pte_tag = "r4";
    el.rung = rung;
    el.level = level;
    el.after = rung == 41 || rung == 6;          /* the group is released by the PARENT after the reap */
    LOG("rung %u (level %u%s)\n", rung, level, el.after ? ", release after the reap" : "");
    if (!lkl_ld32(&lkl_keep.host_up) || lkl_core_host_ops.thread_create == NULL)
        return fail(PS5_EPLADDER_NOHOST, 0, 0);
    t = lkl_core_host_ops.thread_create(runner, NULL);
    if (!t)
        return fail(PS5_EPLADDER_THREAD, 1, 12);
    for (waited = 0; waited < 20000 && !__atomic_load_n(&el.done, __ATOMIC_SEQ_CST); waited += 50)
        (void)lkl_host_wait_ms(&el.done, 0, 50);
    if (!__atomic_load_n(&el.done, __ATOMIC_SEQ_CST))
        return fail(PS5_EPLADDER_THREAD, 2, 0);              /* the core thread is still inside a kernel call: HALT will refuse (EBUSY), FINI may be retried */
    (void)lkl_core_host_ops.thread_join(t);
    return el.result;
}
