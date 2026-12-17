/*
 * proc_start.c - lkl_endpoint_start: the first code a new endpoint PROCESS runs, in kernel mode (plan 3.1 step 3),
 * and the pieces shared with NEW_THREAD and exec: vmspace + placeholder, signal setup, publication.
 * Entered through fork_trampoline -> fork_exit -> cpu_fork_kthread_handler's function with (arg, trapframe), exactly
 * as start_init is; returning from it takes fork_exit through userret to user mode at the Linux RIP.
 */
#include "proc_internal.h"
#include "lkl_target.h"

void
proc_sig_dummy(int sig)
{
    (void)sig;                      /* never executed: sv_sendsig of the Linux vector delivers every signal */
}

#if LKL_CORE_TEST
static lkl_u32 last_start_failure;

int
proc_start_failed(unsigned stage, int error)
{
    __atomic_store_n(&last_start_failure, (stage << 16) | (unsigned)error,
                     __ATOMIC_RELAXED);
    proc_step_note(stage, error);
    return error;
}

lkl_u32
proc_start_failure(void)
{
    return __atomic_load_n(&last_start_failure, __ATOMIC_RELAXED);
}
#endif

/*
 * LKL_PROC_STEPS (default off, core/include/lkl_target.h): which step of a native endpoint / thread creation failed.  R39 and R43t refused creation with `core: umh endpoint failed err=12`
 * and the guest saw ENOMEM, but every failure of lkl_endpoint_create / proc_new_thread / proc_fork_child looks the same from outside (and the guest is told ENOMEM for ANY of them); this names
 * the step (creator-side allocations, fork1, kern_thr_alloc, the three parts of the child's vmspace, bind/attach/xstate/commit, a start refused by DEAD), its errno, and the process / stack /
 * kthread / thread counts at that moment, plus fork1's duration (a slow fork1 that then fails is a different story from an instant refusal).  Memory counters only: nothing here prints, and
 * the knob is read by constant-false inline wrappers, so a default build has no call and no state.  The periodic stats line (core/target/ps5 lkl_target_stats_line) calls lkl_proc_steps_line().
 */
static struct lkl_proc_steps psteps;
static lkl_u32 psteps_seq;                      /* seqlock of psteps.last: odd while a failure is being recorded */
static lkl_u64 psteps_lines;                    /* periodic dumps written (the first one says the knob is on) */

static const char *const pstep_name[LKL_PROC_STEP_MAX] = {
    "-", "vm", "signals", "regs", "bind", "attach", "xstate", "abi", "notifier", "commit", "inject", "fork1",
    "pr_alloc", "ep_alloc", "ep_sem", "ep_stack", "ep_ktask", "thr_alloc", "vm_exec", "vm_insert", "vm_proj", "start_dead", "frame", "fork_other",
};

void
proc_step_note_impl(unsigned step, int error)
{
    struct lkl_host_stats hs;
    lkl_u64 created = __atomic_load_n(&proc_g.st.threads_created, __ATOMIC_RELAXED), exited = __atomic_load_n(&proc_g.st.thread_exits, __ATOMIC_RELAXED);

    if (!LKL_TARGET_PROC_STEPS)
        return;                                                 /* also keeps lkl_host_stats out of a default build's link */
    if (step >= LKL_PROC_STEP_MAX)
        step = LKL_PROC_STEP_MAX - 1;
    __atomic_add_fetch(&psteps.fail[step], 1, __ATOMIC_RELAXED);
    __atomic_store_n(&psteps.last_err[step], error, __ATOMIC_RELAXED);
    lkl_host_stats(&hs);
    __atomic_add_fetch(&psteps_seq, 1, __ATOMIC_ACQ_REL);
    psteps.last.tsc = __builtin_ia32_rdtsc();
    psteps.last.step = step;
    psteps.last.err = (lkl_u32)error;
    psteps.last.live_proc = __atomic_load_n(&proc_g.nlive, __ATOMIC_RELAXED);
    psteps.last.live_stacks = hs.ntask_stack;
    psteps.last.nkthread = hs.nkthread;
    psteps.last.nobject = hs.nobject;
    psteps.last.threads = created > exited ? (lkl_u32)(created - exited) : 0;
    __atomic_add_fetch(&psteps_seq, 1, __ATOMIC_RELEASE);
}

