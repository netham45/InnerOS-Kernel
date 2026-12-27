/*
 * lkl_kabi.h - offset/size table of FreeBSD structures the core touches.
 * The core never compiles against FreeBSD headers; the loader fills this
 * table (native: offsetof/sizeof; PS5: values from the kernel dump).
 *
 * Freestanding.  Owner: Contract.  Spec: docs/KERNEL_LKL_PLAN.md section 2.0,
 * docs/KERNEL_LKL_KPI.md (field-by-field provenance, 11.4 and 14.4).
 *
 * A field that does not exist on the target kernel is LKL_KABI_ABSENT
 * (0xffffffff).  Only fields listed in LKL_KABI_OPTIONAL_OFFSETS may be
 * absent; INIT rejects any other ABSENT field with EINVAL.  The core never
 * relies on optional fields for correctness (FreeBSD 11.4 has no
 * sv_onexit/sv_ontdexit/sv_onexec).
 *
 * Native loader fill pattern (X-macros, <stddef.h>/<sys/...> in scope):
 *     #define X(s, f) (k)->s##_##f = offsetof(struct s, f);
 *     LKL_KABI_OFFSETS(X)
 *     #undef X
 *     #define X(s) (k)->sizeof_##s = sizeof(struct s);
 *     LKL_KABI_SIZES(X)
 *     #undef X
 * then set the optional-absent ones explicitly to LKL_KABI_ABSENT and the
 * constants (LKL_KABI_CONSTS) from the kernel headers.
 */
#ifndef LKL_KABI_H
#define LKL_KABI_H

#include "lkl_core_abi.h"

/* Bump on ANY change of the table: a field/const/size added or removed in the X-lists below changes sizeof(struct lkl_kabi), and a loader and a blob that disagree
 * must be refused as a VERSION mismatch, not by an incidental size check.  tests/core_kabi_pin_host.py pins (version, sizeof) and fails when the size changes
 * under an unchanged version.  History: 9 -> 10: LKL_KABI_CONSTS gained LDT_MAX (sizeof 752 -> 760).  10 -> 11 (same sizeof 760): `reserved[0]` became
 * `capabilities` (reserved[15] keeps the size), and thread.td_sa and fork_req.fr_flags2 moved from the required to the optional offsets (field names and the
 * generated field set are unchanged; their position in the table moved, so a v10 loader/blob pair is refused as a version mismatch).
 * 11 -> 12: required socket/sockbuf readiness offsets and optional socket.so_rerror (sizeof 760 -> 808).
 * 12 -> 13: required socket.so_oobmark so urgent readiness always reaches native poll (sizeof 808 -> 816).
 * 13 -> 14: LKL_KABI_CONSTS gained PCB_DBREGS and PCB_DBREGS_WORD: guest threads have debug registers (sizeof 816 -> 824). */
#define LKL_KABI_VERSION       14u
/* "LKLKABI\0" little-endian */
#define LKL_KABI_MAGIC         0x004942414B4C4B4CULL
#define LKL_KABI_ABSENT        0xffffffffu

/* X(struct_tag, member): offset of `member` in `struct struct_tag`.
 * Generated table field name: <struct_tag>_<member>. */
