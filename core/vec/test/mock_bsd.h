/*
 * mock_bsd.h - mock FreeBSD structures (real field order) and the kabi fill, shared by the core/vec and
 * core/proc host tests.  The kabi is filled with the LKL_KABI_* X-macros exactly as the native loader does.
 * Default = FreeBSD 11.4 layouts (int sy_narg, syscall_args.narg); -DMOCK_14 = 14.4 layouts.
 */
#ifndef MOCK_BSD_H
#define MOCK_BSD_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "lkl_vec.h"

typedef uint64_t register_t_;
struct lock_object { void *lo_name; uint32_t lo_flags, lo_data; void *lo_witness; };
struct mtx { struct lock_object lock_object; volatile uintptr_t mtx_lock; };
struct sx { char pad[32]; };
struct callout { char pad[64]; };
struct sigaction { void *sa_handler; int sa_flags; uint32_t sa_mask[4]; };
struct trapframe {
    register_t_ tf_rdi, tf_rsi, tf_rdx, tf_rcx, tf_r8, tf_r9, tf_rax, tf_rbx, tf_rbp, tf_r10, tf_r11,
        tf_r12, tf_r13, tf_r14, tf_r15;
    uint32_t tf_trapno; uint16_t tf_fs, tf_gs;
    register_t_ tf_addr;
    uint32_t tf_flags; uint16_t tf_es, tf_ds;
    register_t_ tf_err, tf_rip, tf_cs, tf_rflags, tf_rsp, tf_ss;
};
#ifdef MOCK_14
struct sysent { void *sy_call; void *sy_systrace_args_func; uint8_t sy_narg; uint8_t sy_flags; uint16_t sy_auevent;
    uint32_t sy_entry, sy_return, sy_thrcnt; };
struct syscall_args { unsigned code, original_code; struct sysent *callp; register_t_ args[8]; };
#else
struct sysent { int sy_narg; void *sy_call; uint16_t sy_auevent; void *sy_systrace_args_func;
    uint32_t sy_entry, sy_return, sy_flags, sy_thrcnt; };
struct syscall_args { unsigned code; struct sysent *callp; register_t_ args[8]; int narg; };
#endif
struct thread;
struct sysentvec {
    int sv_size; struct sysent *sv_table; unsigned sv_mask; int sv_errsize; const int *sv_errtbl;
    void *sv_transtrap; void *sv_fixup; void *sv_sendsig; char pad0[64];
    uint64_t sv_minuser, sv_maxuser;
    unsigned sv_flags; void *sv_set_syscall_retval; void *sv_fetch_syscall_args; void *sv_trap; char pad1[64];
    void (*sv_thread_detach)(struct thread *);
};
struct pcb { unsigned pcb_flags; char pad[12]; register_t_ pcb_fsbase, pcb_gsbase; char pad2[16]; void *pcb_onfault; void *pcb_save; };
struct thread {
    char pad0[32]; void *td_proc; void *td_emuldata; int td_oncpu; char pad1[28]; struct trapframe *td_frame;
    struct pcb *td_pcb; char pad2[16]; register_t_ td_retval[2]; struct syscall_args td_sa; int td_tid;
    void *td_ucred; void *td_kstack; int td_kstack_pages; unsigned td_pflags;
    struct mtx *volatile td_lock; int td_state; uint32_t td_sigmask[4];
    /* td_startzero .. td_endzero .. td_endcopy: markers as in sys/proc.h (td_startcopy == td_endzero) */
    int td_zero_a; char td_zero_pad[24]; int td_zero_b; char td_copy_pad[40]; int td_copy_b; char td_name[20];
    uintptr_t td_rb_list, td_rbp_list, td_rb_inact;
    uint32_t td_siglist[4];
};
#define td_startzero td_zero_a
#define td_endzero td_zero_b
#define td_startcopy td_zero_b
#define td_endcopy td_copy_b
struct sigacts { char pad[24]; struct mtx ps_mtx; int ps_flag; uint32_t caught[4]; };
struct proc {
    char pad0[16]; struct sysentvec *p_sysent; void *p_vmspace; void *p_emuldata; char p_comm[20];
    struct mtx p_mtx; struct sigacts *p_sigacts; int p_pid; void *p_ucred; unsigned p_flag; int p_numthreads;
    struct { struct thread *tqh_first; struct thread **tqh_last; } p_threads;
    uint32_t p_siglist[4];
};
struct pmap { char pad[16]; struct { long resident_count, wired_count; } pm_stats; };
struct vmspace { char vm_map[176]; struct pmap vm_pmap; };
typedef struct siginfo { int si_signo, si_errno, si_code; int si_pid; void *si_addr; int si_trapno; } siginfo_t;
typedef struct ksiginfo { void *ksi_link[2]; siginfo_t ksi_info; int ksi_flags; void *ksi_sigq; } ksiginfo_t;
#define ksi_signo ksi_info.si_signo
#define ksi_code ksi_info.si_code
#define ksi_addr ksi_info.si_addr
#define ksi_trapno ksi_info.si_trapno
struct vm_page { char pad[56]; uint64_t phys_addr; };
struct pcpu { void *pc_curthread; int pc_cpuid; };
struct fork_req { int fr_flags, fr_pages; int *fr_pidp; struct proc **fr_procp; int *fr_pd_fd; int fr_pd_flags; void *fr_pd_fcaps; int fr_flags2; };
struct file { void *f_pad[4]; void *f_data; };
struct sockbuf {
    unsigned sb_state, sb_flags;
    void *sb_acc;
    unsigned sb_ccc, sb_mbcnt, sb_hiwat, sb_lowat, sb_mbmax;
};
struct socket {
    struct sockbuf so_rcv, so_snd;
    unsigned so_state, so_error, so_oobmark;
};
struct msghdr { char m[48]; };
struct iovec { void *iov_base; size_t iov_len; };
struct sockaddr_in { char s[16]; };
struct sockaddr_in6 { char s[28]; };
struct sockaddr_storage { char s[128]; };
struct uio { void *uio_iov; int uio_iovcnt; int64_t uio_offset; int64_t uio_resid; int uio_segflg; int uio_rw; void *uio_td; };

