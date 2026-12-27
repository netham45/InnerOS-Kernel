/*
 * lkl_kimports.h - the import table: every FreeBSD kernel function/variable the
 * core blob calls, as pointers filled by the loader.  Freestanding.
 *
 * Signatures are the FreeBSD 11.4 KPI.  Where 14.4 differs the native 14.4
 * loader supplies an adapter thunk with the 11 signature (see
 * docs/KERNEL_LKL_KPI.md: "thunk" column).  The PS5 loader passes raw kernel
 * addresses (11-based), no thunks.
 *
 * Opaque BSD objects are `void *` (named in the comments).  `int` etc. are
 * the C types; BSD typedefs map to: size_t/u_long=unsigned long,
 * vm_offset_t/vm_size_t/vm_paddr_t/vm_ooffset_t=lkl_u64, sbintime_t=lkl_s64,
 * vm_prot_t=lkl_u8, register_t=lkl_s64, pindex=lkl_u64.
 *
 * Data imports are the ADDRESS of the kernel variable (e.g. &ticks).
 *
 * Owner: Contract.  Group tags: [K0] required by INIT (non-NULL), others are
 * required by the milestone that uses them (core checks at BOOT/use; a NULL
 * there is EINVAL/ENOSYS, never a crash).  Bump LKL_KIMPORTS_VERSION on any
 * layout change.
 */
#ifndef LKL_KIMPORTS_H
#define LKL_KIMPORTS_H

#include "lkl_core_abi.h"

#define LKL_KIMPORTS_VERSION   11u
/* "LKLKIMP\0" little-endian */
#define LKL_KIMPORTS_MAGIC     0x00504D494B4C4B4CULL

typedef void              *lki_ptr;
typedef unsigned long      lki_ulong;
typedef lkl_s64            lki_sbt;       /* sbintime_t */
struct lkl_host_backend;                /* lkl_host_backend.h */
struct lkl_pmap_range { lkl_u64 start, end; };

/* kq_op operations and the event record of its WAIT (see the contract at the `kq_op` field). */
#define LKL_KQ_CREATE           1
#define LKL_KQ_ADD_READ_ONESHOT 2
#define LKL_KQ_DEL              3
#define LKL_KQ_WAIT             4
#define LKL_KQ_WAKE             5
#define LKL_KQ_ADD_WRITE_ONESHOT 6
#define LKL_KQ_DEL_WRITE        7
#define LKL_KQ_PROC_GONE        8
#define LKL_KQ_WAKE_IDENT       1        /* EVFILT_USER ident the thunk registers in LKL_KQ_CREATE */
#define LKL_KQ_EV_EOF           0x1u
#define LKL_KQ_EV_ERROR         0x2u
struct lkl_kq_event {
    void *udata;                    /* the cookie registered with the one-shot watch */
    lkl_s64 data;                   /* bytes readable/writable (kevent.data); errno for LKL_KQ_EV_ERROR */
    lkl_u32 flags;                  /* LKL_KQ_EV_* */
    lkl_u32 pad;
};

struct lkl_kimports {
    lkl_u64 magic;                  /* LKL_KIMPORTS_MAGIC */
    lkl_u32 version;                /* LKL_KIMPORTS_VERSION */
    lkl_u32 size;                   /* sizeof(struct lkl_kimports) */

    lkl_u32 target_major;           /* 11 or 14, informational */
    lkl_u32 reserved0;

    /* ---- Copy [K0] ---------------------------------------------------- */
    int  (*copyin)(const void *udaddr, void *kaddr, lki_ulong len);
    int  (*copyout)(const void *kaddr, void *udaddr, lki_ulong len);
    int  (*copyinstr)(const void *udaddr, void *kaddr, lki_ulong len, lki_ulong *done);

    /* ---- Memory [K0] --------------------------------------------------
     * m_lkl is the loader-owned `struct malloc_type *` (M_LKL), so vmstat -m
     * shows the core's allocations; M_EXEC etc. come from kabi consts. */
    lki_ptr m_lkl;
    void *(*malloc)(lki_ulong size, lki_ptr malloc_type, int flags);
    void  (*free)(void *addr, lki_ptr malloc_type);

    /* ---- Memory, wired blocks / KVA [K1] ------------------------------ */
    /* Wired, ZEROED, physically contiguous, align_bytes-aligned run of npages
     * 4 KiB vm_page_t's; returns the first vm_page_t, NULL = ENOMEM; may sleep
     * (M_WAITOK semantics).  NOT a raw BSD symbol: the native loaders supply
     * thunks because vm_page_alloc_contig's req flags and the wired-free rules
     * differ between 11.4 and 14.4 (see KPI doc); the PS5 loader supplies its
     * own.  page_block_free unwires and frees the run. */
    lki_ptr (*page_block_alloc)(lki_ulong npages, lki_ulong align_bytes);
    void    (*page_block_free)(lki_ptr first_m, lki_ulong npages);
    lki_ptr (*PHYS_TO_VM_PAGE)(lkl_u64 pa);
    lkl_u64 (*kva_alloc)(lkl_u64 size);
    void    (*kva_free)(lkl_u64 addr, lkl_u64 size);
    void    (*pmap_qenter)(lkl_u64 sva, lki_ptr *ma, int count);
    void    (*pmap_qremove)(lkl_u64 sva, int count);
    /* vm_offset_t kmem_malloc(vmem_t *vmem, vm_size_t size, int flags) -- 11 form; 14 thunk */
    lkl_u64 (*kmem_malloc)(lki_ptr vmem, lkl_u64 size, int flags);
    void    (*kmem_free)(lki_ptr vmem, lkl_u64 addr, lkl_u64 size);
    lki_ptr *kernel_arena;          /* &kernel_arena (vmem_t *) */

