#ifndef PS5_IFACE_LAYOUT_PROC_THREAD_H
#define PS5_IFACE_LAYOUT_PROC_THREAD_H

/* Generated from per-case typed supporting_bindings (10.60). */
#define PS5_PROC_TD_PROC (PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET)
#define PS5_PROC_PID (PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET)
#define PS5_PROC_TD_FRAME (PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET)
#define PS5_PROC_FRAME_SIZE (PS5_BINDING_KABI_SIZE_TRAPFRAME_VALUE)
#define PS5_PROC_TD_KSTACK (PS5_BINDING_KABI_OFFSET_THREAD_TD_KSTACK_FIELD_OFFSET)
#define PS5_PROC_TD_PAGES (PS5_BINDING_KABI_OFFSET_THREAD_TD_KSTACK_PAGES_FIELD_OFFSET)
#define PS5_PROC_TD_PCB (PS5_BINDING_KABI_OFFSET_THREAD_TD_PCB_FIELD_OFFSET)
#define PS5_PROC_P_UCRED (PS5_BINDING_KABI_OFFSET_PROC_P_UCRED_FIELD_OFFSET)
#define PS5_PROC_TD_UCRED (PS5_BINDING_KABI_OFFSET_THREAD_TD_UCRED_FIELD_OFFSET)
#define PS5_PROC_TD_ONCPU (PS5_BINDING_KABI_OFFSET_THREAD_TD_ONCPU_FIELD_OFFSET)
#define PS5_PROC_PC_CPUID (PS5_BINDING_KABI_OFFSET_PCPU_PC_CPUID_FIELD_OFFSET)
#define PS5_PROC_P_SIGACTS (PS5_CASE_PROC_P_SIGACTS_FIELD_OFFSET)
#define PS5_PROC_SIGACTS_MTX (PS5_BINDING_KABI_OFFSET_SIGACTS_PS_MTX_FIELD_OFFSET)
#define PS5_PROC_CRITICAL_ENTER (PS5_BINDING_KIMPORTS_CRITICAL_ENTER_TEXT_OFFSET)
#define PS5_PROC_CRITICAL_EXIT (PS5_BINDING_KIMPORTS_CRITICAL_EXIT_TEXT_OFFSET)
#define PS5_PROC_MTX_LOCK (PS5_BINDING_KIMPORTS_MTX_LOCK_FLAGS_TEXT_OFFSET)
#define PS5_PROC_MTX_UNLOCK (PS5_BINDING_KIMPORTS_MTX_UNLOCK_FLAGS_TEXT_OFFSET)
#define PS5_PROC_P_MTX_WORD (PS5_BINDING_KABI_OFFSET_PROC_P_MTX_FIELD_OFFSET + PS5_BINDING_KABI_OFFSET_MTX_MTX_LOCK_FIELD_OFFSET)
#define PS5_PROC_P_THREADS (PS5_BINDING_KABI_OFFSET_PROC_P_THREADS_FIELD_OFFSET)
#define PS5_PROC_P_NUMTHREADS (PS5_BINDING_KABI_OFFSET_PROC_P_NUMTHREADS_FIELD_OFFSET)
#define PS5_PROC_TD_NEXT (PS5_BINDING_HELPERS_THREAD_TD_PLIST_NEXT_FIELD_OFFSET)
#define PS5_PROC_TD_PREV (PS5_BINDING_HELPERS_THREAD_TD_PLIST_PREV_FIELD_OFFSET)
#define PS5_PROC_VM_ACQUIRE (PS5_BINDING_KIMPORTS_VMSPACE_ACQUIRE_REF_TEXT_OFFSET)
#define PS5_PROC_VM_FREE (PS5_BINDING_KIMPORTS_VMSPACE_FREE_TEXT_OFFSET)
typedef void (*ps5_proc_critical_fn)(void);
typedef void (*ps5_proc_mutex_fn)(volatile uintptr_t *, int, const char *, int);
struct proc;
struct vmspace;
typedef struct vmspace *(*ps5_proc_vm_acquire_fn)(struct proc *);
typedef void (*ps5_proc_vm_free_fn)(struct vmspace *);

static uintptr_t ps5_proc_current_thread(void)
{
    uintptr_t value;
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(value) :
                     "r"(PS5_BINDING_KABI_OFFSET_PCPU_PC_CURTHREAD_FIELD_OFFSET));
    return value;
}