static inline void mock_fill_kabi(struct lkl_kabi *k)
{
    memset(k, 0, sizeof(*k));
    k->magic = LKL_KABI_MAGIC; k->version = LKL_KABI_VERSION; k->size = sizeof(*k);
#define X(s, f) k->s##_##f = offsetof(struct s, f);
    LKL_KABI_OFFSETS(X)
#undef X
#define X(s, f) k->s##_##f = LKL_KABI_ABSENT;
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
    k->thread_td_sa = offsetof(struct thread, td_sa); k->fork_req_fr_flags2 = offsetof(struct fork_req, fr_flags2);   /* optional since KABI 11; capabilities == 0 requires td_sa */
    k->sysentvec_sv_trap = offsetof(struct sysentvec, sv_trap);
    k->sysentvec_sv_thread_detach = offsetof(struct sysentvec, sv_thread_detach);
#ifdef MOCK_14
    k->syscall_args_original_code = offsetof(struct syscall_args, original_code);
    k->k_SYSENT_NARG_SIZE = 1;
#else
    k->syscall_args_narg = offsetof(struct syscall_args, narg);
    k->k_SYSENT_NARG_SIZE = 4;
#endif
    k->k_SYSENT_FLAGS_SIZE = k->k_SYSENT_NARG_SIZE;
#define X(s) k->sizeof_##s = sizeof(struct s);
    LKL_KABI_SIZES(X)
#undef X
    k->k_PCB_FULL_IRET = 1; k->k_PCB_DBREGS = 2; k->k_PCB_DBREGS_WORD = offsetof(struct pcb, pcb_flags); k->k_T_PAGEFLT = 12; k->k_SY_THR_STATIC = 1; k->k_UFSSEL = 0x43; k->k_UGSSEL = 0x4b;
    k->k_LDT_MAX = 512; k->k_UCODESEL = 0x43; k->k_UDATASEL = 0x3b; k->k_TF_HASSEGS = 1; k->k_TDS_CAN_RUN = 2; k->k_PS_NOCLDWAIT = 1;
    k->k_SA_NODEFER = 0x10; k->k_P_HADTHREADS = 0x80;
#ifdef MOCK_14
    k->k_SO_RCV = 0; k->k_SO_SND = 1;
#else
    k->k_SO_RCV = 1; k->k_SO_SND = 2;
#endif
    k->k_PCATCH = 0x100; k->k_TDP_EXECVMSPC = 0x40000000;
#ifdef MOCK_14
    k->k_SRQ_HOLDTD = 0x40;
    k->thread_td_rb_list = offsetof(struct thread, td_rb_list); k->thread_td_rbp_list = offsetof(struct thread, td_rbp_list);
    k->thread_td_rb_inact = offsetof(struct thread, td_rb_inact);
#else
    k->k_SRQ_HOLDTD = 0;
#endif
    k->k_LKL_KICK_SIG = 126; k->k_UIO_SYSSPACE = 1; k->k_MAXCOMLEN = 19;
}
#endif