    /* ---- Sleep and locks [K0] ------------------------------------------
     * The macros msleep/tsleep/sx_sleep all reduce to _sleep. */
    int   (*_sleep)(const void *chan, lki_ptr lock_object, int priority, const char *wmesg,
                    lki_sbt sbt, lki_sbt pr, int flags);
    void  (*wakeup)(const void *chan);
    void  (*wakeup_one)(const void *chan);
    int   (*pause_sbt)(const char *wmesg, lki_sbt sbt, lki_sbt pr, int flags);
    void  (*mtx_init)(lki_ptr lock_word, const char *name, const char *type, int opts);
    /* ALL mtx imports take the LOCK-WORD pointer, (char *)mtx + kabi.mtx_mtx_lock
     * (the real symbols _mtx_init/_mtx_destroy/__mtx_lock_flags/__mtx_unlock_flags
     * take `volatile uintptr_t *c`; identical 11.4/14.4, no thunk). */
    void  (*mtx_destroy_)(lki_ptr lock_word);           /* _mtx_destroy */
    void  (*mtx_lock_flags_)(lki_ptr lock_word, int opts, const char *file, int line);   /* __mtx_lock_flags */
    void  (*mtx_unlock_flags_)(lki_ptr lock_word, int opts, const char *file, int line); /* __mtx_unlock_flags */
    void  (*sx_init_flags)(lki_ptr sx, const char *desc, int opts);
    void  (*sx_destroy)(lki_ptr sx);
    int   (*sx_xlock_)(lki_ptr sx, int opts, const char *file, int line);        /* _sx_xlock */
    void  (*sx_xunlock_)(lki_ptr sx, const char *file, int line);                /* _sx_xunlock */
    int   (*sx_slock_)(lki_ptr sx, int opts, const char *file, int line);        /* _sx_slock */
    void  (*sx_sunlock_)(lki_ptr sx, const char *file, int line);                /* _sx_sunlock */
    void  (*critical_enter)(void);
    void  (*critical_exit)(void);
    void  (*kern_yield)(int prio);

    /* ---- Timers [K1] ---------------------------------------------------- */
    void  (*callout_init)(lki_ptr c, int mpsafe);
    int   (*callout_reset_sbt_on)(lki_ptr c, lki_sbt sbt, lki_sbt prec, void (*fn)(void *),
                                  void *arg, int cpu, int flags);
    int   (*callout_stop_safe)(lki_ptr c, int flags, void (*drain)(void *));    /* _callout_stop_safe */

    /* ---- Time [K1] ------------------------------------------------------ */
    int   (*kern_clock_gettime)(lki_ptr td, int clock_id, void *timespec);
    void  (*nanotime)(void *timespec);
    void  (*nanouptime)(void *timespec);
    volatile int *ticks;            /* &ticks (declared volatile int in sys/kernel.h) */
    int  *hz;                       /* &hz */
    int  *mp_ncpus;                 /* &mp_ncpus */

    /* ---- Threads [K1] --------------------------------------------------- */
    int   (*kproc_create)(void (*fn)(void *), void *arg, lki_ptr *newpp, int flags, int pages,
                          const char *fmt, ...);
    int   (*kproc_kthread_add)(void (*fn)(void *), void *arg, lki_ptr *procptr, lki_ptr *tdptr,
                               int flags, int pages, const char *procname, const char *fmt, ...);
    void  (*kthread_exit)(void);
    void  (*kproc_exit)(int ecode);

    /* ---- Pmap / VM maps [K3] -------------------------------------------- */
    int   (*pmap_enter)(lki_ptr pmap, lkl_u64 va, lki_ptr m, lkl_u8 prot, lkl_u32 flags, lkl_u8 psind);
    void  (*pmap_remove)(lki_ptr pmap, lkl_u64 sva, lkl_u64 eva);
    void  (*pmap_protect)(lki_ptr pmap, lkl_u64 sva, lkl_u64 eva, lkl_u8 prot);
    int   (*vmspace_exec)(lki_ptr proc, lkl_u64 minuser, lkl_u64 maxuser);
    int   (*vm_map_insert)(lki_ptr map, lki_ptr object, lkl_u64 offset, lkl_u64 start, lkl_u64 end,
                           lkl_u8 prot, lkl_u8 max, int cow);
    int   (*vm_map_remove)(lki_ptr map, lkl_u64 start, lkl_u64 end);
    /* vm_map_lock/unlock are macros over _vm_map_lock/_vm_map_unlock (vm_map_insert needs the map locked). */
    void  (*vm_map_lock_)(lki_ptr map, const char *file, int line);
    void  (*vm_map_unlock_)(lki_ptr map, const char *file, int line);
    lki_ptr (*vmspace_acquire_ref)(lki_ptr proc);
    void  (*vmspace_free)(lki_ptr vmspace);