void
proc_step_asked_impl(int is_thread)
{
    __atomic_add_fetch(is_thread ? &psteps.asked_thread : &psteps.asked_proc, 1, __ATOMIC_RELAXED);
}

static void
pstep_max(lkl_u64 *slot, lkl_u64 v)
{
    lkl_u64 cur = __atomic_load_n(slot, __ATOMIC_RELAXED);

    while (v > cur && !__atomic_compare_exchange_n(slot, &cur, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

void
proc_step_fork1_impl(lkl_u64 t0, int error)
{
    lkl_u64 d = __builtin_ia32_rdtsc() - t0;

    __atomic_add_fetch(&psteps.fork1_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&psteps.fork1_cycles, d, __ATOMIC_RELAXED);
    pstep_max(&psteps.fork1_max, d);
    if (error != 0)
        pstep_max(&psteps.fork1_fail_max, d);
}

void
lkl_proc_steps_get(struct lkl_proc_steps *out)
{
    const lkl_u64 *src = (const lkl_u64 *)&psteps;
    lkl_u64 *dst = (lkl_u64 *)out;
    unsigned i, tries;

    for (i = 0; i < sizeof(*out) / sizeof(lkl_u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
    for (tries = 0; tries < 4; tries++) {                       /* `last` is several words: retry while a failure is being recorded */
        lkl_u32 s0 = __atomic_load_n(&psteps_seq, __ATOMIC_ACQUIRE);

        out->last = psteps.last;
        if ((s0 & 1) == 0 && s0 == __atomic_load_n(&psteps_seq, __ATOMIC_ACQUIRE))
            break;
    }
}

static lkl_u32
pstep_str(char *p, const char *s)
{
    lkl_u32 n = 0;

    while (s[n] != '\0') {
        p[n] = s[n];
        n++;
    }
    return n;
}

static lkl_u32
pstep_num(char *p, lkl_u64 v)
{
    char t[24];
    lkl_u32 n = 0, i;

    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    for (i = 0; i < n; i++)
        p[i] = t[n - 1 - i];
    return n;
}

static lkl_u32
pstep_kv(char *p, const char *k, lkl_u64 v)
{
    lkl_u32 n = pstep_str(p, k);

    return n + pstep_num(p + n, v);
}

void
lkl_proc_steps_line(void)
{
    struct lkl_proc_steps s;
    char m[200];
    lkl_u32 n, i, total = 0;
    const lkl_u64 cyc_us = 1599;                                /* TSC cycles per microsecond (the PS5's 1.599 GHz TSC, as every other dump of this core) */

    if (!LKL_TARGET_PROC_STEPS)
        return;
    lkl_proc_steps_get(&s);
    for (i = 0; i < LKL_PROC_STEP_MAX; i++)
        total += (lkl_u32)s.fail[i];
    n = pstep_str(m, "ps5: stats: proc-steps asked");
    n += pstep_kv(m + n, " proc=", s.asked_proc);
    n += pstep_kv(m + n, " thread=", s.asked_thread);
    n += pstep_kv(m + n, " fork1_n=", s.fork1_n);
    n += pstep_kv(m + n, " avg_us=", s.fork1_n != 0 ? s.fork1_cycles / s.fork1_n / cyc_us : 0);
    n += pstep_kv(m + n, " max_us=", s.fork1_max / cyc_us);
    n += pstep_kv(m + n, " failmax_us=", s.fork1_fail_max / cyc_us);
    n += pstep_kv(m + n, " fails=", total);
    m[n++] = '\n';
    lkl_host_log_write(m, (int)n);
    psteps_lines++;
    if (total == 0)
        return;
    n = pstep_str(m, "ps5: stats: proc-steps fail");
    for (i = 1; i < LKL_PROC_STEP_MAX; i++) {
        if (s.fail[i] == 0)
            continue;
        if (n > 150) {                                          /* a line stays under the ring's 199 characters */
            m[n++] = '\n';
            lkl_host_log_write(m, (int)n);
            n = pstep_str(m, "ps5: stats: proc-steps fail");
        }
        m[n++] = ' ';
        n += pstep_str(m + n, pstep_name[i]);
        n += pstep_kv(m + n, "=", s.fail[i]);
        n += pstep_kv(m + n, "/err", (lkl_u32)s.last_err[i]);
    }
    m[n++] = '\n';
    lkl_host_log_write(m, (int)n);
    n = pstep_str(m, "ps5: stats: proc-steps last");
    n += pstep_str(m + n, " step=");
    n += pstep_str(m + n, pstep_name[s.last.step < LKL_PROC_STEP_MAX ? s.last.step : 0]);
    n += pstep_kv(m + n, " err=", s.last.err);
    n += pstep_kv(m + n, " procs=", s.last.live_proc);
    n += pstep_kv(m + n, " stacks=", s.last.live_stacks);
    n += pstep_kv(m + n, " threads=", s.last.threads);
    n += pstep_kv(m + n, " kthreads=", s.last.nkthread);
    n += pstep_kv(m + n, " objects=", s.last.nobject);
    n += pstep_kv(m + n, " tsc=", s.last.tsc);
    m[n++] = '\n';
    lkl_host_log_write(m, (int)n);
}

/* First trapframe: every field set, nothing inherited from the creating thread's frame. */
int
proc_frame_init(struct lkl_endpoint *ep, void *td)
{
    void *tf = TD_FRAME(td), *pcb = TD_PCB(td);
    u8 *b = tf;
    unsigned i;
    int abi = lkl_ext_user_ia32_task(ep->handle);

    if (abi < 0)
        return proc_start_failed(PS_ABI, -abi);
    ep->kt.ia32_process = (u32)abi;     /* first publication needs the target ABI before any user instruction */
    for (i = 0; i < VK->sizeof_trapframe; i++)
        b[i] = 0;
    TF64(tf, tf_cs) = VK->k_UCODESEL;
    TF64(tf, tf_ss) = VK->k_UDATASEL;
    FLD16(tf, VK->trapframe_tf_ds) = (u16)VK->k_UDATASEL;
    FLD16(tf, VK->trapframe_tf_es) = (u16)VK->k_UDATASEL;
    FLD32(tf, VK->trapframe_tf_flags) = VK->k_TF_HASSEGS;
    if (lkl_vec_regs_to_tf(tf, pcb, &ep->regs, ep->kt.ia32_process) != 0)
        return proc_start_failed(PS_REGS, LKL_EINVAL);
    return 0;
}

/* Fork1 inherits the kproc's caught dispositions. Prepare them once, but leave
 * the kproc's SIGCHLD disposition alone: it is the parent of every endpoint.
 * Each child catches SIGCHLD itself, so postsig reaches sv_sendsig for all
 * catchable signals without generating pending SIGCHLD on the kproc. */
int
proc_catch_signals(void *td, int child_only)
{
    u64 act[8];
    unsigned i;
    int sig, err;

    if (VK->sizeof_sigaction == 0 || VK->sizeof_sigaction > sizeof(act))
        return LKL_EINVAL;
    for (i = 0; i < sizeof(act) / sizeof(act[0]); i++)
        act[i] = 0;
    FLDPTR(act, VK->sigaction_sa_handler) = (void *)&proc_sig_dummy;
    FLD32(act, VK->sigaction_sa_flags) = VK->k_SA_NODEFER;
    if (child_only)
        return VI->kern_sigaction(td, P_SIGCHLD, act, NULL, 0);
    for (sig = 1; sig <= P_SIGRTMAX; sig++) {
        if (sig == P_SIGKILL || sig == P_SIGSTOP || sig == P_SIGCHLD)
            continue;
        err = VI->kern_sigaction(td, sig, act, NULL, 0);
        if (err != 0)
            return err;
    }
    return 0;
}

#if LKL_NATIVE_VM_RETRY
/*
 * Sony's vmspaces and the GPU-IOMMU PASID table (core/target/ps5/ps5_pasid.h, docs/ps5_p3/endpoint_readiness.md 5.1).  Both Sony functions that make a vmspace, vmspace_fork (the fork1 child's
 * copy) and vmspace_exec, bind it to one of 192 PASIDs, and with none free they free the vmspace WITHOUT pmap_release and answer ENOMEM: the PML4 page pmap_pinit took from Sony's page-table pool
 * is lost for good each time.  The 2026-12-17 crash was ~500 guest forks a second against that table: the old retry loop called vmspace_exec up to 11 times per process, ~2800 failed calls lost
 * ~2800 pool pages (pt 3495 -> 698 while `vmspace_retry` went 0 -> ~2800), the pool ran empty and Sony's kernel panicked.  A guest process never uses the GPU, so it needs no PASID at all:
 *   - the PASID of every vmspace this layer makes is given back at once (the fork copy right after fork1, the exec'd vmspace right after vmspace_exec): a guest process holds none in steady state;
 *   - before each call into Sony's creation (fork1, vmspace_exec) the PASID table itself is read: none free -> wait (Sony's own processes may release one) and otherwise fail with ENOMEM, the
 *     call is not made;
 *   - a vmspace_exec that still answers ENOMEM (a race with another PASID user) is never retried: the guest's fork() fails, one page is lost, not one per retry.
 */
/* 0 = a PASID is free (or the table cannot be read: not the PS5, or a layout that was not recognised); ENOMEM = none after a bounded wait (the retry loop's pauses, ~2 s). */
int
proc_pasid_wait(void)
{
#ifndef PROC_TEST_PASID_MUTANT              /* host-test mutant (core/proc/test/run.sh --pasid-mutant): the old behaviour, no precheck */
    for (unsigned delay = 1;; delay <<= 1) {
        if (lkl_target_pasid_free == NULL || lkl_target_pasid_free() != 0)
            return 0;
        if (delay > 1024 || __atomic_load_n(&proc_g.stopping, __ATOMIC_ACQUIRE) || lkl_host_is_dead()) {
            PST(vmspace_retry_failed);
            return LKL_ENOMEM;
        }
        PST(vmspace_pasid_waits);
        PST(vmspace_retries);
        proc_native_vm_retry_pause(delay);
    }
#else
    return 0;
#endif
}

/* Give the PASID of `vm` back (0 or already given back: nothing). */
void
proc_pasid_drop(void *vm)
{
#ifndef PROC_TEST_PASID_MUTANT
    if (vm != NULL && lkl_target_vmspace_pasid_drop != NULL && lkl_target_vmspace_pasid_drop(vm) != 0)
        PST(vmspace_pasid_dropped);
#else
    (void)vm;
#endif
}
#endif

/* A fresh, empty vmspace (the fork copy / the old image is dropped), the placeholder entry that makes vm_fault FAIL (an
 * object-less entry with protection NONE and max protection NONE: KERN_PROTECTION_FAILURE -> EFAULT/SIGSEGV; NOT MAP_NOFAULT, whose
 * faults panic in vm_fault_lookup: docs/KERNEL_LKL_KPI.md deviation 'placeholder entry')
 * for the whole Linux range (only Linux decides mappings, plan 4.1), and the projector object for it. */
int
proc_new_vmspace(struct lkl_eproc *pr, void *proc, struct lkl_vmproj **vp_out)
{
    void *vec = FLDPTR(proc, VK->proc_p_sysent);
    u64 minuser = FLD64(vec, VK->sysentvec_sv_minuser);
    u64 maxuser = FLD64(vec, VK->sysentvec_sv_maxuser);
    /* The placeholder's bounds are multiples of the native pmap granule: the kernel's own vmspace destruction (vmspace_free -> vm_map_remove) hands the ENTRY bounds to pmap_remove, which on the
     * PS5 walks 16 KiB groups and has no bound but `cursor == end` (docs/ps5_p3/endpoint_readiness.md F2).  FreeBSD: the granule is 4 KiB and these are the old 0x1000 / TASK_SIZE values. */
    u64 end = (LKL_VEC_TASK_SIZE + LKL_TARGET_PMAP_GRANULE - 1) & ~((u64)LKL_TARGET_PMAP_GRANULE - 1);
    const u64 ph_start = LKL_TARGET_PMAP_GRANULE;
    void *vmspace, *map, *oldvm = FLDPTR(proc, VK->proc_p_vmspace);
    int err;

    if (end > maxuser)
        end = maxuser & ~((u64)LKL_TARGET_PMAP_GRANULE - 1);
#if LKL_NATIVE_VM_RETRY
#ifdef PROC_TEST_PASID_MUTANT
    for (unsigned delay = 1;; delay <<= 1) {                    /* the old loop: every retry is a call that loses a page */
        err = VI->vmspace_exec(proc, minuser, maxuser);
        if (err != LKL_ENOMEM)
            break;
        PST(vmspace_leaked);
        if (delay > 1024 || __atomic_load_n(&proc_g.stopping, __ATOMIC_ACQUIRE) || lkl_host_is_dead()) {
            PST(vmspace_retry_failed);
            break;
        }
        PST(vmspace_retries);
        proc_native_vm_retry_pause(delay);
    }
#else
    err = proc_pasid_wait();
    if (err == 0) {
        err = VI->vmspace_exec(proc, minuser, maxuser);         /* one call, never repeated */
        if (err == LKL_ENOMEM)
            PST(vmspace_leaked);
    }
#endif
#else
    err = VI->vmspace_exec(proc, minuser, maxuser);
#endif
    if (err != 0) {
        proc_step_note(PS_VM_EXEC, err);
        return err;
    }
    /* What exec_cleanup() does after kern_execve: vmspace_exec marks the calling thread TDP_EXECVMSPC (a second vmspace_exec by
     * the same thread, i.e. the first in-place exec of an endpoint, trips the INVARIANTS KASSERT "vmspace_exec recursed") and
     * leaves the old vmspace to the caller, who must drop its process reference (it leaked before). */
    if (proc == TD_PROC(vec_curthread()))
        FLD32(vec_curthread(), VK->thread_td_pflags) &= ~(u32)VK->k_TDP_EXECVMSPC;
    VI->vmspace_free(oldvm);
    vmspace = FLDPTR(proc, VK->proc_p_vmspace);
    proc_pasid_drop(vmspace);                                   /* the exec'd vmspace needs no PASID either */
    map = (u8 *)vmspace + VK->vmspace_vm_map;
    VI->vm_map_lock_(map, "lkl", 0);
    err = VI->vm_map_insert(map, NULL, 0, ph_start, end, 0 /* VM_PROT_NONE */, 0 /* max VM_PROT_NONE */, 0 /* NOT MAP_NOFAULT */);
    VI->vm_map_unlock_(map, "lkl", 0);
    if (err != 0) {
        proc_step_note(PS_VM_INSERT, err);
        return LKL_EINVAL;
    }
    pr->ph_start = ph_start;
    pr->ph_end = end;
    pr->vmspace_id = (u64)(unsigned long)vmspace;
    *vp_out = lkl_mm_vmproj_create(proc);
    if (*vp_out == NULL)
        proc_step_note(PS_VM_PROJ, LKL_ENOMEM);
    return *vp_out == NULL ? LKL_ENOMEM : 0;
}

/* pmap_resident_count() counts page-table pages too: a pmap with nothing mapped already reports its top-level table page
 * (amd64 pmap_pinit: pmap_pt_page_count_pinit(pmap, 1); one more with PTI).  The plan's "empty pmap before the first fault"
 * is therefore measured against the baseline of a fresh vmspace: the first attach (PID 1's, nothing of ours mapped yet)
 * defines it, every later vmspace reports only the excess (a page mapped before the first entry would show as >= 1). */
void
proc_note_attached(struct lkl_eproc *pr, struct lkl_vmproj *vp)
{
    lkl_u64 r = lkl_mm_vmproj_resident(vp);

    proc_lock();
    if (!proc_g.pmap_base_set) {
        proc_g.pmap_base = r;
        proc_g.pmap_base_set = 1;
    }
    pr->initial_resident = r > proc_g.pmap_base ? r - proc_g.pmap_base : 0;
    proc_unlock();
}

/* Bind the task to this thread and publish it (plan 3.1 step 3). */
int
proc_publish(struct lkl_endpoint *ep, struct lkl_vmproj *vp, int *bound)
{
    int err;

    err = lkl_external_task_bind(ep->handle);
    if (err < 0)
        return proc_start_failed(PS_BIND, -err);
    *bound = 1;
    err = lkl_ext_user_attach_vmspace(ep->handle, vp);
    if (err < 0)
        return proc_start_failed(PS_ATTACH, -err);
    if (!ep->is_thread)
        proc_note_attached(ep->pr, vp);
    /* register_xstate_ops is CPU-lease-held; it installs the default/clone/exec image through ops->set before publishing. */
    err = lkl_cpu_get();
    if (err >= 0) {
        err = lkl_ext_user_register_xstate_ops(ep->handle, &proc_xstate_ops, &ep->kt.native);
        lkl_cpu_put();
    }
    if (err < 0)
        return proc_start_failed(PS_XSTATE, -err);
    if (PROC_INJECT(ep->is_thread ? PI_THREAD_PUBLISH : PI_PROC_PUBLISH))
        return proc_start_failed(PS_INJECT, LKL_ENOMEM);
    err = lkl_external_task_set_signal_notifier(ep->handle, proc_kick_notifier, ep);
    if (err < 0)
        return proc_start_failed(PS_NOTIFIER, -err);
    err = lkl_ext_user_lifecycle_started(ep->owner, ep->action);
    if (err < 0)
        (void)lkl_external_task_set_signal_notifier(ep->handle, NULL, NULL);
    return err < 0 ? proc_start_failed(PS_COMMIT, -err) : 0;
}

static int
ep_start(struct lkl_endpoint *ep, void *td, void *proc, int *bound)
{
    struct lkl_vmproj *vp = NULL;
    unsigned i;
    int err;

    err = proc_new_vmspace(ep->pr, proc, &vp);
    if (err != 0)
        return proc_start_failed(PS_VM, err);
    ep->pr->vp = vp;
    err = proc_catch_signals(td, 1);
    if (err != 0)
        return proc_start_failed(PS_SIGNALS, err);
    /* The first trapframe cannot fail after the commit: once lkl_ext_user_lifecycle_started() made the child LIVE, a failure here could not be rolled back
     * (lkl_external_task_rollback wants PREPARED) and the Linux task would leak.  It depends on nothing the publication creates. */
    err = proc_frame_init(ep, td);
    if (err != 0) {
        proc_step_note(PS_FRAME, err);
        return err;
    }
    proc_plock(proc);
    for (i = 0; i < 16; i += 4)
        FLD32(td, VK->thread_td_sigmask + i) = 0;           /* sigset_t = 4 x u32 */
    {
        u8 *comm = (u8 *)proc + VK->proc_p_comm;

        for (i = 0; i < 19 && ep->comm[i] != '\0'; i++)
            comm[i] = (u8)ep->comm[i];
        comm[i] = 0;
        for (i = 0; i < 19 && comm[i] != 0; i++)
            ep->pr->comm[i] = (char)comm[i];
        ep->pr->comm[i] = '\0';
    }
    proc_punlock(proc);
    return proc_publish(ep, vp, bound);
}

struct start_run {
    struct lkl_endpoint *ep;
    void *td, *proc;
    int bound, err;
};

static void
start_body(void *arg)
{
    struct start_run *r = arg;

    r->err = ep_start(r->ep, r->td, r->proc, &r->bound);
}

void
lkl_endpoint_start(void *arg, void *frame)
{
    struct lkl_endpoint *ep = arg;
    void *td = vec_curthread();
    void *proc = TD_PROC(td);
    struct lkl_host_entry fe;
    struct start_run run;
    int bound, err;

    (void)frame;
    if (!__atomic_load_n(&ep->pr->forked, __ATOMIC_ACQUIRE)) {          /* do_fork makes the child runnable only after forked = 1: seeing 0 here is an ordering bug, name it */
        static const char m[] = "core: endpoint started before pr->forked was set\n";

        lkl_host_log_write(m, (int)sizeof(m) - 1);
    }
    if (!__atomic_load_n(&ep->pr->runnable_set, __ATOMIC_ACQUIRE)) {    /* the only start site stores the marker before sched_add: 0 means something else ran this thread first */
        static const char m[] = "core: endpoint ran before do_fork made it runnable\n";

        lkl_host_log_write(m, (int)sizeof(m) - 1);
    }
#if LKL_CORE_TEST
    /* Test blobs only (LKL_CORE_TEST=1; never in a production blob): an endpoint whose Linux comm is "slowbind" starts 300 ms late, which holds
     * the guest fork child in TASK_NEW (cloned in Linux, not yet bound) for that long - the deterministic window of the v13 K6 DEAD
     * (cgroup moves of a TASK_NEW child + removal of its old group before the first bind; fixtures/cg_burst.c). */
    if (ep->comm[0] == 's' && ep->comm[1] == 'l' && ep->comm[2] == 'o' && ep->comm[3] == 'w' && ep->comm[4] == 'b' && ep->comm[5] == 'i' &&
        ep->comm[6] == 'n' && ep->comm[7] == 'd' && ep->comm[8] == '\0' && !ep->is_thread)
        VI->pause_sbt("lklslow", 10 * PROC_SBT_10MS * 3, 0, 0);
#endif
    /* The start sequence calls into Linux (bind, attach, xstate, notifier): a thread unwound by DEAD with no entry frame has
     * nowhere to go and parks for good (host_dead_unwind), so it never exits and the process is never reaped. */
    run.ep = ep; run.td = td; run.proc = proc; run.bound = 0; run.err = 0;
#ifdef LKL_SMP
    if (lkl_host_endpoint_current(&ep->kt.current) != 0)
        run.err = LKL_ENOMEM;
    else
#endif
    if (lkl_host_entry_run(&fe, start_body, &run) != LKL_HOST_ENTRY_NORMAL) {
        run.err = LKL_ENXIO;                                /* DEAD: fail the start without touching Linux again */
        proc_step_note(PS_START_DEAD, LKL_ENXIO);
        run.bound = 0;
    }
    lkl_vec_pri_end(&ep->kt);                               /* the bind wait inside the body may have lent the thread a priority (LKL_PRI_CEILING): never return to user mode lent */
    bound = run.bound;
    err = run.err;
    if (err == 0) {
        __atomic_store_n(&ep->state, EP_RUNNING, __ATOMIC_RELEASE);
        PST(endpoints_started);
        ep->error = 0;
        PHOST->sem_up(ep->done);                            /* the creator may continue; we return to user mode */
        return;
    }
    /* Failed: the Linux task is still intact and unbound for the creator to retire. */
    if (bound)
        (void)lkl_external_task_unbind(ep->handle);
#ifndef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    proc_ep_unlink(ep);                                     /* before exit1: the reaper must not see it as abandoned */
    ep->error = err;
    __atomic_store_n(&ep->state, EP_FAILED, __ATOMIC_RELEASE);
    PST(endpoints_failed);
    lkl_host_thread_forget();
#ifdef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    PHOST->sem_up(ep->done);
    VI->exit1(td, 0, 0);                                    /* zombie for the reaper; ep freed there */
}