static uintptr_t ps5_proc_stack_pointer(void)
{
    uintptr_t value;
    __asm__ volatile("movq %%rsp, %0" : "=r"(value));
    return value;
}

static uint64_t ps5_proc_u64(uintptr_t object, unsigned offset)
{
    return *(const volatile uint64_t *)(object + offset);
}

static uint32_t ps5_proc_u32(uintptr_t object, unsigned offset)
{
    return *(const volatile uint32_t *)(object + offset);
}

static int ps5_proc_thread_valid(struct iface_checks *checks, void *td)
{
    return iface_check(checks, kernel_object((uintptr_t)td) &&
        ps5_proc_current_thread() == (uintptr_t)td,
        "syscall thread is not GS current thread");
}

static uintptr_t ps5_proc_current_proc(struct iface_checks *checks, void *td,
                                     const uint64_t uap[6])
{
    uintptr_t proc = ps5_proc_u64((uintptr_t)td, PS5_PROC_TD_PROC);
    if (!iface_check(checks, kernel_object(proc), "current proc is invalid"))
        return 0;
    if (!iface_check(checks, uap[4] != 0 && uap[4] <= 0x7fffffff &&
        ps5_proc_u32(proc, PS5_PROC_PID) == uap[4],
        "current proc differs from user getpid"))
        return 0;
    return proc;
}


static int ps5_proc_stack(struct iface_checks *checks, void *td,
                          unsigned stack_offset, unsigned pages_offset,
                          unsigned pcb_offset)
{
    uintptr_t stack = ps5_proc_u64((uintptr_t)td, stack_offset);
    uint32_t pages = ps5_proc_u32((uintptr_t)td, pages_offset);
    uintptr_t pcb = ps5_proc_u64((uintptr_t)td, pcb_offset);
    uintptr_t frame = ps5_proc_u64((uintptr_t)td, PS5_PROC_TD_FRAME);
    uintptr_t sp = ps5_proc_stack_pointer(), high;
    if (!iface_check(checks, kernel_object(stack) &&
        (stack & (PS5_BINDING_LOADER_PAGE_SIZE_VALUE - 1)) == 0 &&
        pages > 0 && pages <= 64 &&
        stack <= UINTPTR_MAX - (uintptr_t)pages * PS5_BINDING_LOADER_PAGE_SIZE_VALUE,
        "kernel stack allocation is invalid"))
        return 0;
    high = stack + (uintptr_t)pages * PS5_BINDING_LOADER_PAGE_SIZE_VALUE;
    return iface_check(checks, sp >= stack && sp < high &&
        kernel_object(pcb) && (pcb & 63) == 0 && pcb >= stack &&
        pcb <= high - (PS5_BINDING_KABI_OFFSET_PCB_PCB_ONFAULT_FIELD_OFFSET +
                       sizeof(uint64_t)) && kernel_object(frame) && frame >= stack &&
        frame <= high - PS5_PROC_FRAME_SIZE && frame + PS5_PROC_FRAME_SIZE <= pcb,
        "live RSP, syscall frame and PCB do not belong to this kernel stack");
}

/* D_sync.md:35: object metadata precedes mtx_lock by 0x18. No lock
 * acquisition, external owner dereference, or lock-name dereference occurs. */
static int ps5_proc_mutex(struct iface_checks *checks, uintptr_t object)
{
    uintptr_t name = ps5_proc_u64(object,
        PS5_BINDING_KABI_OFFSET_MTX_LOCK_OBJECT_FIELD_OFFSET +
        PS5_BINDING_HELPERS_LOCK_OBJECT_LO_NAME_FIELD_OFFSET);
    uint32_t flags = ps5_proc_u32(object,
        PS5_BINDING_KABI_OFFSET_MTX_LOCK_OBJECT_FIELD_OFFSET +
        PS5_BINDING_HELPERS_LOCK_OBJECT_LO_FLAGS_FIELD_OFFSET);
    uintptr_t owner = ps5_proc_u64(object, PS5_BINDING_KABI_OFFSET_MTX_MTX_LOCK_FIELD_OFFSET);
    return iface_check(checks, kernel_object(name & ~(uintptr_t)7) && (flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) != 0 &&
        (owner == 4 || kernel_object(owner & ~(uintptr_t)7)),
        "live mutex lacks initialized metadata or a valid owner/unowned cookie");
}