    /* ---- Process / endpoints [K4] ---------------------------------------- */
    /* 11.4 and 14.4 both have fork1(td, struct fork_req *); layout via kabi fork_req_* */
    int   (*fork1)(lki_ptr td, lki_ptr fork_req);
    /* thread_lock(td)/thread_unlock(td) are macros: real symbols thread_lock_flags_ (identical on both tiers) and
     * __mtx_unlock_spin_flags on the lock word of *td->td_lock (+ kabi mtx_mtx_lock). */
    void  (*thread_lock_flags_)(lki_ptr td, int opts, const char *file, int line);
    void  (*mtx_unlock_spin_flags_)(lki_ptr lock_word, int opts, const char *file, int line);
    /* sched_add(td, flags | k_SRQ_HOLDTD): on 14.4 sched_add unlocks the thread lock unless SRQ_HOLDTD; on 11.4 it never
     * does (SRQ_HOLDTD = 0). Core code always unlocks itself afterwards. */
    /* Threads of an existing process (plan 3.5 NEW_THREAD), the sequence of kern_thr.c thread_create. */
    int   (*kern_thr_alloc)(lki_ptr proc, int pages, lki_ptr *newtd);
    void  (*thread_cow_get)(lki_ptr newtd, lki_ptr td);
    void  (*thread_cow_free)(lki_ptr td);
    void  (*thread_free)(lki_ptr td);
    void  (*sched_fork_thread)(lki_ptr td, lki_ptr child);
    /* Returns 0 only for the LAST thread (the caller then exits the process); otherwise does not return. */
    int   (*kern_thr_exit)(lki_ptr td);
    /* thread_single(p, SINGLE_EXIT = 1): exec in place retires the sibling threads the way execve does; called with the
     * proc lock held (it drops it while sleeping); 0 = process is single-threaded now, 1 = someone else is single-threading. */
    int   (*thread_single)(lki_ptr p, int mode);
    /* NOT a BSD symbol (loader thunk on both tiers; the PS5 loader supplies its own): give a stopped fork child
     * `p` (first thread `td`, no locks held by the caller) the credentials `cred`: takes its own references,
     * replaces p->p_ucred (proc_set_cred: returns the old cred on 11.4, void and cr_users accounting on 14.4) and the
     * thread credentials (14.4 td_realucred/crcowget), drops the old ones. */
    int   (*endpoint_cred_set)(lki_ptr p, lki_ptr td, lki_ptr cred);
    void  (*cpu_fork_kthread_handler)(lki_ptr td, void (*fn)(void *), void *arg);
    lki_ptr (*thread_alloc)(int pages);
    void  (*cpu_copy_thread)(lki_ptr td, lki_ptr td0);
    void  (*thread_link)(lki_ptr td, lki_ptr p);
    void  (*tidhash_add)(lki_ptr td);
    void  (*sched_add)(lki_ptr td, int flags);
    void  (*thread_exit)(void);
    void  (*exit1)(lki_ptr td, int rval, int signo);
    int   (*kern_wait6)(lki_ptr td, int idtype, lkl_s64 id, int *status, int options,
                        void *wrusage, void *siginfo);
    lki_ptr (*crhold)(lki_ptr cred);                   /* returns its argument (both tiers) */
    void  (*crfree)(lki_ptr cred);

    /* ---- Signals / FPU [K4] ----------------------------------------------- */
    void  (*tdsignal)(lki_ptr td, int sig);
    int   (*kern_sigaction)(lki_ptr td, int sig, const void *act, void *oact, int flags);
    int   (*fpugetregs)(lki_ptr td);
    int   (*fpusetregs)(lki_ptr td, void *addr, char *xfpustate, lki_ulong xfpustate_size);

    /* ---- Files, syscall level [K2] ----------------------------------------- */
    int   (*kern_openat)(lki_ptr td, int fd, const char *path, int pathseg, int flags, int mode);
    int   (*kern_close)(lki_ptr td, int fd);
    /* Positional vector I/O on a descriptor of the CALLING thread's process.  The
     * uio carries kernel buffers (uio_segflg = UIO_SYSSPACE): kern_pread/kern_pwrite
     * would take user buffers, so they are not imported.  The uio layout comes from
     * kabi uio_*; identical semantics on 11.4 (sys_generic.c:322/537) and 14.4. */
    int   (*kern_preadv)(lki_ptr td, int fd, lki_ptr uio, lkl_s64 offset);
    int   (*kern_pwritev)(lki_ptr td, int fd, lki_ptr uio, lkl_s64 offset);
    int   (*kern_fsync)(lki_ptr td, int fd, _Bool fullsync);
    /* `cap_rights` may be NULL: the thunk (native_fget, kmod/lkl_loader/lkl_tables.c) then passes a stack cap_rights_t initialised with
     * cap_rights_init(&empty) - an empty rights set - on both tiers (not &cap_no_rights). */
    int   (*fget)(lki_ptr td, int fd, const void *cap_rights, lki_ptr *fpp);
    /* finstall(td, fp, &fd, flags, fcaps): installs fp (taking its own reference) into
     * td's process descriptor table.  BOOT uses it to move a controller descriptor into
     * the kproc "lkl" table, where the I/O worker kthreads can address it. */
    int   (*finstall)(lki_ptr td, lki_ptr fp, int *fd, int flags, lki_ptr fcaps);
    /* __cap_rights_init(version, rights, ...): the real symbol behind cap_rights_init();
     * zero-rights initialisation for fget (version 0, no rights, terminated by 0ULL). */
    lki_ptr (*cap_rights_init_)(int version, lki_ptr rights, ...);
    /* fdrop(fp, td): a macro on both tiers (refcount_release + _fdrop), so loader-supplied
     * wrapper; core never touches f_count itself. */
    int   (*fdrop)(lki_ptr fp, lki_ptr td);