#define LKL_KABI_OFFSETS(X) \
    /* struct proc */ \
    X(proc, p_sysent) X(proc, p_vmspace) X(proc, p_emuldata) X(proc, p_comm) \
    X(proc, p_mtx) X(proc, p_sigacts) X(proc, p_pid) X(proc, p_ucred) \
    X(proc, p_flag) X(proc, p_numthreads) X(proc, p_threads) X(proc, p_siglist) \
    /* struct thread */ \
    X(thread, td_frame) X(thread, td_pcb) X(thread, td_emuldata) X(thread, td_oncpu) \
    X(thread, td_proc) X(thread, td_retval) X(thread, td_lock) X(thread, td_state) X(thread, td_sigmask) X(thread, td_siglist) X(thread, td_name) \
    X(thread, td_startzero) X(thread, td_endzero) X(thread, td_startcopy) X(thread, td_endcopy) X(thread, td_tid) X(thread, td_ucred) \
    X(thread, td_kstack) X(thread, td_kstack_pages) X(thread, td_pflags) \
    /* struct pcb */ \
    X(pcb, pcb_flags) X(pcb, pcb_fsbase) X(pcb, pcb_gsbase) X(pcb, pcb_onfault) X(pcb, pcb_save) \
    /* struct vmspace: embedded vm_map and vm_pmap (addresses are base + offset) */ \
    X(vmspace, vm_map) X(vmspace, vm_pmap) \
    /* struct trapframe */ \
    X(trapframe, tf_rdi) X(trapframe, tf_rsi) X(trapframe, tf_rdx) X(trapframe, tf_rcx) \
    X(trapframe, tf_r8) X(trapframe, tf_r9) X(trapframe, tf_rax) X(trapframe, tf_rbx) \
    X(trapframe, tf_rbp) X(trapframe, tf_r10) X(trapframe, tf_r11) X(trapframe, tf_r12) \
    X(trapframe, tf_r13) X(trapframe, tf_r14) X(trapframe, tf_r15) \
    X(trapframe, tf_trapno) X(trapframe, tf_addr) X(trapframe, tf_flags) X(trapframe, tf_err) \
    X(trapframe, tf_rip) X(trapframe, tf_cs) X(trapframe, tf_rflags) X(trapframe, tf_rsp) \
    X(trapframe, tf_ss) X(trapframe, tf_fs) X(trapframe, tf_gs) X(trapframe, tf_es) X(trapframe, tf_ds) \
    /* struct sysentvec: fields the core overrides in its cloned vectors */ \
    X(sysentvec, sv_size) X(sysentvec, sv_table) X(sysentvec, sv_sendsig) \
    X(sysentvec, sv_fetch_syscall_args) X(sysentvec, sv_set_syscall_retval) X(sysentvec, sv_flags) X(sysentvec, sv_minuser) X(sysentvec, sv_maxuser) \
    X(sysentvec, sv_trap) \
    /* struct sysent */ \
    X(sysent, sy_narg) X(sysent, sy_call) X(sysent, sy_flags) X(sysent, sy_thrcnt) \
    /* struct syscall_args */ \
    X(syscall_args, code) X(syscall_args, callp) X(syscall_args, args) \
    /* ksiginfo_t (macros ksi_* are used by native loaders) */ \
    X(ksiginfo, ksi_signo) X(ksiginfo, ksi_code) X(ksiginfo, ksi_trapno) X(ksiginfo, ksi_addr) \
    /* struct fork_req (identical on 11.4 and 14.4) */ \
    X(fork_req, fr_flags) X(fork_req, fr_pages) X(fork_req, fr_pidp) X(fork_req, fr_procp) \
    /* struct file: the object behind a descriptor (socket for DTYPE_SOCKET) */ \
    X(file, f_data) \
    /* Sockbuf read under its lock; Sony offsets come from native poll. */ \
    X(socket, so_rcv) X(socket, so_snd) X(socket, so_state) X(socket, so_error) X(socket, so_oobmark) \
    X(sockbuf, sb_state) X(sockbuf, sb_flags) X(sockbuf, sb_acc) X(sockbuf, sb_ccc) \
    X(sockbuf, sb_mbcnt) X(sockbuf, sb_hiwat) X(sockbuf, sb_lowat) X(sockbuf, sb_mbmax) \
    /* struct uio (kern_preadv/kern_pwritev argument) */ \
    X(uio, uio_iov) X(uio, uio_iovcnt) X(uio, uio_offset) X(uio, uio_resid) \
    X(uio, uio_segflg) X(uio, uio_rw) X(uio, uio_td) \
    /* struct mtx: offset of the lock word (arg of _mtx_destroy) */ \
    X(mtx, lock_object) X(mtx, mtx_lock) \
    /* struct sigacts */ \
    X(sigacts, ps_mtx) X(sigacts, ps_flag) \
    /* struct sigaction (kern_sigaction argument) */ \
    X(sigaction, sa_handler) X(sigaction, sa_flags) X(sigaction, sa_mask) \
    /* struct pmap (HostOps: per-vmspace resident count; pmap = vmspace + vmspace_vm_pmap) */ \
    X(pmap, pm_stats) \
    /* struct vm_page */ \
    X(vm_page, phys_addr) \
    /* struct pcpu */ \
    X(pcpu, pc_curthread) X(pcpu, pc_cpuid)