static void ps5_proc_cpu(struct iface_checks *checks, void *td,
                         unsigned pcpu_offset, unsigned oncpu_offset,
                         ps5_proc_critical_fn enter, ps5_proc_critical_fn leave)
{
    uint32_t observed, expected;
    uintptr_t current;
    enter();
    __asm__ volatile("movl %%gs:(%1), %0" : "=r"(observed) :
                     "r"((uintptr_t)pcpu_offset) : "memory");
    expected = ps5_proc_u32((uintptr_t)td, oncpu_offset);
    current = ps5_proc_current_thread();
    /* Release before checking: failed assertions cannot strand critical nesting. */
    leave();
    iface_check(checks, current == (uintptr_t)td,
                "PCPU does not identify the invoking thread");
    IFACE_SHARED_CPU_ID(checks, observed, expected);
}

/* Hold the real proc mutex while borrowing any sibling identities. Bounded
 * TAILQ traversal independently checks count, back-links and current-thread
 * membership; no borrowed sibling pointer is used after the unlock. */
static void ps5_proc_thread_list(struct iface_checks *checks, void *td,
                                uintptr_t proc, unsigned head_offset,
                                unsigned count_offset, ps5_proc_mutex_fn lock,
                                ps5_proc_mutex_fn unlock)
{
    uintptr_t next, previous, last, link;
    uint32_t expected, count = 0;
    int valid = 1, found = 0;
    volatile uintptr_t *word = (volatile uintptr_t *)(proc + PS5_PROC_P_MTX_WORD);
    lock(word, 0, (const char *)0, 0);
    expected = ps5_proc_u32(proc, count_offset);
    next = ps5_proc_u64(proc, head_offset);
    previous = proc + head_offset;
    last = ps5_proc_u64(proc, head_offset + 8);
    if (expected == 0 || expected > 1024)
        valid = 0;
    while (valid && next && count < expected) {
        if (!kernel_object(next)) {
            valid = 0;
            break;
        }
        link = ps5_proc_u64(next, PS5_PROC_TD_NEXT);
        valid = ps5_proc_u64(next, PS5_PROC_TD_PREV) == previous &&
                ps5_proc_u64(next, PS5_PROC_TD_PROC) == proc;
        found |= next == (uintptr_t)td;
        previous = next + PS5_PROC_TD_NEXT;
        next = link;
        ++count;
    }
    valid &= next == 0 && count == expected && found && last == previous;
    unlock(word, 0, (const char *)0, 0);
    iface_check(checks, valid, "proc thread list/count/back-links do not identify current thread");
}
static void ps5_proc_vmspace(struct iface_checks *checks, uintptr_t proc,
                             unsigned offset, ps5_proc_vm_acquire_fn acquire,
                             ps5_proc_vm_free_fn release)
{
    struct vmspace *owned = acquire((struct proc *)proc);
    if (iface_check(checks, kernel_object((uintptr_t)owned),
                    "vmspace_acquire_ref did not return an owned live reference")) {
        iface_check(checks, (uintptr_t)owned == ps5_proc_u64(proc, offset),
                    "p_vmspace differs from the independent reference API");
        release(owned);
    }
}