    /* ---- Sockets, syscall level [K6] --------------------------------------- */
    int   (*kern_socket)(lki_ptr td, int domain, int type, int protocol);
    int   (*kern_bindat)(lki_ptr td, int dirfd, int fd, void *sockaddr);
    int   (*kern_connectat)(lki_ptr td, int dirfd, int fd, void *sockaddr);
    int   (*kern_listen)(lki_ptr td, int s, int backlog);
    int   (*kern_accept)(lki_ptr td, int s, void **name, unsigned int *namelen, lki_ptr *fp);
    int   (*kern_sendit)(lki_ptr td, int s, void *msghdr, int flags, lki_ptr control, int segflg);
    int   (*kern_recvit)(lki_ptr td, int s, void *msghdr, int fromseg, lki_ptr *controlp);
    int   (*kern_setsockopt)(lki_ptr td, int s, int level, int name, const void *val, int valseg,
                             unsigned int valsize);
    int   (*kern_getsockopt)(lki_ptr td, int s, int level, int name, void *val, int valseg,
                             unsigned int *valsize);
    int   (*kern_shutdown)(lki_ptr td, int s, int how);
    /* K5 (HostOps core/net).  kern_recvit forces UIO_USERSPACE, so receive goes through soreceive on the socket
     * behind the descriptor (fp->f_data, kabi file_f_data). */
    int   (*kern_getsockname)(lki_ptr td, int fd, lki_ptr *sa, unsigned int *alen);   /* *sa is malloc(M_SONAME) */
    int   (*kern_getpeername)(lki_ptr td, int fd, lki_ptr *sa, unsigned int *alen);
    void  (*free_soname)(void *sa);                    /* THUNK both tiers: free(sa, M_SONAME) */
    int   (*kern_ioctl)(lki_ptr td, int fd, unsigned long com, void *data);            /* kernel-space data (FIONREAD) */
    int   (*sopoll)(lki_ptr so, int events, lki_ptr active_cred, lki_ptr td);
    int   (*soreceive)(lki_ptr so, lki_ptr *psa, lki_ptr uio, lki_ptr *mp0, lki_ptr *controlp, int *flagsp);
    /* v6: fd-free socket send; the endpoint's native thread may use the held
     * socket after dropping the guest CPU token, without the kproc fd table. */
    int   (*sosend)(lki_ptr so, lki_ptr to, lki_ptr uio, lki_ptr top,
                    lki_ptr control, int flags, lki_ptr td);
/* The PS5 adapter's own sosend result: no mbufs without sleeping (nothing was consumed or sent).  No FreeBSD errno. */
#define LKL_SOSEND_NOMBUF (-1000)
    /* OPTIONAL (v4): `void m_freem(struct mbuf *)`, both tiers.  With the kabi mbuf_m_next/m_data/m_len it lets core/net take the
     * ancillary data soreceive returns (IP_RECVDSTADDR = the real destination address, IP_RECVTTL/IPV6_HOPLIMIT) and free the
     * control mbuf chain.  NULL (or any of the three mbuf offsets ABSENT): receive asks for no control data and the guest's
     * IP_PKTINFO address falls back to the guest binding / BOOT's address. */
    void  (*m_freem)(lki_ptr m);
    void  (*soupcall_set)(lki_ptr so, int which, int (*func)(lki_ptr so, void *arg, int waitflag), void *arg);
    void  (*soupcall_clear)(lki_ptr so, int which);
    /* THUNK both tiers (K5): arm/clear the upcall of a LISTENING socket.  14.4: solisten_upcall_set(so, func, arg) (a
     * listener's so_rcv/so_snd are a union with the solisten fields, soupcall_set/clear would corrupt sol_lock);
     * 11.4: soupcall_set(so, SO_RCV, func, arg) / soupcall_clear(so, SO_RCV) when func is NULL. */
    void  (*solisten_upcall_set)(lki_ptr so, int (*func)(lki_ptr so, void *arg, int waitflag), void *arg);

    /* ---- Diagnostics (test builds only; kernel paths never print) ---------- */
    int   (*printf)(const char *fmt, ...);

    /* OPTIONAL (v4, took reserved[0]; an older loader leaves it NULL): `int thread_unwind_safe(void)` THUNK, both tiers (the layouts differ: 11.4/14.4
     * amd64 curthread fields).  Nonzero iff the calling FreeBSD thread may be abandoned from the middle of Linux code right now (the core's DEAD unwind of a
     * lease holder that never sleeps): td_critnest == 0 (a spin mutex implies a critical section), td_md.md_spinlock_count == 0, td_pinned == 0 and
     * td_intr_nesting_level == 0.  (td_locks counts non-spin locks only in INVARIANTS/WITNESS kernels, so it cannot be consulted; sleepable locks the core
     * itself holds around Linux code are counted by the core, lkl_host_unwind_inhibit().)  NULL: the core never unwinds a running lease holder (DEAD
     * keeps waking sleepers only), counted as lkl_host stats dead_unwind_blocked. */
    int   (*thread_unwind_safe)(void);

    /* OPTIONAL (v4, took reserved[0]; an older loader or a kernel without the LDT code leaves it NULL: modify_ldt writes then fail -ENOSYS): THUNK, both tiers.
     * `int ldt_set(void *td, u32 start, u32 num, const u64 *descs)`: overwrite entries [start, start+num) of the FreeBSD per-process LDT of td's process with
     * the 8-byte hardware descriptors (an all-zero entry is a null descriptor), allocating the process LDT on first use (14.4/11.4 amd64_set_ldt() over a
     * kernel-space struct i386_ldt_args).  Returns 0 or a positive errno (EINVAL: beyond machdep.max_ldt_segment, EACCES: a descriptor FreeBSD refuses).
     * td must be the calling thread (the call sets PCB_FULL_IRET on it).  May sleep (allocation, the all-CPU LDT rendezvous on a first LDT). */
    int   (*ldt_set)(void *td, lkl_u32 start, lkl_u32 num, const lkl_u64 *descs);

    /* OPTIONAL (v4, took reserved[0]; NULL = a kernel without ia32 compat, an older loader, the PS5 until its address is read from the dump): the ADDRESS of the
     * kernel function `ia32_syscall(struct trapframe *)`, the C handler of the `int $0x80` entry stub (`int0x80_syscall`; the `syscall` stub calls
     * `amd64_syscall` instead).  The core uses it only to recognise which stub a syscall entered through: the stub's `call` pushed its return address just
     * below the trapframe (`*(tf - 8)`), and the 5 bytes before it are `e8 rel32` to the handler.  Never called.  With it a 64-bit-mode `int $0x80` is the i386
     * ABI for set_thread_area / modify_ldt (docs/KERNEL_LKL_SEGMENT_ABI.md section 11); without it `int $0x80` keeps x86-64 semantics (plan 3.6 as before). */
    void  (*ia32_syscall)(void *tf);

    /* OPTIONAL (v4, took reserved[0]; an older loader, or a kernel table that has not been given the address yet (the PS5), leaves it NULL: the guest then gathers
     * its own boot entropy, ~2.4 s of lease-holding jitter loop in the first getrandom() caller): FreeBSD libkern `void arc4rand(void *ptr, u_int len, int reseed)`,
     * both tiers (11.4 and 14.4 export it with this signature; never blocks).  The host op random_bytes() calls it with reseed 0 for the 64 bytes that seed the
     * guest's crng (add_bootloader_randomness) before its userspace starts.  May be called with any lock state BOOT allows (it is called from the guest's boot
     * thread under the lease; it does not sleep). */
    void  (*arc4rand)(void *ptr, lkl_u32 len, int reseed);

