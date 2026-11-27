/*
 * lkl_core_test_abi.h - test-only control ops (K1).  Present only when the blob
 * header has LKL_BLOB_F_CORE_TEST (built with LKL_CORE_TEST=1, default 0);
 * a production blob answers every op in this range with ENOSYS.
 * Pointers follow the call flags (LKL_CALL_KERNEL / LKL_CALL_USER); every struct
 * starts with u32 size (validated like the production ops).  Freestanding.
 *
 * Op-number map inside the LKL_CTL_TEST_BASE (0x1000) range:
 *   0x1000-0x1003  CoreSkeleton: core/entry/lkl_ctl_test.h (entry/vector tests)
 *   0x1010         HostOps (host-layer test op)
 *   0x1011         HostOps (net test op)
 *   0x1012         HostOps (core/mm projection test, core/mm/lkl_mm_selftest.h)
 *   0x1020-0x1022  this header (K1 acceptance: VFS, fault injection, stack)
 * Owner: Contract; implementation: CoreSkeleton.
 */
#ifndef LKL_CORE_TEST_ABI_H
#define LKL_CORE_TEST_ABI_H

#include "lkl_core_abi.h"

enum lkl_ctl_test_k1_op {
    LKL_CTL_TEST_VFS   = 0x1020,    /* struct lkl_ctl_test_vfs_args */
    LKL_CTL_TEST_FAULT = 0x1021,    /* struct lkl_ctl_test_fault_args */
    LKL_CTL_TEST_STACK = 0x1022,    /* struct lkl_ctl_test_stack_args */
    LKL_CTL_TEST_LEASE = 0x1023,    /* struct lkl_ctl_test_lease_args */
    LKL_CTL_TEST_UNPROJECT = 0x1024, /* struct lkl_ctl_test_unproject_args */
    LKL_CTL_TEST_PROCFAIL = 0x1025, /* struct lkl_ctl_test_procfail_args */
    LKL_CTL_TEST_PROF = 0x1026,     /* struct lkl_ctl_test_prof_args */
    LKL_CTL_TEST_BALLOON = 0x1027   /* struct lkl_ctl_test_balloon_args */
};

/* --- PROCFAIL: force the next `count` creations to fail at one step of the native thread / process creation path (test blobs only) ----------------
 * The guest sees ordinary clone/fork failures (EAGAIN/ENOMEM); the core must stay RUNNING and leak nothing.  Steps follow the creation order. */
enum {
    LKL_TEST_PROCFAIL_NONE            = 0,
    LKL_TEST_PROCFAIL_THREAD_ALLOC    = 1,  /* NEW_THREAD: kern_thr_alloc refused (nothing created yet) */
    LKL_TEST_PROCFAIL_THREAD_START    = 2,  /* NEW_THREAD: the native thread started but failed before it bound the Linux task */
    LKL_TEST_PROCFAIL_THREAD_PUBLISH  = 3,  /* NEW_THREAD: failed AFTER the Linux task was bound (unbind path) */
    LKL_TEST_PROCFAIL_FORK_CREATE     = 4,  /* FORK_CHILD: lkl_endpoint_create refused before anything exists */
    LKL_TEST_PROCFAIL_FORK1           = 5,  /* new process: FreeBSD fork1 refused (spawn kthread) */
    LKL_TEST_PROCFAIL_PROC_PUBLISH    = 6,  /* new process started but failed AFTER the Linux task was bound (unbind + exit1 path) */
    LKL_TEST_PROCFAIL_STEPS           = 7
};
struct lkl_ctl_test_procfail_args {
    lkl_u32 size;
    lkl_u32 step;                   /* in: LKL_TEST_PROCFAIL_* (NONE clears every step) */
    lkl_u32 count;                  /* in: fail this many upcoming events of that step (0 clears the step) */
    lkl_u32 out_left;               /* out: events still armed at that step before this call */
    lkl_u64 out_hits[LKL_TEST_PROCFAIL_STEPS];   /* out: forced failures delivered so far, per step */
    lkl_u64 reserved[2];
};

/* --- VFS: host-syscall record run inside LKL (state RUNNING) ------------------- */
enum {
    LKL_TEST_VFS_STAT_READ            = 1,  /* mount root ro if needed; stat + read `path` into buffer */
    LKL_TEST_VFS_SCRATCH_WRITE_FSYNC  = 2   /* write buffer[0..in_len) to `path` on the scratch fs,
                                               fsync, read back into buffer */
};
struct lkl_ctl_test_vfs_args {
    lkl_u32 size;
    lkl_u32 mode;                   /* LKL_TEST_VFS_* */
    lkl_u32 flags;                  /* 0 */
    lkl_u32 in_len;                 /* WRITE_FSYNC: bytes of buffer to write (<= 4096) */
    char    path[256];              /* NUL terminated, inside LKL */
    lkl_u8  buffer[4096];           /* out for STAT_READ, in (and readback out) for WRITE_FSYNC */
    lkl_s32 out_linux_errno;        /* positive Linux errno of the failing step, 0 = ok */
    lkl_u32 out_bytes;              /* bytes read / read back */
    lkl_u32 out_mode;               /* st_mode from stat */
    lkl_u32 out_step;               /* 1-based failing step, 0 = ok */
    lkl_u64 out_size;               /* st_size from stat */
    lkl_u64 reserved[4];
};