/* Optional offsets: ABSENT allowed.  Native loaders fill sv_onexit,
 * sv_ontdexit, sv_onexec as ABSENT on 11.4 (no such members).  The core never
 * relies on them: endpoint exit is counted by the core's reaper (kern_wait6),
 * controllers need no detach hook, native unload safety is a loader-side
 * allproc/zombproc scan for p_sysent inside the blob range.  (Deviation from
 * plan 2.0, recorded in docs/KERNEL_LKL_KPI.md.)  sv_trap is REQUIRED: it
 * exists on 11.4 and 14.4 (amd64/trap.c); plan Q3 only concerns whether
 * Sony's trap() calls it. */
#define LKL_KABI_OPTIONAL_OFFSETS(X) \
    X(sysentvec, sv_onexit) X(sysentvec, sv_ontdexit) X(sysentvec, sv_onexec) \
    X(sysentvec, sv_thread_detach)   /* both 11.4 (sysent.h:130) and 14.4 (:143); called by thread_suspend_check before a sibling thread suicides under P_SINGLE_EXIT; absent on bases without it */ \
    X(syscall_args, narg)          /* 11.4 only; 14.4 reads sy_narg from callp */ \
    X(syscall_args, original_code) /* 14.4 only */ \
    X(thread, td_rb_list) X(thread, td_rbp_list) X(thread, td_rb_inact)   /* robust-futex list heads: zeroed in a new thread when present */ \
    X(thread, td_uticks)  /* u_int user statclock ticks (11.4 and 14.4 struct thread); ABSENT = native user time is not charged to Linux utime */ \
    X(proc, p_handler)  /* PS5 per-process handler handle (Q1); native: ABSENT */ \
    X(mbuf, m_next) X(mbuf, m_data) X(mbuf, m_len)  /* walk the control mbuf chain soreceive returns (IP_RECVDSTADDR/TTL); ABSENT (or no m_freem import) = no ancillary data */ \
    X(thread, td_sa)  /* embedded struct syscall_args in struct thread (11.4, 14.4); ABSENT only with LKL_KABI_CAP_STACK_SYSCALL_ARGS (the target keeps the syscall arguments in a stack-local struct: FreeBSD 11.0); the core never dereferences an absent one */ \
    X(fork_req, fr_flags2)  /* 11.4 and 14.4 struct fork_req; ABSENT on 11.0 */ \
    X(socket, so_rerror) /* FreeBSD 14 deferred receive error; absent on 11 and PS5 */

/* S(struct_tag): sizeof(struct struct_tag) -> field sizeof_<tag>. */
#define LKL_KABI_SIZES(X) \
    X(mtx) X(sx) X(callout) X(sysentvec) X(sysent) X(trapframe) X(syscall_args) \
    X(vm_page) X(sigaction) X(fork_req) X(uio) X(msghdr) X(iovec) X(sockaddr_in) X(sockaddr_in6) X(sockaddr_storage)