    /* OPTIONAL (v4, took reserved[0]; an older loader and the PS5 leave it NULL: BOOT with LKL_BOOT_F_ONE_HOST_CPU then fails ENOTSUP and nothing else uses it):
     * FreeBSD `int cpuset_setthread(lwpid_t id, cpuset_t *mask)` (kern_cpuset.c), both tiers (11.4: `id_t id`; same ABI): restrict thread `id` (a td_tid) to the
     * CPUs of *mask.  The core calls it once per LKL kthread, on the thread itself at its start, when the BOOT asked for one host CPU; the mask buffer is
     * 256 bytes, zero but the one CPU bit (the kernel reads its own sizeof(cpuset_t) <= 256).  Endpoint processes and threads inherit from their creating
     * thread (sched_fork_thread), so they need no call of their own.  May sleep (takes the thread lock and cpuset locks).  Touches only LKL's own kthreads. */
    int   (*cpuset_setthread)(int id, void *mask);

    /* OPTIONAL (v4, took reserved[0..1]; an older loader and the PS5 leave both NULL: the i386 compat TLS base is then reported unavailable, ENOSYS/ESRCH to the
     * guest, and nothing else uses them): FreeBSD amd64 sys_machdep.c `void update_gdt_fsbase(struct thread *td, uint32_t base)` and `update_gdt_gsbase(...)`, global text
     * on 14.4 (segments.h), 11.4 and 11.0 (kernel symbol tables: artifacts/hostops-gdt-exports).  They write the 32-bit base of the thread's GUFS32 / GUGS32 descriptor
     * (index 2 / 3 of the per-CPU GDT) on the CURRENT CPU when td == curthread (what I386_SET_FSBASE / I386_SET_GSBASE do besides the pcb); for another thread they do
     * nothing; they also set PCB_FULL_IRET themselves (source: releng/11.0, 11.4 and 14.4 sys_machdep.c, identical bodies).  The core calls them on the thread that will run the compat code, before its next return to user mode.  Do not sleep; critical section inside. */
    void  (*update_gdt_fsbase)(void *td, lkl_u32 base);
    void  (*update_gdt_gsbase)(void *td, lkl_u32 base);

    /* ---- Shared-memory window of the socket bridge (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.7).  All OPTIONAL (v4, took reserved[0..4]; an older loader and
     * the PS5 until its addresses are read from the dump leave them NULL: the bridge then resets any connection that carries a shared-memory descriptor, nothing
     * else uses them). ------------------------------------------------------------------------------------------------------------------------------------- */
    /* RAW, uipc_shm.c, identical signature on 11.0, 11.4 and 14.4: `int shm_map(struct file *fp, size_t size, off_t offset, void **memp)` maps the DTYPE_SHM object into
     * kernel_map (wired, one object reference; the object cannot shrink while mapped) and returns its kernel address; `shm_unmap(fp, mem, size)` undoes it. */
    int  (*shm_map)(lki_ptr fp, lki_ulong size, lkl_s64 offset, void **memp);
    int  (*shm_unmap)(lki_ptr fp, void *mem, lki_ulong size);
    /* RAW, pmap_kextract(va): the physical address behind a kernel virtual address (the window page -> vm_page step with PHYS_TO_VM_PAGE). */
    lkl_u64 (*pmap_kextract)(lkl_u64 va);
    /* RAW, `struct mbuf *m_get2(int size, int how, short type, int flags)`: a control mbuf for kern_sendit (SCM_RIGHTS); exported on 11.x and 14.x (m_get is inline on 14). */
    lki_ptr (*m_get2)(int size, int how, short type, int flags);
    /* THUNK, both tiers (the layouts differ): 0 iff fp->f_type == DTYPE_SHM, then *size = shmfd->shm_size and bit 0 of *flags = (fp->f_flag & FWRITE); EINVAL otherwise.
     * No f_type/shmfd offsets enter the KABI. */
    int  (*shm_file_info)(lki_ptr fp, lkl_u64 *size, lkl_u32 *flags);

    /* OPTIONAL (v4, took reserved[0]; an older loader and the PS5 until it is bound leave it NULL: membarrier(2) QUERY then reports no command and every command is
     * EINVAL; nothing else uses it).  RAW, stock FreeBSD sys/smp.h `void smp_rendezvous(void (*setup)(void *), void (*action)(void *), void (*teardown)(void *), void *arg)`,
     * identical on 11.0, 11.4 and 14.4 (NULL setup/teardown are allowed; the action runs on every CPU in IPI context with interrupts disabled).  The core calls it with
     * `action` = an empty function and NULL others: every host CPU takes an IPI (a serialising event) before the call returns, which is what membarrier(2) must do to the
     * CPUs running the process's native threads.  Called from an endpoint's syscall context (a normal thread, no spin lock or critical section held); it sleeps for no
     * resource but spins until every CPU acknowledged (microseconds). */
    void  (*smp_rendezvous)(void (*setup)(void *), void (*action)(void *), void (*teardown)(void *), void *arg);
    /* Memfd objects (v4, took reserved[0..1] after smp_rendezvous; both OPTIONAL: without them a Linux memfd stays an ordinary Linux file).
     * THUNK, both tiers: creates an anonymous read-write DTYPE_SHM object (shm_open(SHM_ANON, O_RDWR, 0600): kern_shm_open on 11.x, kern_shm_open2 on 14.x)
     * in td's process and stores its descriptor in *fdp (the thunk reads td_retval itself); 0 or an errno. */
    int  (*shm_create)(lki_ptr td, int *fdp);
    /* RAW, vfs_syscalls.c, identical signature on 11.0, 11.4 and 14.4: `int kern_ftruncate(struct thread *td, int fd, off_t length)`. */
    int  (*kern_ftruncate)(lki_ptr td, int fd, lkl_s64 length);