static uint64_t ps5_iface_layout_proc_thread(unsigned index, void *td,
                                            const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t proc, credential;
    unsigned field;
    switch (index) {
    case PS5_CASE_PCB_PCB_FSBASE_INDEX:
    case PS5_CASE_PCB_PCB_GSBASE_INDEX:
    case PS5_CASE_PROC_P_SYSENT_INDEX:
    case PS5_CASE_PROC_P_MTX_INDEX:
    case PS5_CASE_PROC_P_UCRED_INDEX:
    case PS5_CASE_THREAD_TD_KSTACK_INDEX:
    case PS5_CASE_THREAD_TD_KSTACK_PAGES_INDEX:
    case PS5_CASE_THREAD_TD_PCB_INDEX:
    case PS5_CASE_THREAD_TD_RETVAL_INDEX:
    case PS5_CASE_THREAD_TD_UCRED_INDEX:
    case PS5_CASE_PROC_P_SIGACTS_INDEX:
    case PS5_CASE_PCPU_PC_CPUID_INDEX:
    case PS5_CASE_THREAD_TD_ONCPU_INDEX:
    case PS5_CASE_PROC_P_THREADS_INDEX:
    case PS5_CASE_PROC_P_NUMTHREADS_INDEX:
    case PS5_CASE_PROC_P_VMSPACE_INDEX:
    case PS5_CASE_PCB_PCB_ONFAULT_INDEX:
    case PS5_CASE_THREAD_TD_LOCK_INDEX:
    case PS5_CASE_PROC_P_FLAG_INDEX:
    case PS5_CASE_THREAD_TD_PFLAGS_INDEX:
    case PS5_CASE_THREAD_TD_STATE_INDEX:
    case PS5_CASE_THREAD_TD_TID_INDEX:
    case PS5_CASE_THREAD_TD_SIGMASK_INDEX:
        break;
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!ps5_proc_thread_valid(&checks, td))
        return result_from_checks(checks);
    if (index == PS5_CASE_THREAD_TD_TID_INDEX) {
        struct iface_runtime_witness_v1 witness;
        if (iface_check(&checks, ps5_iface_load_witness(uap, &witness) &&
            (witness.flags & IFACE_WITNESS_TID) != 0 &&
            witness.user_tid != 0 && witness.user_tid <= UINT32_MAX,
            "thr_self user witness is invalid"))
            iface_check(&checks, ps5_proc_u32((uintptr_t)td,
                PS5_CASE_THREAD_TD_TID_FIELD_OFFSET) == witness.user_tid,
                "live thread ID differs from independent user thr_self");
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_THREAD_TD_SIGMASK_INDEX) {
        struct iface_runtime_witness_v1 witness;
        if (iface_check(&checks, ps5_iface_load_witness(uap, &witness) &&
            (witness.flags & IFACE_WITNESS_SIGMASK) != 0,
            "sigprocmask user witness is invalid")) {
            unsigned word;
            for (word = 0; word < 4; ++word)
                iface_check(&checks, ps5_proc_u32((uintptr_t)td,
                    PS5_CASE_THREAD_TD_SIGMASK_FIELD_OFFSET +
                    word * sizeof(uint32_t)) == witness.mask_installed[word],
                    "live thread signal mask differs from user sigprocmask query");
        }
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_PROC_P_SYSENT_INDEX) {
        struct iface_runtime_witness_v1 witness;
        struct iface_runtime_extra_v1 extra;
        proc = ps5_proc_current_proc(&checks, td, uap);
        if (!proc)
            return result_from_checks(checks);
        if (!iface_check(&checks,
            ps5_iface_load_extra(uap, &witness, &extra) &&
            (witness.flags & IFACE_WITNESS_VECTOR) != 0 &&
            kernel_object((uintptr_t)extra.clone_vector) &&
            !(extra.clone_vector & 0xfff),
            "loader-owned private vector witness is missing or unaligned"))
            return result_from_checks(checks);
        iface_check(&checks, ps5_proc_u64(proc,
            PS5_CASE_PROC_P_SYSENT_FIELD_OFFSET) == extra.clone_vector,
            "live proc.p_sysent differs from independent loader clone identity");
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_PCB_PCB_FSBASE_INDEX ||
        index == PS5_CASE_PCB_PCB_GSBASE_INDEX) {
        struct iface_runtime_witness_v1 witness;
        struct iface_runtime_extra_v1 extra;
        uintptr_t pcb;
        uint64_t expected;
        unsigned flag = index == PS5_CASE_PCB_PCB_FSBASE_INDEX ?
            IFACE_WITNESS_FSBASE : IFACE_WITNESS_GSBASE;
        if (!ps5_proc_stack(&checks, td, PS5_PROC_TD_KSTACK,
                            PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB))
            return result_from_checks(checks);
        if (!iface_check(&checks,
            ps5_iface_load_extra(uap, &witness, &extra) &&
            (witness.flags & flag) != 0,
            "same-thread user sysarch TLS base witness is invalid"))
            return result_from_checks(checks);
        pcb = ps5_proc_u64((uintptr_t)td, PS5_PROC_TD_PCB);
        expected = index == PS5_CASE_PCB_PCB_FSBASE_INDEX ?
            extra.user_fsbase : extra.user_gsbase;
        iface_check(&checks, ps5_proc_u64(pcb,
            index == PS5_CASE_PCB_PCB_FSBASE_INDEX ?
                PS5_CASE_PCB_PCB_FSBASE_FIELD_OFFSET :
                PS5_CASE_PCB_PCB_GSBASE_FIELD_OFFSET) == expected,
            "live PCB TLS base differs from independent user sysarch result");
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_THREAD_TD_STATE_INDEX) {
        /* Scheduler return raw0x6bd110..0x6bd151 sets the selected current
         * thread to state4 after choosing it; this case is executing on it. */
        iface_check(&checks, ps5_proc_u32((uintptr_t)td,
            PS5_CASE_THREAD_TD_STATE_FIELD_OFFSET) ==
            PS5_BINDING_HELPERS_THREAD_RUNNING_STATE_VALUE,
            "executing current thread is not in the native running state");
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_PCB_PCB_ONFAULT_INDEX) {
        uintptr_t pcb, native_pcb;
        if (!ps5_proc_stack(&checks, td, PS5_PROC_TD_KSTACK,
                            PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB))
            return result_from_checks(checks);
        pcb = ps5_proc_u64((uintptr_t)td, PS5_PROC_TD_PCB);
        __asm__ volatile("movq %%gs:(%1), %0" : "=r"(native_pcb) :
                         "r"(PS5_BINDING_HELPERS_PCPU_PC_CURPCB_FIELD_OFFSET));
        iface_check(&checks, pcb == native_pcb,
                    "thread PCB differs from independently published PCPU PCB");
        iface_check(&checks, ps5_proc_u64(pcb, PS5_CASE_PCB_PCB_ONFAULT_FIELD_OFFSET) == 0,
                    "read-only syscall unexpectedly has an active copy recovery scope");
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_THREAD_TD_LOCK_INDEX) {
        uintptr_t lock = ps5_proc_u64((uintptr_t)td, PS5_CASE_THREAD_TD_LOCK_FIELD_OFFSET);
        if (iface_check(&checks, kernel_object(lock), "td_lock is invalid"))
            ps5_proc_mutex(&checks, lock);
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_THREAD_TD_PFLAGS_INDEX) {
        /* C2_proc.md:45: kproc constructors set byte td+0xee bit0x20.
         * This syscall was entered by the user-mode runner, not a kthread. */
        iface_check(&checks, (ps5_proc_u32((uintptr_t)td,
            PS5_CASE_THREAD_TD_PFLAGS_FIELD_OFFSET) &
            PS5_BINDING_HELPERS_THREAD_TD_PFLAGS_KTHREAD_MASK_VALUE) == 0,
            "user syscall thread is marked TDP_KTHREAD");
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_PROC_P_VMSPACE_INDEX) {
        proc = ps5_proc_current_proc(&checks, td, uap);
        if (proc && iface_check(&checks, kernel_object(uap[1]) &&
            (uap[1] & 0xfff) == 0 && uap[1] <= UINTPTR_MAX - PS5_PROC_VM_ACQUIRE,
            "vmspace reference text binding is invalid"))
            ps5_proc_vmspace(&checks, proc, PS5_CASE_PROC_P_VMSPACE_FIELD_OFFSET,
                (ps5_proc_vm_acquire_fn)(uintptr_t)(uap[1] + PS5_PROC_VM_ACQUIRE),
                (ps5_proc_vm_free_fn)(uintptr_t)(uap[1] + PS5_PROC_VM_FREE));
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_PROC_P_THREADS_INDEX ||
        index == PS5_CASE_PROC_P_NUMTHREADS_INDEX) {
        proc = ps5_proc_current_proc(&checks, td, uap);
        if (proc && iface_check(&checks, kernel_object(uap[1]) &&
            (uap[1] & 0xfff) == 0 && uap[1] <= UINTPTR_MAX - PS5_PROC_MTX_UNLOCK,
            "proc mutex text binding is invalid"))
            ps5_proc_thread_list(&checks, td, proc,
                index == PS5_CASE_PROC_P_THREADS_INDEX ?
                    PS5_CASE_PROC_P_THREADS_FIELD_OFFSET : PS5_PROC_P_THREADS,
                index == PS5_CASE_PROC_P_NUMTHREADS_INDEX ?
                    PS5_CASE_PROC_P_NUMTHREADS_FIELD_OFFSET : PS5_PROC_P_NUMTHREADS,
                (ps5_proc_mutex_fn)(uintptr_t)(uap[1] + PS5_PROC_MTX_LOCK),
                (ps5_proc_mutex_fn)(uintptr_t)(uap[1] + PS5_PROC_MTX_UNLOCK));
        return result_from_checks(checks);
    }
    if (index == PS5_CASE_PCPU_PC_CPUID_INDEX ||
        index == PS5_CASE_THREAD_TD_ONCPU_INDEX) {
        if (iface_check(&checks, kernel_object(uap[1]) && (uap[1] & 0xfff) == 0 &&
            uap[1] <= UINTPTR_MAX - PS5_PROC_CRITICAL_EXIT,
            "critical-section text binding is invalid"))
            ps5_proc_cpu(&checks, td,
                index == PS5_CASE_PCPU_PC_CPUID_INDEX ?
                    PS5_CASE_PCPU_PC_CPUID_FIELD_OFFSET : PS5_PROC_PC_CPUID,
                index == PS5_CASE_THREAD_TD_ONCPU_INDEX ?
                    PS5_CASE_THREAD_TD_ONCPU_FIELD_OFFSET : PS5_PROC_TD_ONCPU,
                (ps5_proc_critical_fn)(uintptr_t)(uap[1] + PS5_PROC_CRITICAL_ENTER),
                (ps5_proc_critical_fn)(uintptr_t)(uap[1] + PS5_PROC_CRITICAL_EXIT));
    } else if (index == PS5_CASE_THREAD_TD_KSTACK_INDEX ||
        index == PS5_CASE_THREAD_TD_KSTACK_PAGES_INDEX ||
        index == PS5_CASE_THREAD_TD_PCB_INDEX) {
        ps5_proc_stack(&checks, td,
            index == PS5_CASE_THREAD_TD_KSTACK_INDEX ?
                PS5_CASE_THREAD_TD_KSTACK_FIELD_OFFSET : PS5_PROC_TD_KSTACK,
            index == PS5_CASE_THREAD_TD_KSTACK_PAGES_INDEX ?
                PS5_CASE_THREAD_TD_KSTACK_PAGES_FIELD_OFFSET : PS5_PROC_TD_PAGES,
            index == PS5_CASE_THREAD_TD_PCB_INDEX ?
                PS5_CASE_THREAD_TD_PCB_FIELD_OFFSET : PS5_PROC_TD_PCB);
    } else if (index == PS5_CASE_THREAD_TD_RETVAL_INDEX) {
        /* Independent fetch witnesses: C1_syscall.md:67. The dispatcher
         * has not yet replaced retval0 with this case's result word. */
        uint64_t seen_retval1;
        field = PS5_CASE_THREAD_TD_RETVAL_FIELD_OFFSET;
        seen_retval1 = ps5_proc_u64((uintptr_t)td, field + 8);
        iface_check(&checks, ps5_proc_u64((uintptr_t)td, field) == 0,
                    "fetch did not initialize retval0");
        iface_check(&checks, seen_retval1 == uap[2],
                    "fetch retval1 differs from saved RDX case index");
        /* A failed check overwrote retval1 with its ordinal; report the value actually seen instead. */
        if (checks.failed)
            iface_observe(td, seen_retval1);
    } else {
        proc = ps5_proc_current_proc(&checks, td, uap);
        if (!proc)
            return result_from_checks(checks);
        if (index == PS5_CASE_PROC_P_SIGACTS_INDEX) {
            uintptr_t acts = ps5_proc_u64(proc, PS5_CASE_PROC_P_SIGACTS_FIELD_OFFSET);
            if (iface_check(&checks, kernel_object(acts), "sigacts is invalid"))
                ps5_proc_mutex(&checks, acts + PS5_PROC_SIGACTS_MTX);
        }
        else if (index == PS5_CASE_PROC_P_MTX_INDEX)
            ps5_proc_mutex(&checks, proc + PS5_CASE_PROC_P_MTX_FIELD_OFFSET);
        else if (index == PS5_CASE_PROC_P_FLAG_INDEX)
            iface_check(&checks, (ps5_proc_u32(proc,
                PS5_CASE_PROC_P_FLAG_FIELD_OFFSET) &
                PS5_BINDING_HELPERS_KPROC_P_FLAG_REQUIRED_MASK_VALUE) == 0,
                "user syscall process is marked P_SYSTEM or P_KPROC");
        else {
            credential = ps5_proc_u64(proc, index == PS5_CASE_PROC_P_UCRED_INDEX ?
                PS5_CASE_PROC_P_UCRED_FIELD_OFFSET : PS5_PROC_P_UCRED);
            iface_check(&checks, kernel_object(credential) &&
                credential == ps5_proc_u64((uintptr_t)td,
                    index == PS5_CASE_THREAD_TD_UCRED_INDEX ?
                        PS5_CASE_THREAD_TD_UCRED_FIELD_OFFSET : PS5_PROC_TD_UCRED),
                "current process and thread do not share the syscall credential");
        }
    }
    return result_from_checks(checks);
}
#endif