/* Named constants the loader reads from the kernel headers (field k_<name>). */
#define LKL_KABI_CONSTS(X) \
    X(PCB_FULL_IRET)       /* pcb_flags bit */ \
    X(PCB_DBREGS)          /* the bit that makes cpu_switch keep the debug registers with the thread (0x2 on both tiers and the PS5) ... */ \
    X(PCB_DBREGS_WORD)     /* ... and where in the pcb its word is: pcb_flags, on the PS5 a word of its own */ \
    X(LDT_MAX)             /* the kernel variable max_ldt_segment (machdep.max_ldt_segment, a read-only boot tunable: 512 by default on both tiers), READ at load time: the native LDT size; 0 = unknown */ \
    X(T_PAGEFLT)           /* trap number, 12 on both tiers */ \
    X(M_EXEC)              /* malloc(9) flag; 14.4: 0x4000, 11.4: no such flag -> 0 (11 kernel heap is executable) */ \
    X(SY_THR_STATIC)       /* sysent.sy_thrcnt bit: entry is never drained (0x1 on both tiers) */ \
    X(UFSSEL)              /* value of the kernel variable _ufssel (user %fs selector; tf_fs selects pcb_fsbase on iret) */ \
    X(UGSSEL)              /* value of _ugssel */ \
    X(UCODESEL)            /* value of _ucodesel: user 64-bit code selector for tf_cs */ \
    X(UDATASEL)            /* value of _udatasel: tf_ss/tf_ds/tf_es */ \
    X(TF_HASSEGS)          /* trapframe.tf_flags: segments valid (0x1 on both tiers) */ \
    X(TDS_CAN_RUN)         /* enum td_state value TDS_CAN_RUN */ \
    X(PS_NOCLDWAIT)        /* sigacts.ps_flag: children leave no zombies (0x1) */ \
    X(SA_NODEFER)          /* sigaction.sa_flags (0x10) */ \
    X(P_HADTHREADS)        /* proc.p_flag bit (0x80 on both tiers) */ \
    X(SRQ_HOLDTD)          /* sched_add flag keeping the thread lock held on return: 14.4 value; 0 on 11.4, where sched_add never unlocks */ \
    X(PCATCH)              /* _sleep priority flag: sleep is interruptible by signals (0x100) */ \
    X(SO_RCV)              /* soupcall_set/clear `which`: 11.4 #define SO_RCV 1 / SO_SND 2 (socketvar.h:334), 14.4 enum sb_which { SO_RCV, SO_SND } = 0/1 (sockbuf.h:177) */ \
    X(SO_SND) \
    X(UIO_SYSSPACE)        /* enum uio_seg: 1 on both tiers */ \
    X(SYSENT_NARG_SIZE)    /* sizeof(sysent.sy_narg): 4 on 11.4 (int), 1 on 14.4 (u_int8_t) */ \
    X(SYSENT_FLAGS_SIZE)   /* sizeof(sysent.sy_flags): 4 on 11.4 (u_int32_t), 1 on 14.4 (u_int8_t) */ \
    X(MAXCOMLEN)           /* p_comm size - 1 */ \
    X(TDP_EXECVMSPC)       /* td_pflags bit vmspace_exec sets on the calling thread (0x40000000): exec_cleanup clears it and frees the old vmspace; a second vmspace_exec with it set trips an INVARIANTS KASSERT */ \
    X(LKL_KICK_SIG)        /* FreeBSD signal number reserved for async kicks (loader picks, e.g. SIGUSR2) */ \
    X(UTICK_NS)            /* nanoseconds per td_uticks count = 1e9 / stathz (loader reads the kernel's stathz, falling back to hz); 0 = utime accounting off */

#define LKL_KABI_DECL_OFF(s, f)  lkl_u32 s##_##f;
#define LKL_KABI_DECL_SIZE(s)    lkl_u32 sizeof_##s;
#define LKL_KABI_DECL_CONST(c)   lkl_u32 k_##c;

struct lkl_kabi {
    lkl_u64 magic;                  /* LKL_KABI_MAGIC */
    lkl_u32 version;                /* LKL_KABI_VERSION */
    lkl_u32 size;                   /* sizeof(struct lkl_kabi) */

    lkl_u32 target_major;           /* 11 or 14 (informational; the core must not branch on it) */
    lkl_u32 target_flags;           /* LKL_KABI_T_* */

    LKL_KABI_OFFSETS(LKL_KABI_DECL_OFF)
    LKL_KABI_OPTIONAL_OFFSETS(LKL_KABI_DECL_OFF)
    LKL_KABI_SIZES(LKL_KABI_DECL_SIZE)
    LKL_KABI_CONSTS(LKL_KABI_DECL_CONST)

    lkl_u32 capabilities;           /* LKL_KABI_CAP_*: unknown bits are refused by INIT */
    lkl_u32 reserved[15];
};

#define LKL_KABI_T_PS5         0x1u /* kernel is the PS5 Sony kernel */

/* capabilities.  STACK_SYSCALL_ARGS: the kernel has no `struct thread.td_sa`; the syscall arguments live in a stack-local struct syscall_args and the
 * loader's sv_fetch_syscall_args callback has the (td, sa) form.  Clear: the one-argument form that finds the arguments through td_sa (td_sa REQUIRED then;
 * INIT refuses an absent td_sa). */
#define LKL_KABI_CAP_STACK_SYSCALL_ARGS 0x1u
#define LKL_KABI_CAP_ALL                (LKL_KABI_CAP_STACK_SYSCALL_ARGS)

#undef LKL_KABI_DECL_OFF
#undef LKL_KABI_DECL_SIZE
#undef LKL_KABI_DECL_CONST

#endif /* LKL_KABI_H */