    /* ---- Doorbell waiting (ONE kqueue thunk, core/dev/dev_gpu*.c; docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.6) ---------------------------------------------------------
     * OPTIONAL (v4, took the last reserved word; an older loader and the PS5 until its address is read from the dump leave it NULL: the GPU device is then not added,
     * lkl_dev_gpu_add() fails ENOSYS, nothing else uses it).  THUNK on both tiers: struct kevent / kevent_copyops / kern_kevent / kern_kqueue differ between 11.0, 11.4 and
     * 14.4, the core sees only the contract below.
     *
     * Who calls it: ONLY threads of the kproc "lkl" (the GPU worker and the GPU doorbell pump), always with their own td == curthread.  A kqueue descriptor lives in the descriptor
     * table of that process; both threads share it.  Never the LKL CPU-lease holder, never a controller or endpoint thread.  The kqueue is closed with kern_close by a thread of
     * the process (that drops every registration made on it).
     *
     * int kq_op(td, op, kqfd, fd, udata, ready, nready, timeout_ms).  Return value: >= 0 on success, or a NEGATED positive FreeBSD errno (-EBADF, -EINVAL, -ENOMEM, -EINTR ...);
     * what >= 0 means depends on `op`:
     *   LKL_KQ_CREATE            kern_kqueue(td): returns the new kqueue DESCRIPTOR (>= 0).  The thunk also registers, once, the wake-up event of the new kqueue: EVFILT_USER
     *                            ident LKL_KQ_WAKE_IDENT, EV_ADD|EV_CLEAR (so LKL_KQ_WAKE never allocates).  kqfd, fd, udata, ready are ignored.
     *   LKL_KQ_ADD_READ_ONESHOT  on kqueue `kqfd`: register EVFILT_READ|EV_ADD|EV_ONESHOT on descriptor `fd` with kevent.udata = `udata` (the core passes small integer COOKIES, never
     *                            pointers: the kernel only stores it).  Level semantics of kevent apply: if `fd` is readable (or at EOF) already the event is delivered by the
     *                            next WAIT.  The registration is removed when its event is delivered (ONESHOT).  Registering the same fd twice replaces the earlier registration
     *                            (EV_ADD).  `fd` may be a pipe, a socket or an eventfd (DTYPE_PIPE / DTYPE_SOCKET / DTYPE_EVENTFD).  Returns 0.
     *   LKL_KQ_DEL               EV_DELETE of the EVFILT_READ registration of `fd`; ENOENT (already delivered) is success.  An event already queued for it but not yet returned
     *                            by WAIT is dropped by the kernel (EV_DELETE removes the knote); the core nevertheless treats a late event as stale (cookies carry a
     *                            generation).  Returns 0.
     *   LKL_KQ_ADD_WRITE_ONESHOT and LKL_KQ_DEL_WRITE mirror ADD_READ_ONESHOT and DEL for EVFILT_WRITE. Older adapter tables return -EINVAL for an
     *                            unknown operation; callers that need write readiness must support that pairing.
     *   LKL_KQ_WAIT              kern_kevent(td, kqfd, no changes, ready, nready, timeout): sleeps in the kernel until at least one registered event is ready, LKL_KQ_WAKE was
     *                            triggered, or `timeout_ms` elapsed (timeout_ms < 0 = no timeout).  Stores up to `nready` events into `ready`, which is an ARRAY of that many
     *                            `struct lkl_kq_event` (a deliberate refinement of `void **`: the record carries the flags and the byte count) and returns the number stored (0 on
     *                            timeout or when woken by LKL_KQ_WAKE).  An EVFILT_USER wake-up is consumed silently (it counts for nothing in the return value).  Interrupted by
     *                            a signal -> -EINTR (the core retries).  Several threads may call ADD/DEL/WAKE on the kqueue while one thread sits in WAIT.
     *   LKL_KQ_WAKE              trigger the EVFILT_USER wake-up (NOTE_TRIGGER) of `kqfd`; a WAIT that is blocked or that starts later returns (the trigger stays pending until a WAIT
     *                            consumed it).  Never sleeps beyond kqueue locks.  fd, udata, ready ignored.  Returns 0.
     *   LKL_KQ_PROC_GONE         a probe, not a registration: `fd` is a process id.  Returns 1 when no process has that id or it is a zombie (exit1 finished: its address space
     *                            and descriptors are gone), 0 while it lives or is still exiting.  kqfd, udata, ready ignored.  Tables without it return -EINVAL (the caller then knows
     *                            nothing about the process).
     * Event record of WAIT: `udata` = the registered cookie; `data` = the number of bytes readable at the time (kevent.data; for an eventfd the counter, for a pipe the
     * bytes, for a socket the receive-buffer bytes); `flags` = LKL_KQ_EV_EOF if kevent.flags had EV_EOF (pipe: every write end closed; socket: peer closed / shut down for
     * reading), LKL_KQ_EV_ERROR if EV_ERROR (then `data` is the errno).  A pipe whose writer wrote and closed reports data > 0 AND EOF: that is "readable" (the core
     * completes fences), EOF with data == 0 is the "server is gone" signal. */
    int  (*kq_op)(lki_ptr td, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms);