/* --- FAULT: make LKL fail in a contained way ------------------------------------ */
enum {
    LKL_TEST_FAULT_BUG  = 1,        /* lkl_bug() */
    LKL_TEST_FAULT_NULL = 2,        /* NULL dereference in LKL code */
    LKL_TEST_FAULT_GP   = 3         /* non-canonical access: #GP */
};
struct lkl_ctl_test_fault_args {
    lkl_u32 size;
    lkl_u32 kind;                   /* LKL_TEST_FAULT_* */
    lkl_u32 flags;                  /* 0 */
    lkl_u32 reserved0;
    lkl_u64 out_dead_reason;        /* LKL_HOST_DEAD_* once the core is DEAD */
    lkl_u64 reserved[3];
};                                  /* returns 0 once the core is DEAD and the caller was unwound */

/* --- STACK: kthread stack watermark (plan 4.4) ----------------------------------- */
/* LKL_CTL_TEST_LEASE: set the ctl lease budget (budget_ms != 0) and/or hold the CPU lease asleep for hold_ms (a wedge: every other Linux entry waits).
 * While it is held a second `lklctl snapshot core` must fail with EBUSY after the budget, and a signal must free it at once (EINTR). */
enum {
    LKL_TEST_SPIN_NONE     = 0,     /* sleep holding the lease (the wedge of the ctl proof) */
    LKL_TEST_SPIN_PLAIN    = 1,     /* register loop: no kernel check point at all (RESIDUAL: DEAD cannot end it) */
    LKL_TEST_SPIN_IRQ      = 2,     /* arch_local_save_flags + arch_local_irq_restore loop = the bottom of every cpu_relax / spin_unlock_irqrestore / udelay loop */
    LKL_TEST_SPIN_INHIBIT  = 3,     /* as IRQ, inside lkl_host_unwind_inhibit(): a core-held sleepable lock; DEAD must refuse (counted) */
    LKL_TEST_SPIN_CRITICAL = 4      /* as IRQ, inside a FreeBSD critical section: the loader thunk must refuse (counted) */
};
struct lkl_ctl_test_lease_args {
    lkl_u32 size;
    lkl_u32 budget_ms;              /* in: new ctl lease budget (0 = unchanged) */
    lkl_u32 hold_ms;                /* in: take the lease and sleep this long holding it (0 = do not hold) */
    lkl_u32 spin_kind;              /* in: LKL_TEST_SPIN_*: with hold_ms, SPIN with the lease held for hold_ms instead of sleeping (a DEAD unwind must end it) */
    lkl_u64 reserved[2];
};
/* LKL_CTL_TEST_UNPROJECT: detach the native projection (vmproj) of the process whose Linux tgid is given from its Linux mm, the state a FAILED native exec leaves
 * (the slot2 snap hook): the task's next page fault gets -ENODEV from Linux.  It must be ended (SIGKILL, exit status 9), not resumed at the same rip for ever. */
struct lkl_ctl_test_unproject_args {
    lkl_u32 size;
    lkl_u32 linux_tgid;             /* in */
    lkl_u32 out_detached;           /* out: projections detached (0 = no such process / nothing attached) */
    lkl_u32 pad;
    lkl_u64 reserved[2];
};
struct lkl_ctl_test_stack_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 high_water_bytes;       /* max stack depth observed over the LKL kthreads */
    lkl_u64 stack_bytes;            /* kthread stack size */
    lkl_u64 entry_high_water_bytes; /* max depth observed on the per-task LKL stacks (syscall/fault entry stacks) */
    lkl_u64 entry_stack_bytes;      /* usable size of one per-task LKL stack */
    lkl_u64 reserved[2];
};

/* LKL_CTL_TEST_BALLOON: the controller's side of a lent window for the native VM tests (a stand-in for gpud's use of the memory): FILL writes a pattern derived from `seed` over [off, off+len) of guest RAM,
 * CHECK reads it back (out_mismatch = qwords that differ, out_first = byte offset of the first), HASH returns a checksum.  Every window of the range must be LENT (EPERM otherwise: a test can only touch what
 * the controller owns, never the guest's memory).  off/len are 8-byte aligned and within whole lent windows. */
#define LKL_TEST_BALLOON_FILL  1u
#define LKL_TEST_BALLOON_CHECK 2u
#define LKL_TEST_BALLOON_HASH  3u
struct lkl_ctl_test_balloon_args {
    lkl_u32 size;
    lkl_u32 cmd;                    /* LKL_TEST_BALLOON_* */
    lkl_u64 off, len;               /* guest RAM byte offsets (the lkl_balloon_run space) */
    lkl_u64 seed;
    lkl_u64 out_mismatch, out_first, out_hash;
    lkl_u64 reserved[2];
};

/* LKL_CTL_TEST_PROF: the lkl_prof event ring (core/include/lkl_prof.h): cmd 1 = clear and start recording, 0 = stop, 2 = read `count` records from `first`. */
#define LKL_TEST_PROF_STOP  0u
#define LKL_TEST_PROF_START 1u
#define LKL_TEST_PROF_READ  2u
#define LKL_TEST_PROF_MAXREC 96u
struct lkl_ctl_test_prof_rec {
    lkl_u64 tsc, who, arg;
    lkl_u32 cpu;
    lkl_u16 ev, pad;
};
struct lkl_ctl_test_prof_args {
    lkl_u32 size;
    lkl_u32 cmd;                    /* LKL_TEST_PROF_* */
    lkl_u32 first;                  /* READ: first record */
    lkl_u32 count;                  /* READ: records wanted (<= LKL_TEST_PROF_MAXREC) */
    lkl_u64 out_total;              /* events offered since START (> ring size: dropped) */
    lkl_u32 out_n;                  /* READ: records returned */
    lkl_u32 out_ring;               /* ring capacity */
    struct lkl_ctl_test_prof_rec rec[LKL_TEST_PROF_MAXREC];
};

#endif /* LKL_CORE_TEST_ABI_H */