    /* ---- Pipe / socketpair relay (v5; the relay of core/bridge, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md).  All three OPTIONAL: NULL = the relay is disabled (the code that
     * needs them fails ENOSYS, nothing else uses them); an older loader never fills them (a v4 loader is refused by the version check anyway), and the PS5 leaves them
     * NULL until their addresses are read from the dump.  RAW kernel functions, no thunk: the signatures below are IDENTICAL on 11.0, 11.4 and 14.4 (proven by a native
     * build of the interface test against each tier's own <sys/syscallsubr.h>, which calls every one of them with exactly these types).  They run on the CALLING thread:
     * td must be curthread, in a process that owns the descriptor table (the "lkl" kproc); like kern_preadv they return 0 or a POSITIVE FreeBSD errno (no thunk, no negation).
     *
     * `int kern_socketpair(struct thread *td, int domain, int type, int protocol, int *rsv)` (uipc_syscalls.c): creates two connected sockets and stores their descriptors in
     * rsv[0], rsv[1], where `rsv` is a KERNEL array of two ints (the syscall wrapper's copyout is not part of this function).  The core passes domain 1 (AF_UNIX), protocol 0 and
     * type SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC (all three flags are honoured by kern_socketpair on 11.0, 11.4 and 14.4: the descriptors come back non-blocking and
     * close-on-exec).  On failure rsv is untouched and no descriptor is left behind.  The descriptors live in td's process.
     *
     * `int kern_writev(struct thread *td, int fd, struct uio *auio)` and `int kern_readv(struct thread *td, int fd, struct uio *auio)` (sys_generic.c): write / read the descriptor's
     * current offset (not the p-variants of kern_pwritev / kern_preadv) from / into the uio.  `auio` is a struct uio * built by the caller EXACTLY like the uio of kern_preadv /
     * kern_pwritev above: uio_iov / uio_iovcnt / uio_resid describe KERNEL buffers, uio_segflg = UIO_SYSSPACE, uio_rw = UIO_WRITE (writev) or UIO_READ (readv), uio_td = td, uio_offset
     * unused for a pipe or socket.  On return uio_resid says how many bytes were NOT transferred (a partial transfer is a success: 0 is returned with uio_resid > 0; a transfer
     * that moved at least one byte and then stopped on ERESTART / EINTR / EWOULDBLOCK is also reported as success).  A non-blocking descriptor with nothing to read (readv) or no
     * room (writev) returns EAGAIN (== EWOULDBLOCK) without moving a byte; the core never sleeps in them.  A read at end of file (pipe: every write end closed; socket: peer closed)
     * returns 0 with uio_resid unchanged.  SIGPIPE: kern_writev on a pipe whose read end is gone, or on a socket whose peer is gone, returns EPIPE AFTER the kernel
     * has QUEUED SIGPIPE on td (dofilewrite for a pipe: tdsignal(td, SIGPIPE); soo_write for a socket, unless SO_NOSIGPIPE is set on it).  A kproc thread does not ignore or block SIGPIPE
     * (measured natively on 11.0, 11.4 and 14.4: the signal stays queued, nothing is delivered, the process survives), and a queued signal makes the thread's next interruptible
     * sleep (msleep / tsleep with PCATCH, e.g. a blocking read on the relay's descriptors or a kern_* call that sleeps) return ERESTART at once.  The relay therefore MUST set
     * SO_NOSIGPIPE (SOL_SOCKET, int 1) with the imported kern_setsockopt on both descriptors of every socketpair it creates, right after kern_socketpair, and MUST treat EPIPE as
     * the "peer closed" result, never retry it; with SO_NOSIGPIPE set an EPIPE write leaves nothing pending (proven natively).  Do not use kern_writev on a pipe from the relay (a pipe
     * has no SO_NOSIGPIPE: the EPIPE would leave SIGPIPE queued). */
    int  (*kern_socketpair)(lki_ptr td, int domain, int type, int protocol, int *rsv);
    int  (*kern_writev)(lki_ptr td, int fd, lki_ptr uio);
    int  (*kern_readv)(lki_ptr td, int fd, lki_ptr uio);

    /* v5 ABI reserve: [0] optionally supplies the native priority thunk; [1]
     * signals the native FreeBSD 11 process-exit emuldata backstop. */
    union {
        lkl_u64 reserved[4];
        struct {
            lkl_u64 earlier_reserved[2];
            /* Returns a live td with PROC_LOCK held, or NULL. pid -1 is a wildcard. */
            lki_ptr (*tdfind)(int tid, int pid);
            /* PS5 only (Sony BFS): int bfs_fbc_sync(void *fs) persists every dirty free-block-bitmap cache (fs NULL = all mounts), run after every batched host write that may allocate.  Needs a sleepable thread with no mutex or
             * spin lock held; the vnode lock is not required.  Returns 0 or the errno of the last processed entry.  NULL = no BFS on this target (the PS5 stage refuses a failed signature check). */
            int (*bfs_fbc_sync)(void *fs);
        };
    };

    /* v7, OPTIONAL (LKL_KIMPORTS_LOADER): the platform's host backend (lkl_host_backend.h), the one table behind /proc/host,
     * innerhostfs, binfmt_host and the LKL_CTL_HOST_* ops.  The FreeBSD loader points it at kmod/lkl_loader/lkl_hostbe.c's table, the PS5 stage at core/target/ps5/ps5_hostbe.c's; NULL = the guest sees no host (ENOSYS). */
    const struct lkl_host_backend *host_backend;

    /* v8, OPTIONAL (after the reserved block, like host_backend): the accessed bit of the FreeBSD targets (core/mm/mm_proj.c mm_young; memory-design 3.6.1).  THUNK in
     * kmod/lkl_loader: for every valid 4 KiB or 2 MiB leaf of [sva, eva) in `pmap` (an endpoint's struct pmap), atomically clear PG_A; returns 1 when one of them had it set,
     * 0 when none had.  It only TRIES the pmap lock (the caller holds a Linux PTE spinlock under the CPU lease: it must not sleep) and returns 1 ("used") when the lock is
     * busy: FreeBSD frees its page-table pages under that lock, so no walk is safe without it.  No invalidation (x86 Linux skips it too).  The PS5 walks its own tables
     * (core/target/ps5) and leaves this NULL. */
    int (*pmap_young)(lki_ptr pmap, lkl_u64 sva, lkl_u64 eva);

    /* v9: socket operations on the socket itself (no descriptor lookup), so core/net runs them on the calling guest thread, which has no descriptor table of
     * the sockets.  Kernel-space values; a FreeBSD errno.  so_sockaddr gives the local (peer 0) or remote (peer 1, ENOTCONN when not connected) name as a
     * malloc(M_SONAME) sockaddr for free_soname.  THUNKS on the FreeBSD tiers, adapters on the PS5 (core/target/ps5/ps5_ad_fdnet.c). */
    int   (*so_setsockopt)(lki_ptr so, int level, int name, const void *val, unsigned int valsize, lki_ptr td);
    int   (*so_getsockopt)(lki_ptr so, int level, int name, void *val, unsigned int *valsize, lki_ptr td);
    int   (*so_shutdown)(lki_ptr so, int how, lki_ptr td);
    int   (*so_sockaddr)(lki_ptr so, int peer, lki_ptr *sa);

    /* v10, a loader field like pmap_young and NULL on the PS5 like it: pmap_remove of many ranges with one TLB shootdown for all of them.  On return no CPU reaches a page
     * of the ranges.  FreeBSD interrupts every CPU that runs the pmap once per pmap_remove call, for each of the pages Linux swaps out. */
#define LKL_PMAP_RANGES 64u
    void  (*pmap_remove_ranges)(lki_ptr pmap, const struct lkl_pmap_range *range, unsigned int count);     /* at most LKL_PMAP_RANGES */

    /* v11, only from a loader built with LKL_CORE_TEST and asked for the console's CPU sharing (kmod/lkl_loader/lkl_tables.c), else NULL: the kernel's host operation of this name. */
    void  (*sleep_pri)(int site);
};

#define LKL_KIMPORTS_LEGACY_EMULDATA_EXIT 1u  /* index in reserved[] */

/* ---- Which imports a loader MUST fill ---------------------------------------------------------------------------
 * Every field of struct lkl_kimports above (all are pointers) is REQUIRED except those in LKL_KIMPORTS_OPTIONAL and LKL_KIMPORTS_LOADER.  INIT
 * rejects (EINVAL, state unchanged) a table with a NULL required field: calling NULL inside the kernel jumps to address
 * 0 (VM panic, K2 slot5).  The lists are checked against the struct by the static asserts below. */
#define LKL_KIMPORTS_OPTIONAL(X) X(printf) /* test builds only */ X(m_freem) X(thread_unwind_safe) X(ldt_set) X(ia32_syscall) X(arc4rand) X(cpuset_setthread) X(update_gdt_fsbase) X(update_gdt_gsbase) X(shm_map) X(shm_unmap) X(pmap_kextract) X(m_get2) X(shm_file_info) X(smp_rendezvous) X(shm_create) X(kern_ftruncate) X(kq_op) X(kern_socketpair) X(kern_writev) X(kern_readv) X(tdfind) X(bfs_fbc_sync)
/* The optional fields after the reserved block that the loader itself provides: no kernel symbol and no firmware table entry names them. */
#define LKL_KIMPORTS_LOADER(X) X(host_backend) X(pmap_young) X(pmap_remove_ranges) X(sleep_pri)
#define LKL_KIMPORTS_REQUIRED(X) \
    X(copyin) X(copyout) X(copyinstr) X(m_lkl) X(malloc) X(free) X(page_block_alloc) X(page_block_free) \
    X(PHYS_TO_VM_PAGE) X(kva_alloc) X(kva_free) X(pmap_qenter) X(pmap_qremove) X(kmem_malloc) X(kmem_free) \
    X(kernel_arena) X(_sleep) X(wakeup) X(wakeup_one) X(pause_sbt) X(mtx_init) X(mtx_destroy_) \
    X(mtx_lock_flags_) X(mtx_unlock_flags_) X(sx_init_flags) X(sx_destroy) X(sx_xlock_) X(sx_xunlock_) \
    X(sx_slock_) X(sx_sunlock_) X(critical_enter) X(critical_exit) X(kern_yield) X(callout_init) \
    X(callout_reset_sbt_on) X(callout_stop_safe) X(kern_clock_gettime) X(nanotime) X(nanouptime) X(ticks) \
    X(hz) X(mp_ncpus) X(kproc_create) X(kproc_kthread_add) X(kthread_exit) X(kproc_exit) X(pmap_enter) \
    X(pmap_remove) X(pmap_protect) X(vmspace_exec) X(vm_map_insert) X(vm_map_remove) X(vm_map_lock_) \
    X(vm_map_unlock_) X(vmspace_acquire_ref) X(vmspace_free) X(fork1) X(thread_lock_flags_) \
    X(mtx_unlock_spin_flags_) X(kern_thr_alloc) X(thread_cow_get) X(thread_cow_free) X(thread_free) \
    X(sched_fork_thread) X(kern_thr_exit) X(thread_single) X(endpoint_cred_set) X(cpu_fork_kthread_handler) \
    X(thread_alloc) X(cpu_copy_thread) X(thread_link) X(tidhash_add) X(sched_add) X(thread_exit) X(exit1) \
    X(kern_wait6) X(crhold) X(crfree) X(tdsignal) X(kern_sigaction) X(fpugetregs) X(fpusetregs) X(kern_openat) \
    X(kern_close) X(kern_preadv) X(kern_pwritev) X(kern_fsync) X(fget) X(finstall) X(cap_rights_init_) \
    X(fdrop) X(kern_socket) X(kern_bindat) X(kern_connectat) X(kern_listen) X(kern_accept) X(kern_sendit) \
    X(kern_recvit) X(kern_setsockopt) X(kern_getsockopt) X(kern_shutdown) X(kern_getsockname) \
    X(kern_getpeername) X(free_soname) X(kern_ioctl) X(sopoll) X(soreceive) X(sosend) X(soupcall_set) X(soupcall_clear) \
    X(solisten_upcall_set) X(so_setsockopt) X(so_getsockopt) X(so_shutdown) X(so_sockaddr)

#define LKI_COUNT_(f) + 1
_Static_assert(__builtin_offsetof(struct lkl_kimports, reserved) ==
               __builtin_offsetof(struct lkl_kimports, reserved0) + 4 + 8 * (0 LKL_KIMPORTS_REQUIRED(LKI_COUNT_) LKL_KIMPORTS_OPTIONAL(LKI_COUNT_) - 6),
               "LKL_KIMPORTS_REQUIRED/OPTIONAL must list every kimports field exactly once");
#undef LKI_COUNT_

/* Name of the first NULL required import, or 0 when the table is complete. */
static inline const char *lkl_kimports_first_missing(const struct lkl_kimports *k)
{
#define LKI_CHECK_(f) if (k->f == 0) return #f;
    LKL_KIMPORTS_REQUIRED(LKI_CHECK_)
#undef LKI_CHECK_
    return 0;
}

#endif /* LKL_KIMPORTS_H */
