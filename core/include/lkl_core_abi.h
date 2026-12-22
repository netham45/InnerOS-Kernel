/*
 * lkl_core_abi.h - blob header, control-op numbers and argument structs.
 *
 * Shared by: the core blob (core/), the native loader (kmod/lkl_loader), the
 * PS5 payload and the user-space controller (lklctl).  Freestanding: no BSD,
 * no Linux, no libc headers.  LP64 little-endian x86-64 only.
 *
 * Owner: Contract.  Change only through Contract (bump LKL_CORE_ABI_VERSION on
 * any layout change; append-only within a version is NOT allowed, validators
 * compare versions for equality).  Spec: docs/KERNEL_LKL_PLAN.md section 2.0.
 */
#ifndef LKL_CORE_ABI_H
#define LKL_CORE_ABI_H

typedef unsigned char      lkl_u8;
typedef unsigned short     lkl_u16;
typedef unsigned int       lkl_u32;
typedef unsigned long long lkl_u64;
typedef signed int         lkl_s32;
typedef signed long long   lkl_s64;

_Static_assert(sizeof(void *) == 8, "LKL core ABI is LP64 only");
_Static_assert(sizeof(lkl_u64) == 8 && sizeof(lkl_u32) == 4, "type widths");

#define LKL_CORE_ABI_VERSION   2u

/* "LKLCORE\0" / "LKLINIT\0" as little-endian u64 */
#define LKL_BLOB_MAGIC         0x0045524F434C4B4CULL
#define LKL_INIT_ARGS_MAGIC    0x0054494E494C4B4CULL

/* Blob placement: base address handed to the loader must be aligned to this
 * (the core splits wired memory in 16 KiB blocks; the blob itself is 16 KiB
 * aligned and its total_size is a multiple of it). */
#define LKL_BLOB_ALIGN         16384u

/* ------------------------------------------------------------------ *
 * Blob image layout (file offset == memory offset from base):
 *
 *   [header][text+rodata][data][pristine copy of data][reloc table] | bss
 *    ^0                                                  image_size ^ ^ total_size
 *
 * The loader copies image_size bytes to base, zero-fills up to total_size,
 * maps [base, base+total_size) RWX, fills boot_copyin if needed (below) and
 * calls the entry points.  The image is linked at address 0; every pointer
 * is a R_X86_64_RELATIVE entry in the reloc table.  The first INIT
 * self-relocates (entries are position independent before that).
 *
 * RESET restores `data` from the pristine copy, re-applies the reloc table
 * for the data range and zeroes bss.
 * ------------------------------------------------------------------ */

struct lkl_reloc {                  /* R_X86_64_RELATIVE: *(u64*)(base+offset) = base + addend */
    lkl_u64 offset;
    lkl_u64 addend;
};

struct lkl_blob_header {
    /* identification: magic, version, size first */
    lkl_u64 magic;                  /* LKL_BLOB_MAGIC */
    lkl_u32 version;                /* LKL_CORE_ABI_VERSION */
    lkl_u32 size;                   /* sizeof(struct lkl_blob_header) */

    lkl_u32 flags;                  /* LKL_BLOB_F_* */
    lkl_u32 kimports_version;       /* LKL_KIMPORTS_VERSION the blob was built against */
    lkl_u32 kabi_version;           /* LKL_KABI_VERSION the blob was built against */
    lkl_u32 reserved0;

    /* memory layout (offsets from base) */
    lkl_u64 image_size;             /* bytes to copy from the file */
    lkl_u64 total_size;             /* bytes to allocate+map RWX (>= image_size, multiple of LKL_BLOB_ALIGN) */
    lkl_u64 align;                  /* required base alignment, == LKL_BLOB_ALIGN */
    lkl_u64 text_off,  text_size;   /* code + rodata */
    lkl_u64 data_off,  data_size;   /* initialised writable data (relocated in place) */
    lkl_u64 data_pristine_off;      /* unrelocated copy of data, data_size bytes (RESET source) */
    lkl_u64 bss_off,   bss_size;    /* zero-initialised, not in the file; RESET zeroes it */
    lkl_u64 reloc_off;              /* struct lkl_reloc[reloc_count] */
    lkl_u64 reloc_count;

    /* entry points: offsets from base, valid BEFORE relocation */
    lkl_u64 ctl_entry_off;          /* LKL_CTL_ENTRY_SYM: sysent sy_call; user-pointer calls */
    lkl_u64 kctl_entry_off;         /* LKL_KCTL_ENTRY_SYM: in-kernel direct call; kernel-pointer calls */

    /* loader-written slot (before the first INIT) */
    lkl_u64 boot_copyin;            /* address of the kernel copyin() (int (*)(const void*, void*, unsigned long)).
                                       Needed only when INIT arrives with user pointers (PS5);
                                       the native loader may leave it 0. Not used after INIT. */
    /* core-written (read-only for loaders) */
    lkl_u64 relocated_base;         /* 0 until INIT relocated the image, then the base address */

    /* core-internal state areas inside the image (offsets from base; informational
     * for tools and loaders; all in .bss unless noted).  imports = validated copy of
     * struct lkl_kimports, kabi = copy of struct lkl_kabi, log = console/log ring. */
    lkl_u64 imports_off, imports_size;
    lkl_u64 kabi_off,    kabi_size;
    lkl_u64 log_off,     log_size;

    lkl_u64 build_id[4];            /* opaque, informational */
    lkl_u64 booted_off;             /* offset of lkl_keep.booted (u32), read-only loader status before HOLD */
    lkl_u64 fini_step_off;          /* offset of lkl_keep.fini_step (u32); poll image_base + offset during FINI, not just the log ring before FINI.  Nonzero means last step entered, not completion; see ps5_stage.c FINI_STEP. */
    lkl_u64 reserved[6];            /* zero */
};

_Static_assert(sizeof(struct lkl_blob_header) % 8 == 0, "header is u64 aligned");
_Static_assert(sizeof(struct lkl_reloc) == 16, "reloc entry");

#define LKL_BLOB_F_CORE_TEST   0x1u /* built with LKL_CORE_TEST=1 (test-only ctl ops present) */

/* Entry-point signatures (SysV x86-64, offset from base + header.*_entry_off).
 *
 *   sy_call form (installed into a sysent slot by blob vectors; may also be
 *   installed by a loader as a plain syscall handler):
 *       int lkl_ctl_entry(void *td, struct lkl_sys_ctl_args *uap);
 *   In-kernel form (loader calling the blob directly, kernel pointers):
 *       int lkl_blob_ctl(void *td, unsigned int op, void *arg, unsigned int callflags);
 *
 * Both return a FreeBSD errno (0 = success); results come back in the arg
 * struct.  `td` is the caller's struct thread * (curthread).
 * Before INIT succeeded only LKL_CTL_INIT, LKL_CTL_STATE and
 * LKL_CTL_LIFECYCLE are accepted (others: ENXIO).
 */
#define LKL_CTL_ENTRY_SYM      "lkl_ctl_entry"
#define LKL_KCTL_ENTRY_SYM     "lkl_blob_ctl"

#define LKL_CALL_USER          0u   /* arg and every pointer inside it is a user pointer (copyin/copyout) */
#define LKL_CALL_KERNEL        1u   /* pointers are kernel pointers (direct access) */

/* sysent argument record for the LKL_SYS_CTL syscall.  FreeBSD amd64 passes
 * each syscall argument in an 8-byte register_t slot. */
struct lkl_sys_ctl_args {
    lkl_u32 op;                     /* LKL_CTL_* */
    lkl_u32 op_pad;
    void   *arg;                    /* per-op struct, user pointer */
};
_Static_assert(sizeof(struct lkl_sys_ctl_args) == 16, "sysent arg slots");

/* Default syscall slot for LKL_SYS_CTL: first of FreeBSD's reserved
 * "lkmnosys" block (11.4 and 14.4 syscalls.master).  The actual number is
 * chosen by the loader and passed in lkl_ctl_init_args.sys_ctl_num. */
#define LKL_SYS_CTL            210

/* FreeBSD errno values the core returns (identical on 11.4 and 14.4). */
#define LKL_EPERM      1
#define LKL_ENOENT     2
#define LKL_ESRCH      3
#define LKL_EINTR      4
#define LKL_ENOMEM     12
#define LKL_EFAULT     14
#define LKL_EBUSY      16
#define LKL_ENODEV     19
#define LKL_EINVAL     22
#define LKL_ENOSPC     28
#define LKL_ENXIO      6
#define LKL_EALREADY   37
#define LKL_EAGAIN     35
#define LKL_ENOSYS     78
#define LKL_ENOTSUP    45

/* ------------------------------------------------------------------ *
 * Control ops
 * ------------------------------------------------------------------ */
enum lkl_ctl_op {
    LKL_CTL_NONE       = 0,
    LKL_CTL_INIT       = 1,     /* struct lkl_ctl_init_args */
    LKL_CTL_BOOT       = 2,     /* struct lkl_ctl_boot_args */
    LKL_CTL_HALT       = 3,     /* struct lkl_ctl_halt_args */
    LKL_CTL_STATE      = 4,     /* struct lkl_ctl_state_args */
    LKL_CTL_SPAWN      = 5,     /* struct lkl_ctl_spawn_args */
    LKL_CTL_WAIT       = 6,     /* struct lkl_ctl_wait_args */
    LKL_CTL_LOG_READ   = 7,     /* struct lkl_ctl_log_read_args */
    LKL_CTL_SNAPSHOT   = 8,     /* struct lkl_ctl_snapshot_args */
    LKL_CTL_FRAME_READ = 9,     /* struct lkl_ctl_frame_read_args */
    LKL_CTL_RESET      = 10,    /* struct lkl_ctl_reset_args */
    LKL_CTL_ATTACH     = 11,    /* struct lkl_ctl_attach_args: install lkl_ctl_vec on the caller's process */
    LKL_CTL_LIFECYCLE  = 12,    /* struct lkl_ctl_lifecycle_args: unload/EBUSY query */
    LKL_CTL_CONSOLE    = 13,    /* struct lkl_ctl_console_args: stdio relay of tasks spawned with LKL_SPAWN_F_CONSOLE */
    LKL_CTL_BRIDGE     = 14,    /* struct lkl_ctl_bridge_args (lkl_bridge_abi.h): socket bridges to FreeBSD-side servers */
    LKL_CTL_DETACH     = 15,    /* struct lkl_ctl_detach_args: put the caller's process vector back to the native one (undo ATTACH) */
    LKL_CTL_PREPARE    = 16,    /* struct lkl_ctl_prepare_args: create the host layer (the kproc "lkl" and its anchor thread) in the CALLER's context, without booting */
    LKL_CTL_RAM        = 17,    /* struct lkl_ctl_ram_args: donate / return / query guest RAM that comes from physical memory the caller (the foreground app) owns (LKL_TARGET_RAM_DONATION targets; ENOSYS elsewhere) */
    LKL_CTL_RAMMAP     = 18,    /* struct lkl_ctl_rammap_args: map guest RAM frames into the CALLER's own address space (zero-copy export to the foreground app); LKL_TARGET_RAM_DONATION targets, ENOSYS elsewhere */
    LKL_CTL_DMEMPOOL   = 19,    /* struct lkl_ctl_dmempool_args: export a range of the CALLER's direct memory as a physical-run POOL the guest's host-visible blobs may be backed by (LKL_TARGET_DMEM_POOL targets, ENOSYS elsewhere) */
    LKL_CTL_BALLOON   = 20,    /* struct lkl_ctl_balloon_args: bound donor's GPU loan protocol */
    LKL_CTL_CPUSET    = 21,    /* struct lkl_ctl_cpuset_args: narrow the CALLING thread's CPU set (PS5 Game targets) */
    LKL_CTL_OP_MAX     = 22,
    /* 0x1000.. reserved for test-only ops; present only when the blob has
     * LKL_BLOB_F_CORE_TEST (built with LKL_CORE_TEST=1, default 0). */
    LKL_CTL_TEST_BASE  = 0x1000
};

/* Core states (LKL_CTL_STATE).  NONE = blob placed, INIT not yet done.
 * Plan K0: INIT leaves the core in BOOTING (tables validated, LKL not started). */
enum lkl_state {
    LKL_STATE_NONE     = 0,
    LKL_STATE_BOOTING  = 1,
    LKL_STATE_RUNNING  = 2,
    LKL_STATE_HALTING  = 3,
    LKL_STATE_HALTED   = 4,
    LKL_STATE_DEAD     = 5,
    LKL_STATE_SEALED   = 6   /* LIFECYCLE seal: unload in progress; every op except LIFECYCLE gives ENXIO */
};

/* Every arg struct starts with `size` (= sizeof the struct as the caller
 * compiled it); the core rejects size < its own sizeof with EINVAL and
 * ignores trailing bytes only within the same LKL_CORE_ABI_VERSION. */

/* --- INIT ---------------------------------------------------------
 * The loader supplies the import table and offset table.  Call semantics:
 *   - native loader: lkl_blob_ctl(curthread, LKL_CTL_INIT, &args, LKL_CALL_KERNEL)
 *     with kernel pointers, at kldload time or from its bootstrap syscall.
 *   - PS5 payload: LKL_SYS_CTL(LKL_CTL_INIT, &args) with user pointers; the
 *     core copies `args`, *kimports and *kabi in through
 *     blob_header.boot_copyin (which the payload set), then switches to
 *     kimports->copyin for everything else.
 * Validation order (no state change on failure, EINVAL): args magic/version/
 * size; kimports magic/version/size; kabi magic/version/size; required
 * imports non-NULL; kabi sizes consistent.  Already initialised: valid
 * identical call returns EALREADY, invalid returns EINVAL.
 * On success state = BOOTING. */
struct lkl_ctl_init_args {
    lkl_u64 magic;                  /* LKL_INIT_ARGS_MAGIC */
    lkl_u32 version;                /* LKL_CORE_ABI_VERSION */
    lkl_u32 size;
    lkl_u32 flags;                  /* LKL_INIT_F_* */
    lkl_u32 sys_ctl_num;            /* syscall number that dispatches to ctl_entry in the cloned vectors */
    const struct lkl_kimports *kimports;
    const struct lkl_kabi     *kabi;
    /* out */
    lkl_u32 out_state;              /* enum lkl_state after the call */
    lkl_u32 out_blob_version;
    lkl_u64 out_base;               /* relocated base address of the blob */
    lkl_u64 reserved[4];
};
#define LKL_INIT_F_NONE        0u

/* --- ATTACH --------------------------------------------------------
 * Requires INIT done.  Replaces the caller's process p_sysent with a
 * per-process clone of the native vector (lkl_ctl_vec) whose slot
 * sys_ctl_num dispatches to lkl_ctl_entry.  Native loader bootstrap
 * syscall calls this via lkl_blob_ctl(td, LKL_CTL_ATTACH, ...).  Idempotent. */
struct lkl_ctl_attach_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 out_already;            /* 1 if the process already had lkl_ctl_vec */
    lkl_u32 reserved;
};

/* --- DETACH ---------------------------------------------------------
 * Restores the CALLER's process vector to the native vector INIT cloned (lkl_keep.native_vec), only when the process currently runs on the core's ctl vector.
 * out_was_attached = 1 when it did, 0 when the process already ran on the native vector (idempotent, returns 0).  EINVAL: the process runs on some other vector.
 * Needed where the controller is not a process the core can wait for (the PS5 runtime process must hand its vector back before its loader step ends). */
struct lkl_ctl_detach_args {
    lkl_u32 size;
    lkl_u32 flags;                  /* 0 */
    lkl_u32 out_was_attached;
    lkl_u32 reserved;
};

/* --- PREPARE ---------------------------------------------------------
 * Requires INIT done, state BOOTING, no BOOT claimed, no host layer.  Runs lkl_host_init in the caller's context: the kproc "lkl" (forked from thread0) and the anchor thread
 * exist afterwards, the guest does not.  BOOT then adopts the host layer instead of creating it (so the process that BOOTs never creates a native process) and, on a target that
 * sets LKL_TARGET_BOOT_NEEDS_PREPARE (the PS5: the BOOT caller is the foreground app), refuses ENXIO without it.  HALT/RESET of a prepared, unbooted core tears the host layer down.
 * The host-layer options normally taken from the BOOT args come from here: BOOT's LKL_BOOT_F_ALLOC_AUDIT / ONE_HOST_CPU are ignored once prepared. */
#define LKL_PREPARE_F_ALLOC_AUDIT  0x1u
#define LKL_PREPARE_F_ONE_HOST_CPU 0x2u
struct lkl_ctl_prepare_args {
    lkl_u32 size;
    lkl_u32 flags;                  /* LKL_PREPARE_F_* */
    lkl_u32 one_host_cpu;           /* with ONE_HOST_CPU: the host CPU */
    lkl_u32 reserved;
};

/* --- RAM (LKL_CTL_RAM) -----------------------------------------------
 * DONATE: the caller's own virtual extents (16 KiB aligned, lengths multiples of 16 KiB, at most LKL_RAM_MAX_EXTENTS) hold direct memory the caller allocated and mapped; the core
 *         accepts them all or none (errno), records the physical runs and takes the guest's RAM from them at BOOT.  Only before BOOT. The bound donor supplies the original SDK
 *         allocation offset (not a hardware PA); unregistered test donations have sdk_valid=0 and cannot resolve SDK GPU mappings.
 * RETURN: forget every donated run (EBUSY while a booted guest holds the RAM; HALT releases it first).
 * QUERY:  counters only.  Outputs are filled for every command. */
#define LKL_RAM_DONATE        1u
#define LKL_RAM_RETURN        2u
#define LKL_RAM_QUERY         3u
#define LKL_RAM_ARENA         4u   /* staged arena self-test on the DONATED runs without a guest: `count` = the step (LKL_RAM_ARENA_*), flags as below; one step per call so a failing platform call is localised */
#define LKL_RAM_F_LEAVES      0x1u /* DONATE: REFUSED (EOPNOTSUPP): a 2 MiB leaf in the kernel pmap cannot be removed again (pmap_remove_kernel_pde panics "Missing pt page"); kept only so old callers get a clean error */
#define LKL_RAM_F_DMAP        0x2u /* DONATE: the guest's RAM is addressed THROUGH THE DMAP (no kernel mapping at all): needs ONE physically contiguous run set covering BOOT's RAM; the DMAP must cover it write-back, or (the DMAP of direct memory is UC) the donated run must cover WHOLE 1 GiB-aligned GiB of UC leaves: the core then switches those PDPEs to write-back for the guest's lifetime and restores them at release/exit; Linux's vmalloc window moves to its own KVA (host op vmalloc_base).  BOOT fails (ENOMEM) when it cannot be honoured */
#define LKL_RAM_F_KLEAVES     0x4u /* DONATE: the kernel arena may use 2 MiB leaves; the core removes them itself (PDE cleared under the pmap lock, accounting and TLB repaired) because Sony's pmap_remove would panic (see LKL_RAM_F_LEAVES) */
#define LKL_RAM_ARENA_MAP     1u   /* kva_alloc a window and map every donated byte (no access); at most one arena at a time */
#define LKL_RAM_ARENA_TOUCH   2u   /* write one qword per 16 KiB group through the arena and read it back (the donated memory is the core's by now; contents are not preserved) */
#define LKL_RAM_ARENA_DMAP    3u   /* compare what the arena shows with the DMAP view of the same physical frames (the DMAP may not cover direct memory: a fault here is the answer, keep it its own step) */
#define LKL_RAM_ARENA_UNMAP   4u   /* remove the mapping and free the window */
#define LKL_RAM_ARENA_DMAPWALK 5u  /* READ-ONLY: walk the kernel page tables for the DMAP address of every donated run and report whether it is covered (present, writable, write-back, linear); never dereferences the DMAP, cannot fault */
#define LKL_RAM_PROBE         5u   /* READ-ONLY: for each of `count` (<= 8) 16 KiB-aligned VAs of the CALLER'S own address space, report how it is mapped: lvl[i] = 12 (4 KiB PTEs), 21 (2 MiB leaf), 30 (1 GiB leaf), 0 (not mapped); pte[i] = the raw entry (PTE0 of the group / the leaf PDE: V, RW, cache bits PWT/PCD/PAT, managed bit 0x400, NX ...); ext[i].len = the physical address it maps (0 when not mapped).  Never changes anything; usable before BOOT. Answers "what does the SDK's view of direct memory look like" (leaf or 4 KiB, write-back or not) */
#define LKL_RAM_MAX_EXTENTS   16u
struct lkl_ram_extent {
    lkl_u64 va;
    lkl_u64 len;
    lkl_u64 sdk_offset;           /* original direct allocation offset, never a hardware PA */
    lkl_u64 sdk_valid;            /* only the donor controller that allocated this extent sets 1 */
};
struct lkl_ctl_ram_args {
    lkl_u32 size;
    lkl_u32 cmd;                    /* LKL_RAM_* */
    lkl_u32 count;                  /* DONATE: extents used */
    lkl_u32 flags;                  /* 0 */
    struct lkl_ram_extent ext[LKL_RAM_MAX_EXTENTS];
    lkl_u64 donated;                /* out: donated bytes now in the table */
    lkl_u64 taken;                  /* out: bytes a booted guest holds */
    lkl_u32 nruns;                  /* out: physical runs in the table */
    lkl_u32 why;                    /* out: reason code of the most recent refusal (0 none; target-defined, PS5_RAM_WHY_*) */
    lkl_u64 why_va;                 /* out: where */
    lkl_u64 pte[8];                 /* out (PROBE): the raw entry of VA i */
    lkl_u32 lvl[8];                 /* out (PROBE): 12 / 21 / 30, or 0 when not mapped */
};

/* A balloon GET transfers one fully inflated 16 KiB donated guest group to
 * the bound donor; PUT is legal only after GPU retirement and SDK unmap.
 * TARGET is a pressure demand measured in 4 KiB Linux balloon pages.
 * QUERY reports the group whose pending deflate needs a PUT; UINT64_MAX
 * means none.  GET with guest_off=UINT64_MAX chooses any free group. */
#define LKL_BALLOON_TARGET 1u
#define LKL_BALLOON_GET    2u
#define LKL_BALLOON_PUT    3u
#define LKL_BALLOON_QUERY  4u
/* RUNS: a buffer the renderer exports to the guest needs ONE direct-memory range.  Guest RAM is one donation, so groups that are consecutive in guest RAM are a
 * contiguous range of direct memory.  GET_RUN lends `target_pages` consecutive groups (in; a count of 16 KiB groups, not pages) as one unit under ONE epoch:
 * guest_off / sdk_offset / pa out are the first group's (the run is contiguous in all three), actual_pages out = the groups lent.  PUT_RUN returns it
 * (guest_off, epoch, target_pages = groups in); EBUSY while an export (LKL_CTL_DMEMPOOL EXPORT_BO of the run's mapping) still pins it.  RUNS reports the longest
 * stretch of consecutive ready groups (target_pages out) and the ready groups (actual_pages out), in groups.  A core without these answers EINVAL. */
#define LKL_BALLOON_GET_RUN 5u
#define LKL_BALLOON_PUT_RUN 6u
#define LKL_BALLOON_RUNS    7u
/* TARGET with flags = LKL_BALLOON_F_STARVED: the GPU's allocations are failing for want of this memory.  The core then lets the GPU win for a minute (dev_balloon.c, BALLOON_STARVED_TICKS):
 * the cap rises from 25 % to 50 % of guest RAM, the hold / ceiling / MemAvailable guard do not refuse the raise, and only an OOM kill in the guest takes the balloon back.  A core without
 * the flag answers EINVAL: retry without it. */
#define LKL_BALLOON_F_STARVED 1u
struct lkl_ctl_balloon_args {
    lkl_u32 size;
    lkl_u32 cmd;
    lkl_u32 flags;                /* must be zero */
    lkl_u32 pad;                  /* must be zero */
    lkl_u64 target_pages;        /* TARGET in; QUERY out */
    lkl_u64 guest_off;           /* GET out (or UINT64_MAX in); PUT in */
    lkl_u64 sdk_offset;          /* GET out: original donor SDK allocation offset */
    lkl_u64 pa;                  /* GET out: verified physical address, not an SDK offset */
    lkl_u64 epoch;               /* GET out; PUT in */
    lkl_u64 room_pages;          /* QUERY out: pages the balloon could still grow by (what the guest can give now: MemAvailable above its floor plus a bounded swap allowance); UINT64_MAX when unknown */
    lkl_u64 actual_pages;        /* QUERY out: driver's reported actual */
};

/* --- CPUSET (LKL_CTL_CPUSET) -----------------------------------------
 * Narrow the CPU set of the CALLING thread, with the core's own cpuset_setthread (the call the core's kthreads use on themselves; ps5_cpu.inc), for a controller thread that may not make the kernel
 * call itself (the console refuses a payload's pthread_setaffinity_np and cpuset_setaffinity with EPERM: pf244, the Venus ring thread changed CPU 1800 times a second).  PS5 Game targets only
 * (LKL_TARGET_FIXED_CPU_SET; ENOSYS elsewhere); EPERM while the BOOT policy is `all` CPUs.  Any thread of the process may ask, for ITSELF only: nothing names another thread.
 * SET: `mask` = the CPUs wanted, USER numbering (bit n = CPU n of pthread_setaffinity_np: the Game CPUs are 0..12).  The core asks for  mask & the thread's own set & the Game CPUs & what the CPU-mode
 *      gate lets the thread run on (so never a System-only CPU 13-15, never the gated 9 / 11 for a class-0 thread), and keeps the old set (EINVAL) when that leaves fewer than LKL_TARGET_GAME_CORES_MIN CPUs
 *      (a thread on one CPU can stall) or none; a model it does not cover (an odd CPU-mode class) is EPERM.  A refused kernel call is EAGAIN with its FreeBSD errno in `kerrno`; the set is unchanged.
 * GET: nothing is asked.
 * Both: `mask` out = the calling thread's set afterwards (user numbering), `allowed` out = the CPUs a SET could use (the thread's set & Game & the gate), `kerrno` out = the errno of a refused kernel call. */
#define LKL_CPUSET_SET 1u
#define LKL_CPUSET_GET 2u
#define LKL_CPUSET_F_ONE_CPU 1u      /* SET may leave ONE CPU (the floor is 1, not LKL_TARGET_GAME_CORES_MIN): for a short-lived probe thread that moves itself from CPU to CPU to read what each one is */
struct lkl_ctl_cpuset_args {
    lkl_u32 size;
    lkl_u32 cmd;
    lkl_u64 mask;                /* SET in: wanted CPUs; out: the thread's set afterwards (user numbering) */
    lkl_u64 allowed;             /* out: the CPUs the core would let this thread use now (user numbering) */
    lkl_u32 kerrno;              /* out: FreeBSD errno of a refused kernel call, else 0 */
    lkl_u32 flags;               /* LKL_CPUSET_F_* (SET only); other bits must be zero */
};

/* --- RAMMAP (LKL_CTL_RAMMAP) -----------------------------------------
 * The BOUND controller process (the one whose process_exit handler is registered; EPERM from any other) maps guest RAM into ITS OWN address space at 4 KiB granularity through page tables the core owns
 * (docs/PS5_OWNED_PAGE_TABLES.md): no 16 KiB rounding, no owner-contiguity rule, no Sony pmap_enter / pmap_remove.  Needs the guest RAM reserved: that happens INSIDE the BOOT call (lkl_host_ram_reserve, before the
 * guest kernel starts); before it everything but QUERY / QUIESCE is ENXIO (6).  The mapping is the app's view of memory the GUEST owns: whatever Linux does with those pages is visible, nothing is copied.
 * WINDOW_OPEN:  `va` = a 1 GiB-aligned GiB of the caller's address space that the caller has GIVEN BACK (munmap of the reservation) and that nothing else holds: the core inserts its OWN object-less NONE/NONE vm entry over
 *        it (a range that is still held is EEXIST, nothing changes), so nothing can take the range, mprotect / madvise / fork cannot reach Sony's pmap through it and a fault in an untouched gap fails instead of entering
 *        a Sony page into our tables.  The caller never touches the range again (no munmap / mremap).  The entry is dropped at WINDOW_CLOSE, process exit and FINI and is parked, not released, across HALT.  The caller also
 *        keeps a live mapping of its own in the same 512 GiB beside the window (Sony frees a PDP page whose own entries have gone).  The core checks that the GiB's PDPE is EMPTY (EEXIST) and that another entry of the
 *        PDP page is live (ENOENT), then points that PDPE at a page directory it owns, taken from the page-table reserve (ENOMEM when it is empty; EOPNOTSUPP when no Sony table entry of a level has been seen yet to copy
 *        the flag bits from).  At most LKL_RAMMAP_MAX_WINDOWS windows are open at once (ENOMEM beyond).
 * WINDOW_CLOSE: `va` = the base of an open window (ENOENT otherwise).  The PDPE is put back to empty, invalidated on every CPU, and the window's tables are freed; every mapping inside the window goes with it.
 * MAP:   the segments (guest RAM byte offsets = the `physical_offset` space the projector uses, 4 KiB aligned, lengths multiples of 4 KiB, any frames: they need not be adjacent or aligned) are mapped back to back at `va`
 *        (4 KiB aligned, inside ONE open window, nothing mapped there) in the calling process, read-only unless LKL_RAMMAP_F_WRITE: write-back, user, unmanaged, never executable.  All or nothing; EEXIST when a page of the range is
 *        mapped already, ENOENT when no open window of the caller holds the range, ENOMEM when the byte budget (the mapped bytes of every call together: REAL bytes, LKL_RAMMAP_MAX_BYTES) or the call table or the page-table
 *        reserve cannot take it.  One call may carry LKL_RAMMAP_MAX_SEGS segments.
 * UNMAP: remove exactly the mapping that was made at `va` (whole range; the page tables it leaves empty are freed).  HALT and the process-exit handler close every window BEFORE the guest's RAM is released and before
 *        Sony can tear the process's address space down.
 * QUERY: counters only; `quiesce` (out) = the barrier state below.
 * QUIESCE barrier (PS5; docs/PS5_ZERO_STAGING_BACKING.md "HALT barrier"): the app that serves the guest's in-place backing (gpud) cannot be seen by the core, but HALT must not revoke the mappings while one of its
 * workers may still be inside a transfer through them.  ARM (once, after its self-test passed) registers the calling process.  From then on, while HALT is about to release the guest's RAM and that
 * process still holds mappings, the core sets the state REQUESTED and WAITS (bounded; HALT returns EBUSY and may be retried, no mapping is revoked) until the process answers DONE.  DONE is accepted
 * only from the armed process and only when it holds NO live mapping any more (the core checks: EBUSY otherwise) = the barrier is a proof, not a promise.  FAIL records that the process could not quiesce
 * (the state shows FAILED; HALT keeps waiting / returns EBUSY).  A HALT that runs because the controller process is exiting (the process-exit handler) does not wait: the process is being destroyed.
 * `quiesce` bits (out of every RAMMAP call): 1 armed, 2 requested (HALT is waiting for DONE), 4 done, 8 failed. */
#define LKL_RAMMAP_MAP        1u
#define LKL_RAMMAP_UNMAP      2u
#define LKL_RAMMAP_QUERY      3u
#define LKL_RAMMAP_QUIESCE_ARM  4u
#define LKL_RAMMAP_QUIESCE_DONE 5u
#define LKL_RAMMAP_QUIESCE_FAIL 6u
#define LKL_RAMMAP_WINDOW_OPEN  7u
#define LKL_RAMMAP_WINDOW_CLOSE 8u
#define LKL_RAMMAP_Q_ARMED      1u
#define LKL_RAMMAP_Q_REQUESTED  2u
#define LKL_RAMMAP_Q_DONE       4u
#define LKL_RAMMAP_Q_FAILED     8u
#define LKL_RAMMAP_F_WRITE    0x1u
#define LKL_RAMMAP_MAX_SEGS   64u
#define LKL_RAMMAP_MAX_WINDOWS 4u                  /* open windows at once (4 GiB of VA); the byte budget below is what bounds the memory */
#define LKL_RAMMAP_WINDOW_BYTES (1ull << 30)
#define LKL_RAMMAP_MAX_BYTES  (1ull << 30)         /* real bytes mapped at once, all calls together */
struct lkl_rammap_seg {
    lkl_u64 frame_off;
    lkl_u64 len;
};
struct lkl_ctl_rammap_args {
    lkl_u32 size;
    lkl_u32 cmd;                    /* LKL_RAMMAP_* */
    lkl_u32 flags;                  /* LKL_RAMMAP_F_* (MAP) */
    lkl_u32 count;                  /* MAP: segments used */
    lkl_u64 va;
    struct lkl_rammap_seg seg[LKL_RAMMAP_MAX_SEGS];
    lkl_u64 mapped_bytes;           /* out: real bytes the live mappings hold now (all callers) */
    lkl_u32 nmaps;                  /* out: live mappings (calls) */
    lkl_u32 quiesce;                /* out: LKL_RAMMAP_Q_* (the barrier state) */
    lkl_u32 nwindows;               /* out: open windows */
    lkl_u32 pt_pages;               /* out: page-table pages the open windows hold */
};

/* --- DMEMPOOL (LKL_CTL_DMEMPOOL) -------------------------------------
 * EXPORT:  [va, va + len) in the CALLER's own address space (16 KiB aligned, len a multiple of 16 KiB) must be direct memory the caller allocated and mapped (every page present, writable, plain,
 *          write-back, 16 KiB-aligned physical memory the kernel's page allocator does not own: the walk DONATE uses).  The core records the physical runs (nothing is mapped, no page-table page
 *          is used) and returns a nonzero 64-bit `handle` (generation << 16 | slot).  The caller must be the BOUND controller process (EPERM otherwise).  Refusals: EINVAL (arguments, not plain), EFAULT (not
 *          mapped), ENOTSUP (not write-back), EPERM (kernel RAM / not the controller), EEXIST (overlaps a donation or another pool), EFBIG (more than LKL_DMEMPOOL_MAX_RUNS runs, LKL_DMEMPOOL_MAX_BYTES bytes,
 *          LKL_DMEMPOOL_MAX_POOLS pools).  `nruns` = the pool's runs, `pool_bytes` = bytes exported now.
 * RELEASE: forget the pool `handle`.  EBUSY while a guest blob slot still maps it (UNMAP/UNREF it first), ENOENT for a stale handle, EPERM for another process.
 * QUERY:   counters only.
 * BUSY:    `nslots` = the guest blob slots (live, or revoked but not yet unmapped) that map the pool `handle` anywhere in the byte range [va, va + len) of the POOL (va = a pool offset, not an address; both 16 KiB
 *          multiples, len != 0, the range inside the pool): 0 means no guest mapping can still reach those bytes, so the owner may recycle them.  A guest that mapped a blob keeps the mapping when the
 *          server's connection dies (the blob is stale, not gone): the owner must not recycle a slice before BUSY says 0 (or HALT).  EPERM for another process, ENOENT for a stale handle, EINVAL for a bad range.
 * Lifetime: the VA range must stay mapped until RELEASE returned 0 or the core is HALTed / the controller exited: HALT and the process-exit handler drop every slot and pool BEFORE the kernel frees the
 * memory (the donation's ordering).  A guest blob slot over a pool slice is mapped write-back, resolved by physical address; it has no descriptor (no S2 export, no scanout, no kernel address). */
/* EXPORT_BO registers one independently owned contiguous BO, with the same validation
 * and lifetime as EXPORT. Its handles use the same window/RELEASE/BUSY operations.
 * QUERY_BO probes support and reports registration count, bytes and mapped slots
 * for BOs only. The separate BO table has a 4 GiB aggregate byte limit. */
#define LKL_DMEMPOOL_EXPORT   1u
#define LKL_DMEMPOOL_RELEASE  2u
#define LKL_DMEMPOOL_QUERY    3u
#define LKL_DMEMPOOL_BUSY     4u
#define LKL_DMEMPOOL_EXPORT_BO 5u
#define LKL_DMEMPOOL_QUERY_BO  6u
#define LKL_DMEMPOOL_MAX_RUNS  64u
#define LKL_DMEMPOOL_MAX_POOLS 8u
#define LKL_DMEMPOOL_MAX_BYTES (4ull << 30)
#define LKL_DMEMPOOL_MAX_BOS   16384u
struct lkl_ctl_dmempool_args {
    lkl_u32 size;
    lkl_u32 cmd;                    /* LKL_DMEMPOOL_* */
    lkl_u32 flags;                  /* must be 0 */
    lkl_u32 pad;
    lkl_u64 va;                     /* EXPORT */
    lkl_u64 len;                    /* EXPORT */
    lkl_u64 handle;                 /* EXPORT out, RELEASE in */
    lkl_u64 pool_bytes;             /* out: bytes exported now (all pools) */
    lkl_u32 npools;                 /* out: live pools */
    lkl_u32 nslots;                 /* out: guest blob slots that map a pool */
    lkl_u32 nruns;                  /* out: runs of the pool just exported */
    lkl_u32 why;                    /* out: reason code of the most recent refusal (target-defined, PS5_RAM_WHY_*) */
    lkl_u64 why_va;                 /* out: where */
};

/* --- LIFECYCLE -----------------------------------------------------
 * Callable in every state, including before INIT (reports zeros, unload_ok=1).
 * Counters cover everything that can still execute blob code. */
#define LKL_LC_SEAL            0x1u /* if unload_ok: atomically set SEALED and return 0, else EBUSY (nothing changed) */
#define LKL_LC_UNSEAL          0x2u /* SEALED -> previous state (loader aborts its unload) */
struct lkl_ctl_lifecycle_args {
    lkl_u32 size;
    lkl_u32 flags;                  /* LKL_LC_* */
    /* out */
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 unload_ok;              /* 1 iff every counter below is 0 and state in {NONE, BOOTING(no BOOT), HALTED, DEAD-drained} */
    lkl_u32 nproc_vec;              /* processes whose p_sysent is a blob vector (controllers, endpoints, zombies) */
    lkl_u32 nkthread;               /* LKL kthreads (kproc "lkl") alive */
    lkl_u32 ncallout;               /* armed callouts */
    lkl_u32 nupcall;                /* armed socket upcalls */
    lkl_u32 nin_blob;               /* threads currently executing inside a blob entry (excl. the caller) */
    lkl_u32 kproc_pid;              /* out: pid of the kproc "lkl" (its descriptor table holds the core's native fds: KERN_PROC_FILEDESC truth for the fd ledger), 0 if none */
    lkl_u32 reserved[2];
    lkl_u64 mem_wired_bytes;        /* wired kernel memory still owned by the core (M_LKL + RAM blocks) */
};

/* --- STATE --------------------------------------------------------- */
#define LKL_STATE_F_PID1_ORDERLY 0x1u /* PID 1 exited orderly in this boot; HALT is still required */
struct lkl_ctl_state_args {
    lkl_u32 size;
    lkl_u32 flags;                  /* out: LKL_STATE_F_* */
    lkl_u32 state;                  /* out: enum lkl_state */
    lkl_u32 dead_reason;            /* out: nonzero iff DEAD (core-defined code) */
    lkl_u64 boot_generation;        /* out: bumped by every BOOT and RESET */
    lkl_u64 booted;                 /* out: 1 while BOOT owns its claim (including after HALT), else 0 */
    /* out: the guest's CLOCK_MONOTONIC at this call, 0 unless RUNNING with its clocksource up.  A caller that brackets the call with its own
     * clock gets the offset between the two; measure it again about once a second, the two drift. */
    lkl_u64 guest_monotonic_ns;
};
#define LKL_STATE_GUEST_CLOCK 1      /* struct lkl_ctl_state_args.guest_monotonic_ns exists (was reserved) */

/* --- BOOT ---------------------------------------------------------
 * All pointers are caller-space pointers per the call flags. */
#define LKL_BOOT_MAX_DISKS     8
#define LKL_BOOT_F_DISK_RO     0x1u /* per disk */
#define LKL_BOOT_F_DISK_SWAP   0x2u /* dedicated writable raw device; initialize and enable swap before PID 1 */
#define LKL_BOOT_F_DISK_GROW   0x4u /* writable ext4 root only: grow the filesystem to the mounted device's capacity */
#define LKL_BOOT_F_DISK_STRIPED 0x8u /* host-only, variable-size sets of 1 MiB-striped backing files */
#define LKL_BOOT_STRIPE_BYTES (1u << 20)
#define LKL_BOOT_STRIPE_MIN_PARTS 8u
#define LKL_BOOT_STRIPE_MAX_PART_BYTES (8ull << 30)
#define LKL_BOOT_STRIPE_SMALL_PART_BYTES (2ull << 30) /* the 2 GiB layout (feature disk_stripe_v2): a part is two of the 1 GiB block-map windows Sony's BFS caches per file (docs/PS5_SWAP_LATENCY.md) */
/* Part files a session may open in all its striped disks.  Sony's BFS keeps its block-map cache for at most 128 files, volume-wide (docs/PS5_SWAP_LATENCY.md section 3); a session with 160 part files
 * (a 320 GiB root as 2 GiB parts) wedged every host write: 7 calls asleep in BFS (bfstmpbu, BfsClSs2, nsid1_wa), none completing.  BOOT refuses more than this, loudly, instead of stalling later;
 * the margin under 128 is for the files other programs hold. */
#define LKL_BOOT_STRIPE_MAX_FILES 120u
/* The part counts a stripe set of `size` bytes may have: every count from that of the 8 GiB layout (every set made before v2) to that of the 2 GiB layout (disk_stripe_v2 spreads a big disk over as many
 * parts as the file budget allows, so the part size is between 2 and 8 GiB), each at least LKL_BOOT_STRIPE_MIN_PARTS.  1 = `count` is one of them. */
static inline int lkl_boot_stripe_parts_ok(lkl_u64 size, lkl_u64 count)
{
    lkl_u64 old_layout, small_layout;

    if (size == 0)
        return 0;
    old_layout = (size - 1) / LKL_BOOT_STRIPE_MAX_PART_BYTES + 1;
    small_layout = (size - 1) / LKL_BOOT_STRIPE_SMALL_PART_BYTES + 1;
    if (old_layout < LKL_BOOT_STRIPE_MIN_PARTS)
        old_layout = LKL_BOOT_STRIPE_MIN_PARTS;
    if (small_layout < LKL_BOOT_STRIPE_MIN_PARTS)
        small_layout = LKL_BOOT_STRIPE_MIN_PARTS;
    return count >= old_layout && count <= small_layout;
}
#define LKL_BOOT_ERR_SWAP        92 /* FreeBSD EPROTO: mandatory swap initialization failed (see core log for disk, step and original errno) */
#define LKL_BOOT_MAX_MOUNTS    4
#define LKL_BOOT_MAX_XMOUNTS   24    /* lkl_ctl_boot_args.xmounts entries (B14: ostree / SteamOS root assembly) */
#define LKL_BOOT_MAX_CPUS     16u
/* lkl_ctl_boot_args.flags */
#define LKL_BOOT_F_MOUNT_ROOT  0x1u /* after the kernel started and before PID 1: make disks[root_disk] the Linux root
                                       (mount at /root, then chdir /root, MS_MOVE '.' onto '/', chroot '.', chdir '/'; see below) and mount the extra mounts */
#define LKL_BOOT_F_ALLOC_AUDIT 0x8u /* default off: remember every host-layer M_LKL allocation; HALT/RESET's host fini then writes one
                                       "core: LEAK p= n= k= a= b= ref=" log-ring line per allocation still outstanding (leak hunting;
                                       scripts/core-leak-symbolize.py).  Test blobs (LKL_CORE_TEST) audit always. */
#define LKL_BOOT_F_FASTCALL    0x10u /* default off: enable the raw-syscall fast table (clock_gettime/gettimeofday/time/getcpu/clock_getres answered by the
                                       core from the Linux vvar data without the Linux lease).  Opt-in until the VM equivalence and p50 runs pass on
                                       both tiers; the fast_* counters of SNAPSHOT core are always present */
#define LKL_BOOT_F_FASTIDENT   0x40u /* default off: enable the identity table (getpid/gettid/getppid/getuid/geteuid/getgid/getegid answered by the core from a
                                       per-task snapshot the Linux side publishes at the final release of each lease hold, without the Linux lease).
                                       Independent of FASTCALL.  Opt-in until the VM equivalence and benefit runs pass on both tiers; every lease
                                       grant/release then pays the gate stores, a task that asked for a snapshot pays one publication per hold.  The
                                       fast_ident_* counters of SNAPSHOT core are always present */
#define LKL_BOOT_F_FASTFUTEX   0x400u /* enable the token-free empty private futex-wake table; implicit on supported SMP blobs */
#define LKL_BOOT_F_TRACE       0x20u /* default off: record every Linux syscall (entry/exit, pid/tid, nr, result, TSC) and process fork/exec/exit events in a
                                       bounded ring read by LKL_SNAP_TRACE / `lklctl trace` (K7 syscall-correlation audit); one predictable branch when off */
#define LKL_BOOT_F_ONE_HOST_CPU 0x80u /* default off, opt-in, native tiers only (needs the optional kimport cpuset_setthread, else BOOT fails ENOTSUP): confine every
                                       LKL kthread (the anchor, the Linux kernel threads, the launcher) to ONE host CPU, lkl_ctl_boot_args.one_host_cpu (must be < mp_ncpus);
                                       endpoint processes and threads inherit it from their creating thread.  Mitigation for the stock-Wine XSAVEC dispatcher hazard
                                       (docs/KERNEL_LKL_KPI.md): all Linux threads then share one FreeBSD CPU (about 65% slower Firefox shots, wake-to-run ~3x faster).
                                       Recorded in LKL_SNAP_CORE boot_flags and host_one_cpu_plus1.  Never set on the PS5. */
#define LKL_BOOT_F_PERF        0x4u /* enable detailed vec entry, kernel slice and syscall timing (LKL_SNAP_PERF) */
#define LKL_BOOT_F_EARLY_MOUNTS 0x2u /* with MOUNT_ROOT: after the root switch mount the API filesystems a PID 1 expects:
                                       proc on /proc, sysfs on /sys, devtmpfs on /dev, devpts on /dev/pts
                                       ("newinstance,ptmxmode=0666,mode=0620"), cgroup2 on /sys/fs/cgroup (mkdir first;
                                       an existing or unwritable directory is fine, a failing mount is an error) */
#define LKL_BOOT_F_INITRD      0x100u /* ISO boot only: hand a host-owned copy of initrd_data to Linux's
                                        initramfs unpacker, then start PID 1 from that archive.  No root mount. */
#define LKL_BOOT_F_PAD_INPUT  0x200u /* default off: register virtio-input touchpad and gamepad for native pad events; keyboard/tablet remain scanout-driven */
#define LKL_BOOT_F_PS5_CPUS_ALL 0x800u /* PS5: use all 16 logical CPUs instead of the default 13 Game CPUs */
#define LKL_BOOT_F_NO_FASTFUTEX 0x1000u /* keep the private futex-wake table off (including on SMP); mutually exclusive with FASTFUTEX */
/* lkl_boot_mount.flags (the low bits are the Linux MS_* values) */
#define LKL_BOOT_MOUNT_F_RO      0x1u   /* read-only (implied when the disk is read-only) */
#define LKL_BOOT_MOUNT_F_NOSUID  0x2u
#define LKL_BOOT_MOUNT_F_NODEV   0x4u
#define LKL_BOOT_MOUNT_F_NOEXEC  0x8u
#define LKL_BOOT_MOUNT_F_MKDIR   0x100u /* mkdir -p the mount point first (needs a writable root) */
#define LKL_BOOT_MOUNT_PART_SHIFT 16    /* bits 16..23 of `flags`: the PARTITION of `disk` to mount (0 = the whole disk): /dev/vdXN (plan 3.15 / B12) */
#define LKL_BOOT_MOUNT_PART_MASK  0x00ff0000u
#define LKL_BOOT_MOUNT_PART(n)    ((lkl_u32)(n) << LKL_BOOT_MOUNT_PART_SHIFT)
#define LKL_BOOT_MOUNT_F_TMPFS   0x200u /* disk is ignored: mount a tmpfs (source "tmpfs", fstype forced to tmpfs); use it as a writable
                                           parent for a mount point that cannot be created in a read-only root */
struct lkl_boot_mount {             /* an extra filesystem, mounted after the root and before the root switch */
    lkl_u32 disk;                   /* index into disks[] (ignored with TMPFS) */
    lkl_u32 flags;                  /* LKL_BOOT_MOUNT_F_* */
    const char *fstype;             /* NUL terminated; NULL = "ext4" */
    const char *path;               /* absolute path inside the new root; must exist unless MKDIR (the root may be read-only) */
    const char *options;            /* filesystem data string (e.g. "umask=022"); NULL = none */
};

/* lkl_boot_xmount.flags: a mount by SOURCE STRING (plan 3.15, B14), for the root assembly a distribution's initramfs does that a block device + path cannot express: bind mounts
 * (ostree deployment, SteamOS offload directories), overlay (SteamOS /etc), erofs/composefs, tmpfs with options.  The low bits are the Linux MS_* values as for lkl_boot_mount. */
#define LKL_BOOT_XMOUNT_F_RO      0x1u
#define LKL_BOOT_XMOUNT_F_NOSUID  0x2u
#define LKL_BOOT_XMOUNT_F_NODEV   0x4u
#define LKL_BOOT_XMOUNT_F_NOEXEC  0x8u
#define LKL_BOOT_XMOUNT_F_BIND    0x100u    /* mount --bind SOURCE PATH (fstype ignored); with RO the bind is remounted read-only */
#define LKL_BOOT_XMOUNT_F_REC     0x200u    /* BIND: --rbind */
#define LKL_BOOT_XMOUNT_F_MKDIR   0x400u    /* mkdir -p PATH first (the pre-switch namespace is a writable ramfs outside /root) */
#define LKL_BOOT_XMOUNT_F_DISK    0x800u    /* SOURCE is ignored: the block device is disk `disk` partition PART(n) (0 = whole), as lkl_boot_mount */
#define LKL_BOOT_XMOUNT_F_PRIVATE 0x1000u   /* after the mount: make PATH a private mount (MS_PRIVATE) */
#define LKL_BOOT_XMOUNT_PART_SHIFT 16
#define LKL_BOOT_XMOUNT_PART_MASK  0x00ff0000u
#define LKL_BOOT_XMOUNT_PART(n)    ((lkl_u32)(n) << LKL_BOOT_XMOUNT_PART_SHIFT)
struct lkl_boot_xmount {            /* run in order after `mounts`, before the root switch; every path is ABSOLUTE in the pre-switch namespace (the root disk is at /root) */
    lkl_u32 flags;                  /* LKL_BOOT_XMOUNT_F_* | LKL_BOOT_XMOUNT_PART(n) */
    lkl_u32 disk;                   /* with DISK: index into disks[] */
    const char *source;             /* bind: the path to bind; otherwise the "device" string handed to mount(2) (e.g. "overlay", "/root/path/image.erofs"); NULL = "none" */
    const char *fstype;             /* NULL = none (bind) */
    const char *path;               /* the mount point, absolute */
    const char *options;            /* mount data string, NULL = none */
};

/* Caller-owned until BOOT returns. A set is a fixed-size logical extent
 * striped round-robin over its parts, each file <= 8 GiB. New sets append
 * without changing any previously assigned sector-to-file mapping. */
struct lkl_boot_stripe_set {
    lkl_u64 size;
    lkl_u32 part_count;
    lkl_u32 stripe_bytes;             /* 64 KiB, 256 KiB or 1 MiB, chosen per set */
    const lkl_s32 *fds;                /* caller-space array of open descriptors */
};

struct lkl_boot_disk {
    lkl_s32 fd;                     /* open descriptor of the controller (fget at BOOT, then
                                       finstall'ed into the kproc "lkl" table; the controller's
                                       own descriptor is left untouched and may be closed after
                                       BOOT returns) */
    lkl_u32 flags;                  /* LKL_BOOT_F_DISK_* */
    lkl_u64 size;                   /* capacity in bytes, REQUIRED nonzero multiple of 512
                                       (lklctl fstat()s the image; the core has no fstat import) */
    const struct lkl_boot_stripe_set *stripe_sets; /* caller space; NULL for a single file */
    lkl_u32 stripe_set_count;         /* zero for a single file */
};
#define LKL_BOOT_NETDEV_IPV4 1    /* lkl_ctl_boot_args.netdev_ipv4 exists */
#define LKL_BOOT_SND_F_REQUIRE_SERVER 0x1u   /* BOOT fails when the PulseAudio server is absent (default: the connection is made at the first PCM prepare) */
#define LKL_BOOT_GPU_F_REQUIRE_SERVER 0x1u   /* BOOT fails when the vtest server is absent or incompatible (default: the capset is read on first need) */
#define LKL_BOOT_GPU_F_SCANOUT_CRC    0x2u   /* with a scanout: crc64 every presented frame (lkl_gpu_stats.sc_crc; tests) */
#define LKL_BOOT_GPU_F_VIRGL          0x4u   /* opt in to host vrend GL capsets 1/2; Venus capset 4 remains available by default */
struct lkl_ctl_boot_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 ram_bytes;              /* LKL RAM, multiple of 16 KiB */
    const char *cmdline;            /* NUL terminated; NULL = default */
    const char *init_path;          /* PID 1 path inside the LKL rootfs; NULL = "/sbin/init" */
    const char *argv_buf;           /* argc NUL-terminated strings back to back (PID 1 argv) */
    lkl_u32 argv_len;
    lkl_u32 argc;
    const char *envp_buf;
    lkl_u32 envp_len;
    lkl_u32 envc;
    lkl_u32 ndisks;
    lkl_u32 reserved_net_count;     /* must be zero; former host port remap count */
    struct lkl_boot_disk disks[LKL_BOOT_MAX_DISKS];
    lkl_u8 reserved_net[384];       /* former port remap storage; reserved to preserve ABI offsets */
    lkl_u32 netdev;                 /* 0 = none, 1 = host-socket backend */
    /* Root filesystem (only with LKL_BOOT_F_MOUNT_ROOT).  LKL does not mount a "real" root by itself (arch/lkl
     * setup.c fs_setup: ramfs only), so BOOT does what a boot loader would: mount the root disk at /root, mount the extra
     * mounts below it, then switch root: chdir /root, MS_MOVE '.' onto '/', chroot '.', chdir '/' (not chroot-only: /root is no longer
     * reachable, e.g. /proc/self/exe after unshare(CLONE_NEWNS) without exec).  PID 1 and the launcher are created afterwards and inherit that
     * root through normal Linux fork semantics.  The root is read-only when its disk is. */
    lkl_u32 root_disk;              /* index into disks[] */
    const char *root_fstype;        /* NUL terminated; NULL = "ext4" */
    const struct lkl_boot_mount *mounts;
    lkl_u32 nmounts;                /* entries of `mounts` (<= LKL_BOOT_MAX_MOUNTS) */
    lkl_u32 lease_watchdog_ms;      /* 0 = off (default); else the core goes DEAD (LKL_HOST_DEAD_WATCHDOG) when one lease hold exceeds it; never kills anything */
    lkl_u8  netdev_ipv4[4];         /* the guest's own IPv4 address on eth0 (network byte order, 0.0.0.0 = not configured): reported as the
                                     * local address of datagrams received on wildcard-bound sockets (IP_PKTINFO); with netdev */
    lkl_u32 one_host_cpu;           /* with LKL_BOOT_F_ONE_HOST_CPU: the host CPU (FreeBSD cpuid, < mp_ncpus); otherwise ignored (was reserved32, zero) */
    /* virtio-gpu over a FreeBSD-side vtest server (core/dev/dev_gpu.c, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.9): the device exists iff gpu_name[0] != 0.  The device can only
     * be added before the kernel runs, hence BOOT. */
    lkl_s32 gpu_dirfd;              /* the vtest server's socket directory, a descriptor of the BOOT caller (the core keeps its own reference) */
    lkl_u32 gpu_flags;              /* LKL_BOOT_GPU_F_* */
    lkl_u32 gpu_max_contexts;       /* 0 = default */
    lkl_u32 gpu_region_mib;         /* host-visible blob region in MiB, 0 = default */
    char    gpu_name[104];          /* socket name relative to gpu_dirfd, NUL terminated */
    /* virtio-snd over a FreeBSD-side PulseAudio server (core/dev/dev_snd*.c, plan 3.12): the device exists iff snd_name[0] != 0 (BOOT only, like every device). */
    lkl_s32 snd_dirfd;              /* the server's socket directory, a descriptor of the BOOT caller (the core keeps its own reference) */
    lkl_u32 snd_flags;              /* LKL_BOOT_SND_F_* */
    char    snd_name[104];          /* socket name relative to snd_dirfd (e.g. "pulse/native"), NUL terminated */
    /* Distribution roots (plan 3.15, B12): stock distribution images are GPT disks and several (Fedora: btrfs subvolume `root`) need mount data.  Only with LKL_BOOT_F_MOUNT_ROOT. */
    lkl_u32 root_part;              /* 0 = the whole disk (default); N = partition N of root_disk (/dev/vdXN); extra mounts use LKL_BOOT_MOUNT_PART(n) in their flags */
    lkl_u32 root_reserved;          /* must be zero */
    const char *root_opts;          /* NUL terminated mount data string of the root filesystem (e.g. "subvol=root,compress=zstd:1"), at most LKL_BOOT_ROOT_OPTS_MAX-1 bytes; NULL = none */
    /* virtio-gpu KMS scanout (plan 3.20; needs gpu_name): num_scanouts = 1 with this mode, 0/0 = none (default).  gpu_scanout_hz: the headless presenter's frame rate, 0 = 60. */
    lkl_u32 gpu_scanout_w, gpu_scanout_h, gpu_scanout_hz;
    lkl_u32 gpu_scanout_pad;
    /* The outer compositor's Wayland socket (plan 3.20): the scanout is shown as a fullscreen window of it (instead of the headless presenter) iff gpu_wl_name[0] != 0. */
    lkl_s32 gpu_wl_dirfd;           /* the compositor's socket directory, a descriptor of the BOOT caller (the core keeps its own reference) */
    lkl_u32 gpu_wl_pad;
    char    gpu_wl_name[104];       /* socket name relative to gpu_wl_dirfd (e.g. "wayland-0"), NUL terminated */
    /* Root assembly by source-string mounts (plan 3.15, B14; only with LKL_BOOT_F_MOUNT_ROOT): run in order after `mounts`.  `newroot` is the directory the root switch moves onto / (default
     * "/root"; an absolute path of the pre-switch namespace, symlinks followed): an ostree deployment is `/root/ostree/boot.1/<os>/<csum>/0`, a SteamOS root is /root itself. */
    const struct lkl_boot_xmount *xmounts;
    lkl_u32 nxmounts;               /* <= LKL_BOOT_MAX_XMOUNTS */
    lkl_u32 xmounts_pad;            /* must be zero */
    const char *newroot;            /* NUL terminated, at most 127 bytes; NULL = "/root" */
    const void *initrd_data;        /* caller-space address of the ISO's unmodified initramfs bytes */
    lkl_u64 initrd_size;            /* nonzero only with LKL_BOOT_F_INITRD; at most 512 MiB */
    lkl_u32 ncpus;                  /* FreeBSD: requested Linux CPUs (0 or 1 is the default); PS5: must be zero, count follows the CPU-set flag */
    lkl_u32 ncpus_pad;
};
#define LKL_BOOT_XMOUNTS 1          /* lkl_ctl_boot_args.xmounts/newroot exist */
#define LKL_BOOT_ROOT_OPTS_MAX 192

/* --- HALT ---------------------------------------------------------- */
#define LKL_HALT_F_BOUND_BODY 0x1u  /* with timeout_ms != 0: timeout_ms also bounds the Linux halt body (default 60 s), so the whole HALT stays within about 2 x timeout_ms + the 2 s quiesce
                                       (the PS5 finalizer has to answer inside the 10 s FINI window of the loader); without it only the drain is bounded, as before */
#define LKL_HALT_F_FINALISE   0x2u  /* the caller is the module's FINI (PS5 finalizer): a core that never booted is torn down too (LKL_TARGET_HALT_UNBOOTED_READY otherwise keeps its prepared host layer) */
struct lkl_ctl_halt_args {
    lkl_u32 size;
    lkl_u32 flags;                  /* LKL_HALT_F_*; other bits are ignored */
    lkl_u32 timeout_ms;             /* 0 = core default */
    lkl_u32 reserved;
};

/* --- SPAWN / WAIT ---------------------------------------------------
 * SPAWN: Linux creates the process (plan 3.1).  out_pid is the Linux PID on
 * success; on failure out_linux_errno is the (positive) Linux errno and the
 * ctl return is 0.  A nonzero ctl return is a FreeBSD errno of the ctl call
 * itself (EINVAL, ENXIO, EFAULT, ...). */
/* lkl_ctl_spawn_args.flags */
#define LKL_SPAWN_F_CONSOLE  0x1u   /* fds 0/1/2 of the spawned task are the console rings (LKL_CTL_CONSOLE) */
struct lkl_ctl_spawn_args {
    lkl_u32 size;
    lkl_u32 flags;
    const char *path;               /* NUL terminated, path inside LKL */
    const char *argv_buf;
    lkl_u32 argv_len;
    lkl_u32 argc;
    const char *envp_buf;
    lkl_u32 envp_len;
    lkl_u32 envc;
    lkl_s32 out_pid;                /* out */
    lkl_s32 out_linux_errno;        /* out */
    lkl_u64 reserved[2];
};
struct lkl_ctl_wait_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_s32 pid;                    /* Linux pid (or -1) */
    lkl_s32 options;                /* Linux wait4 options */
    lkl_s32 out_pid;                /* out: Linux wait4 return value (>=0) */
    lkl_s32 out_linux_errno;        /* out: positive Linux errno, 0 on success */
    lkl_s32 out_status;             /* out: Linux wait status */
    lkl_s32 reserved0;
    lkl_u64 reserved[2];
};

/* Select the independent PF bulk ring; zero reads the ordinary text ring. */
#define LKL_LOG_READ_PF 0x1u
/* --- LOG_READ ------------------------------------------------------ */
struct lkl_ctl_log_read_args {
    lkl_u32 size;
    lkl_u32 flags;
    void   *buf;
    lkl_u32 buf_len;
    lkl_u32 reserved0;
    lkl_u64 cursor;                 /* in/out: pass 0 first, then the returned value */
    lkl_u32 out_len;                /* out: bytes written */
    lkl_u32 out_lost_bytes;         /* out: bytes overwritten between cursor and the oldest kept */
    lkl_u64 reserved[2];
};

/* --- CONSOLE ------------------------------------------------------- */
#define LKL_CONSOLE_READ_OUT 0x1u   /* read the stdout ring */
#define LKL_CONSOLE_READ_ERR 0x2u   /* read the stderr ring */
#define LKL_CONSOLE_WRITE_IN 0x4u   /* append to the stdin ring */
#define LKL_CONSOLE_HUP_IN   0x8u   /* close stdin (the task reads EOF) */
#define LKL_CONSOLE_TTY      0x10u  /* with WRITE_IN: append to the /dev/console tty input ring instead of the SPAWN stdin ring (no HUP) */
#define LKL_CONSOLE_WINSIZE  0x20u  /* alone: set the /dev/console tty window size to ws_* (TIOCSWINSZ inside LKL: SIGWINCH to the foreground group) */
struct lkl_ctl_console_args {
    lkl_u32 size;
    lkl_u32 flags;                  /* exactly one of READ_OUT / READ_ERR / WRITE_IN, optionally with HUP_IN; or HUP_IN alone; or WINSIZE alone */
    void   *buf;
    lkl_u32 buf_len;
    lkl_u32 out_len;                /* out: bytes copied / accepted */
    lkl_u32 timeout_ms;             /* READ: 0 = poll, else bounded sleep for data */
    lkl_u32 reserved0;
    lkl_u16 ws_rows, ws_cols;       /* WINSIZE: struct winsize ws_row / ws_col / ws_xpixel / ws_ypixel (zeros otherwise) */
    lkl_u16 ws_xpixel, ws_ypixel;
    lkl_u64 reserved;
};
_Static_assert(sizeof(struct lkl_ctl_console_args) == 48, "lkl_ctl_console_args layout");

/* --- SNAPSHOT ------------------------------------------------------ */
enum lkl_snapshot_kind {
    LKL_SNAP_CPU_ACCT  = 1,
    LKL_SNAP_EXT_USER  = 2,
    LKL_SNAP_CENSUS    = 3,
    LKL_SNAP_CORE      = 4,         /* struct lkl_snap_core: the core's counters (vec, proc, mm) */
    LKL_SNAP_TASKS     = 5,         /* struct lkl_snap_tasks: one lkl_snap_task per live endpoint thread */
    LKL_SNAP_NET       = 6,         /* struct lkl_snap_net: host-socket counters (core/net) */
    LKL_SNAP_LEASE     = 7,         /* struct lkl_snap_lease: CPU-lease watchdog and hold histogram (core/entry/lease.c) */
    LKL_SNAP_BUILD     = 8,         /* struct lkl_snap_build: the running blob's own identity (header build_id, versions) */
    LKL_SNAP_PERF      = 9,         /* struct lkl_snap_perf: per-phase vec entry timing (BOOT flag LKL_BOOT_F_PERF) */
    LKL_SNAP_TRACE     = 10,        /* struct lkl_snap_trace + events */
    LKL_SNAP_IRQ_TIMER = 11,        /* existing kernel IRQ/softirq and host timer accounting */
    LKL_SNAP_USBIP     = 12         /* struct lkl_snap_usbip: the host's USB devices over USB/IP (core/dev/dev_usbip.c) */
};

#define LKL_SNAP_USBIP_VERSION 1u
/* LKL_SNAP_USBIP: only counters; zeros while the core is not built with USB/IP or not running it. */
struct lkl_snap_usbip {
    lkl_u32 size, version;          /* version 1 */
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 connected;              /* 1: the last round got usbipd's device list */
    lkl_u64 lists;                  /* device lists received */
    lkl_u64 refused;                /* connection attempts refused (no usbipd) */
    lkl_u64 list_failed;            /* other failed list exchanges */
    lkl_u64 imports, import_failed;
    lkl_u64 attaches, detaches;     /* events the guest received */
    lkl_u64 gone;                   /* imports that left the list, or lost usbipd */
    lkl_u64 closed;                 /* sockets the guest released */
    lkl_u32 live;                   /* imports held and listed */
    lkl_u32 last_error;             /* FreeBSD errno of the last failed exchange */
    lkl_u64 reserved[8];
};

#define LKL_SNAP_NET_VERSION 1u
/* LKL_SNAP_NET: only counters; zeros while the net layer is not up.  Read-only, never calls into Linux. */
struct lkl_snap_net {
    lkl_u32 size, version;          /* version 1 */
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 flags;                  /* 0 */
    lkl_u64 created, accepted, closed;
    lkl_u64 sent_bytes, received_bytes;
    lkl_u64 calls, errors;
    lkl_u64 readiness_wakeups;      /* socket upcalls that raised the net irq source */
    lkl_u32 sockets_live;
    lkl_u32 upcalls_armed;          /* soupcall_set minus soupcall_clear */
    lkl_u64 reserved[8];
};

#define LKL_SNAP_BUILD_VERSION 1u
/* LKL_SNAP_BUILD: filled from the blob's own header (lkl_blob_header), readable in any state after INIT.  build_id is the
 * packer's identity (SHA-256 of the canonical manifest, see core/build/pack.py); the blob file hash is verified separately. */
struct lkl_snap_build {
    lkl_u32 size, version;          /* version 1 */
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 flags;                  /* 0 */
    lkl_u64 build_id[4];            /* lkl_blob_header.build_id */
    lkl_u32 blob_flags;             /* lkl_blob_header.flags (LKL_BLOB_F_*) */
    lkl_u32 core_abi_version;       /* LKL_CORE_ABI_VERSION */
    lkl_u32 kimports_version;       /* LKL_KIMPORTS_VERSION the blob was built against */
    lkl_u32 kabi_version;           /* LKL_KABI_VERSION the blob was built against */
    lkl_u64 reserved[8];
};

/* --- LKL_SNAP_TRACE: syscall + process-lifecycle trace ring ------------------------------------------------------------ */
#define LKL_SNAP_TRACE_VERSION 1u
#define LKL_TRACE_F_ON         0x1u     /* lkl_snap_trace.flags: BOOT had LKL_BOOT_F_TRACE */
enum lkl_trace_type {
    LKL_TRACE_SYSCALL = 1,              /* one record per Linux syscall, written when it returns to user mode */
    LKL_TRACE_FORK    = 2,              /* a Linux fork/vfork/clone-without-CLONE_THREAD created a child process */
    LKL_TRACE_EXEC    = 3,              /* execve completed in place (the new image runs) */
    LKL_TRACE_EXIT    = 4,              /* the Linux task reported EXIT (a thread, or a whole process when !THREAD) */
    LKL_TRACE_FAULT   = 5               /* a native fault ended the process: it exited with a fault signal (SIGSEGV/BUS/ILL/FPE/TRAP) right after the
                                           fault was delivered to Linux; value = the Linux signal, aux = fault address, nr = Linux trap number */
};
#define LKL_TRACE_FLAG_FAST     0x1u    /* SYSCALL served by the raw fast table (vec_fast), not by Linux */
#define LKL_TRACE_FLAG_NORETURN 0x2u    /* SYSCALL: the thread left (exit/exec path) instead of returning; value = 0 */
#define LKL_TRACE_FLAG_THREAD   0x4u    /* EXIT: a thread of a surviving process */
#define LKL_TRACE_FLAG_PATH_TAIL 0x8u   /* path[] holds only the LAST path_len bytes of a longer path (the basename survives) */
#define LKL_TRACE_FLAG_IA32     0x10u   /* SYSCALL: nr/result use the Linux i386 ABI */
#define LKL_TRACE_PATH_MAX      60u
struct lkl_trace_event {                /* 128 bytes */
    lkl_u64 seq;                        /* 1, 2, 3 ... gapless in the stream; a jump seen by a reader = events lost */
    lkl_u64 ts_entry;                   /* TSC ticks (rdtsc) at syscall entry / at the lifecycle event */
    lkl_u64 ts_exit;                    /* TSC ticks when the syscall returned to user mode (== ts_entry for other types) */
    lkl_s32 pid;                        /* Linux thread-group id of the acting task (FORK: the parent) */
    lkl_s32 tid;                        /* Linux task id */
    lkl_u32 type;                       /* enum lkl_trace_type */
    lkl_u32 flags;                      /* LKL_TRACE_FLAG_* */
    lkl_u32 nr;                         /* SYSCALL: Linux x86-64 or IA32 (flagged) number; FAULT: x86 trap number */
    lkl_u32 path_len;                   /* EXEC: bytes in path[] */
    lkl_s64 value;                      /* SYSCALL: raw result (rax, -errno on error); FORK: child tgid; EXIT: Linux wait status */
    lkl_s64 aux;                        /* FORK: the child's FreeBSD pid; FAULT: the faulting address */
    lkl_u8  path[LKL_TRACE_PATH_MAX];   /* EXEC: executable path as passed to execve (not NUL terminated) */
    lkl_u32 check;                      /* fold of every other word: a reader drops a record whose check fails (lapped writers) */
};
_Static_assert(sizeof(struct lkl_trace_event) == 128, "lkl_trace_event layout");
/* Reader: LKL_CTL_SNAPSHOT kind TRACE; args.reserved[0] in = first wanted seq (0 = the oldest kept), out = the next seq to ask for;
 * args.reserved[1] out = events between the request and the first returned one that were overwritten (lost).  The buffer receives a
 * struct lkl_snap_trace followed by `count` events.  Reading never consumes: the ring keeps the newest `ring_events`. */
struct lkl_snap_trace {
    lkl_u32 size, version;              /* version 1 */
    lkl_u32 state;                      /* enum lkl_state */
    lkl_u32 flags;                      /* LKL_TRACE_F_ON */
    lkl_u64 written;                    /* events ever written since BOOT (the last seq) */
    lkl_u64 overwritten;                /* written minus the ring capacity when positive: events no reader can get any more */
    lkl_u64 first_seq;                  /* oldest seq still in the ring (0 = empty) */
    lkl_u64 not_ready;                  /* reads that stopped at a slot a writer had not finished */
    lkl_u64 torn;                       /* records dropped by a reader because their check failed (never expected: slots are exclusive) */
    lkl_u32 ring_events;                /* capacity */
    lkl_u32 event_size;                 /* 128 */
    lkl_u32 count;                      /* events following this header */
    lkl_u32 pad;
    lkl_u64 dropped;                    /* events not recorded because their slot was still held by a writer a whole lap behind (no seq
                                           was consumed: the stream stays gapless; written + dropped = events produced) */
    lkl_u64 reserved[2];
};

#define LKL_SNAP_PERF_VERSION 1u
#define LKL_PERF_F_ON         0x1u      /* detailed entry profiling is active */
#define LKL_PERF_PHASES       5
#define LKL_PERF_HIST         48
enum lkl_perf_phase {
    LKL_PERF_PRE = 0,               /* lkl_dispatch entry -> before lkl_ext_user_*: register image build/setup */
    LKL_PERF_EXT = 1,               /* the whole lkl_ext_user_* call */
    LKL_PERF_LEASE_WAIT = 2,        /* kernel enter -> lease acquired stamp */
    LKL_PERF_LINUX = 3,             /* lease acquired -> released */
    LKL_PERF_POST = 4               /* after the call -> just before returning to user mode: result apply/regs write-back */
};
/* LKL_SNAP_PERF: counters only, readable in any state, zeros while the flag is off.  Hist bucket b = b significant bits of
 * TSC cycles ([2^(b-1), 2^b)). */
struct lkl_snap_perf {
    lkl_u32 size, version;          /* version 1 */
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 flags;                  /* LKL_PERF_F_* */
    lkl_u64 entries[3];             /* syscall, fault, other */
    lkl_u64 phase_sum[LKL_PERF_PHASES];
    lkl_u64 phase_max[LKL_PERF_PHASES];
    lkl_u64 phase_hist[LKL_PERF_PHASES][LKL_PERF_HIST];
    lkl_u64 reserved[8];
};

#define LKL_SNAP_LEASE_VERSION 3u      /* 3: appended the per-token records; the v2 prefix is unchanged */
#define LKL_LEASE_F_ARMED   0x1u        /* the watchdog knob is on */
#define LKL_LEASE_F_TRIPPED 0x2u
#define LKL_LEASE_F_HELD    0x4u        /* the lease is owned right now */
#define LKL_LEASE_KINDS     6           /* SYSCALL, FAULT, EXT_OTHER, IRQ, KTHREAD, IDLE */
#define LKL_LEASE_HIST      48
#define LKL_SNAP_LEASE_BASE_CPUS 8u   /* original v3 wire layout, including trailing counters */
#define LKL_SNAP_LEASE_MAX_CPUS LKL_BOOT_MAX_CPUS

/* Live state of one logical CPU's token. Only CPU 0 includes the shared FIFO in its sleeper count. */
struct lkl_snap_lease_cpu {
    lkl_u64 owner, count, sleepers, handoffs;
    lkl_u64 held_ms, held_cpu_ms, hold_hint, pc, caller_pc, switches;
    lkl_u64 hostop_ph, hostop_ip, hostop_a, hostop_b, hostop_ms;
    lkl_u64 irq_flags;
    lkl_s32 cur_pid;
    lkl_u32 cur_state, cur_key, holder_run_state;
    char cur_comm[16];
};

/* Cumulative per-token totals, TSC cycles for durations. The rq switch
 * window runs from sem_up(next) to runqueue unlock (accounting phase 56). */
struct lkl_snap_lease_cpu_acct {
    lkl_u64 gets, holds, held_tsc, waits, wait_tsc;
    lkl_u64 rq_switch_count, rq_switch_tsc, rq_switch_max_tsc;
};

/* LKL_SNAP_LEASE: the response size/version and host-side watchdog counters
 * are available before BOOT and after HALT; kernel fields are zero until
 * lkl_init has completed (and again after teardown). Hold histogram bucket b
 * counts holds of b significant bits of TSC cycles ([2^(b-1), 2^b)). */
struct lkl_snap_lease {
    lkl_u32 size, version;
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 flags;                  /* LKL_LEASE_F_* */
    lkl_u32 threshold_ms, pad;
    lkl_u64 samples, trips, max_live_held_ms;           /* watchdog sampler counters */
    lkl_u64 holds_total, held_tsc_total, max_tsc, max_kind, max_key, max_switches;   /* completed holds (cpu_acct holdhist, all kinds) */
    lkl_u64 kind_holds[LKL_LEASE_KINDS], kind_tsc[LKL_LEASE_KINDS];
    lkl_u64 hist_count[LKL_LEASE_HIST], hist_tsc[LKL_LEASE_HIST];     /* summed over kinds */
    lkl_u64 owner, held_ms, hold_hint, pc, caller_pc, switches;        /* CPU 0 holder; histogram and watchdog counters above cover all CPUs */
    lkl_s32 cur_pid;
    lkl_u32 cur_state;
    char cur_comm[16];
    lkl_u64 hostop_ph, hostop_ip, hostop_ms;            /* holder inside a host op */
    lkl_u64 count, handoffs, sleepers;                  /* lease nesting count; reserved hand-offs (owner 0 with handoffs > 0 = a lost hand-off); threads sleeping on it */
    lkl_u64 irq_flags;              /* bit 0: Linux irqs_pending (a deferred irq not yet run), bit 1: irq_pump_armed, bits 8..23: the pending softirq mask (local_softirq_pending(), 0 = none) */
    lkl_u64 host_irq_pending;       /* host irq sources raised and not yet dispatched by lkl-irq (bit n = slot n): non-zero while idle = a lost lkl-irq wake */
    lkl_u64 held_cpu_ms;            /* armed watchdog: the live hold's sampled ON-CPU time (the trip rule compares this, not held_ms, with the threshold); 0 unarmed or free */
    lkl_u32 holder_run_state;       /* the holder's host td_state now: 4 on a CPU (TDS_RUNNING), 3 runnable not running, 1 asleep in the host, 0xffffffff unknown */
    lkl_u32 wall_bound_ms;          /* armed: a hold older than this trips whatever its holder does (max(20 x threshold, 30 s)) */
    lkl_u32 ncpus, cpus_pad;        /* zero when the kernel is not sampled; cpus[i] is Linux CPU i */
    struct lkl_snap_lease_cpu cpus[LKL_SNAP_LEASE_BASE_CPUS];
    lkl_u64 borrowed_schedule_refusals; /* SMP scheduler calls refused while using a borrowed token; zero on UP */
    struct lkl_snap_lease_cpu_acct cpu_acct[LKL_SNAP_LEASE_BASE_CPUS]; /* SMP only, indexed like cpus[] */
};
#define LKL_SNAP_LEASE_CPU 1        /* struct lkl_snap_lease.held_cpu_ms/holder_run_state/wall_bound_ms exist (were reserved[2]) */
#define LKL_SNAP_LEASE_IRQ 1        /* struct lkl_snap_lease.irq_flags/host_irq_pending exist (were reserved) */
#define LKL_SNAP_LEASE_WAITERS 1    /* struct lkl_snap_lease.count/handoffs/sleepers exist (were reserved) */
#define LKL_SNAP_LEASE_BORROWED_SCHED 1 /* v3 tail includes borrowed_schedule_refusals */
#define LKL_SNAP_LEASE_CPU_ACCT 1  /* v3 SMP tail includes cpu_acct[] */
#define LKL_SNAP_LEASE_BIND_ACCT 1 /* optional v3 SMP tail */
struct lkl_snap_lease_bind_acct {
    lkl_u64 binds, first, sleep, exit, kernel_work, other;
    lkl_u64 native_time_flushes;
};

#define LKL_SNAP_LEASE_REFUSAL_SITES 4u
#define LKL_SNAP_LEASE_REFUSAL_DIAG 1 /* optional v3 SMP tail, present only with EXT_CPUS */
struct lkl_snap_lease_refusal_site {
    lkl_u64 site, count, state;
    lkl_s32 pid;
    lkl_u32 pad;
};


struct lkl_snap_lease_with_bind {
    struct lkl_snap_lease lease;
    struct lkl_snap_lease_bind_acct bind;
    /* Only with LKL_SNAPF_LEASE_EXT_CPUS. All prior v3 offsets are unchanged. */
    struct lkl_snap_lease_cpu cpus_ext[LKL_SNAP_LEASE_MAX_CPUS - LKL_SNAP_LEASE_BASE_CPUS];
    struct lkl_snap_lease_cpu_acct cpu_acct_ext[LKL_SNAP_LEASE_MAX_CPUS - LKL_SNAP_LEASE_BASE_CPUS];
    struct lkl_snap_lease_refusal_site refusal_sites[LKL_SNAP_LEASE_MAX_CPUS][LKL_SNAP_LEASE_REFUSAL_SITES];
};

/* LKL_SNAP_CORE.  Every field is a monotonic counter unless noted.  `size`/`version` are filled by the core (size =
 * sizeof this struct as the core built it; a caller that reads fewer bytes ignores the tail). */
#define LKL_SNAP_CORE_IRQ_LEASE 1   /* struct lkl_snap_core.irq_lease_* and ram_alloc_* exist (were reserved) */
struct lkl_snap_core {
    lkl_u32 size, version;          /* version 1 */
    lkl_u32 state;                  /* enum lkl_state */
    lkl_u32 flags;                  /* 0 in PROD; TEST: last endpoint-start stage[31:16], errno[15:0] */
    /* core/vec: the entry layer */
    lkl_u64 vec_syscalls;           /* every Linux syscall entry */
    lkl_u64 vec_syscall_read0;      /* ... of which Linux syscall number 0 (read) */
    lkl_u64 vec_page_faults, vec_exceptions;
    lkl_u64 vec_kicks;              /* kick-route resumes (Linux signal wake delivered through lkl_sv_sendsig) */
    lkl_u64 vec_kicks_deferred;     /* kicks that arrived while Linux ran the task */
    lkl_u64 vec_forwarded;          /* FreeBSD signals forwarded to Linux */
    lkl_u64 vec_lifecycle, vec_ext_errors, vec_no_task, vec_dead_exits, vec_base_rejects;
    lkl_u64 vec_sleep_eintr, vec_sleep_kills, vec_tail_kills;
    /* core/proc: endpoints */
    lkl_u64 proc_fork1_calls;
    lkl_u64 proc_fork1_wrong_parent;   /* fork1 refused because the caller was not a kproc thread: must stay 0 */
    lkl_u64 proc_endpoints_created, proc_endpoints_started, proc_endpoints_failed;
    lkl_u64 proc_exits, proc_reaped;
    lkl_u64 proc_spawn_ok, proc_spawn_exec_failed, proc_spawn_failed;
    lkl_u64 proc_threads_created, proc_thread_exits, proc_thread_failed;
    lkl_u64 proc_forks, proc_vforks, proc_fork_failed;
    lkl_u64 proc_execs, proc_exec_failed;
    lkl_u64 proc_pid1_exits;
    lkl_u64 proc_exits_before_linux;   /* processes FreeBSD ended before their Linux tasks reported EXIT (plan 3.4) */
    lkl_u64 proc_abandoned_endpoints;
    lkl_u64 proc_sig_kills_queued;
    lkl_u64 proc_wait_eintr;
    lkl_u64 proc_orphans_adopted;   /* tasks whose FreeBSD thread died first, driven to exit by the lkl-orphan kthread */
    lkl_u64 proc_orphans_exited, proc_orphans_failed, proc_orphans_gone;
    lkl_u64 proc_thread_detaches;   /* sibling threads that suicided under P_SINGLE_EXIT (sv_thread_detach) */
    lkl_u64 proc_handles_released;
    lkl_u32 proc_live;              /* gauge: endpoint processes created and not yet reaped */
    lkl_u32 linux_orphan_tasks;     /* gauge: endpoint tasks queued for / being driven by the orphan adopter */
    lkl_u32 linux_user_tasks;       /* gauge: live Linux user tasks in the real tasklist (non-kthreads, zombies until reaped) */
    lkl_u32 proc_core_owned_tasks;  /* gauge: of those, the ones the core itself keeps (PID 1 while alive; the launcher is a PF_KTHREAD and no user task) */
    /* core/mm: projection */
    lkl_u64 mm_vmproj_live;         /* gauge */
    lkl_u64 mm_attached;            /* gauge */
    lkl_u64 mm_attaches, mm_releases;
    lkl_u64 mm_map_ro, mm_map_rw, mm_unmap_calls, mm_unmap_pages, mm_protect_calls, mm_stale_ops, mm_errors;
    /* Lease-owner check (test blobs, LKL_CORE_TEST; always 0 in production, where the check is off).  Counts every Linux
     * irq save/restore (the common bottom of the global irq flag, atomic64_t, spinlocks, ...) made by a host thread that did
     * NOT hold the CPU lease since BOOT.  Must stay 0: a host-called helper that touches kernel atomics/locks without the
     * lease flips the single global irqs_enabled flag under the lease holder (check_irqs_on BUG).  Never printed. */
    lkl_u64 irq_lease_violations;   /* total */
    lkl_u64 irq_lease_concurrent;   /* ... while ANOTHER host thread held the lease */
    lkl_u64 irq_lease_free;         /* ... while nobody held it */
    lkl_u64 irq_lease_caller;       /* kernel address that made the most recent one (symbolize with the blob's map/ELF) */
    /* LKL RAM allocation of the last BOOT (BSD page_block_alloc; slow when 11.4 memory is fragmented): */
    lkl_u64 ram_alloc_ns;           /* total time in page_block_alloc */
    lkl_u64 ram_alloc_max_ns;       /* slowest single call */
    lkl_u64 ram_alloc_calls;        /* calls (1 MiB chunks, then 16 KiB blocks after the first failed chunk) */
    lkl_u64 ram_alloc_slow;         /* calls over 10 ms */
    /* Raw syscall fast table (core/vec/vec_fast.c): calls answered by the core without the Linux lease, and the calls it handed
     * back to the ordinary path (refused_fault: the output copyout faulted; refused_policy: Linux-side admission said no). */
    lkl_u64 fast_hits;
    lkl_u64 fast_refused;
    lkl_u64 fast_refused_fault;
    lkl_u64 fast_refused_policy;
    lkl_u64 fast_per_call[5];       /* hits per call: gettimeofday, time, clock_gettime, clock_getres, getcpu */
    /* Readback of how this BOOT was configured (a run can prove which flags reached the core): */
    lkl_u64 boot_flags;             /* lkl_ctl_boot_args.flags of the BOOT as accepted (LKL_BOOT_F_*) */
    lkl_u64 fast_enabled;           /* 1 while the raw-syscall fast table is enabled (BOOT flag LKL_BOOT_F_FASTCALL) */
    /* TASK_NEW stale-entity check (test blobs, LKL_CORE_TEST; 0 in production): deferred fork children that were woken with a scheduling
     * entity pointing at a task group other than their sched_task_group (moved between cgroups while still TASK_NEW; UP kernel).  Must
     * stay 0 once the UP wake_up_new_task re-derive is in; counts the repaired ones afterwards. */
    lkl_u64 sched_stale_new;
    lkl_u64 sched_stale_new_pid;    /* Linux pid of the most recent one */
    /* Host layer (readable in any state, DEAD/HALTED included - this is where a stuck teardown is named): live LKL kthreads (the anchor counts),
     * threads PARKED FOR GOOD (a thread that hit DEAD with no entry frame: it can never be unwound or stopped, and blocks kldunload), threads
     * asleep in host waits, and non-kthread threads currently inside an LKL entry.  While the core is not RUNNING and any thread is parked
     * or more than the anchor remains, the snapshot also writes one `thr`/`ept` line per host thread into the log ring (td, name, wait channel,
     * entry/noentry, PARKED; blob-relative addresses). */
    lkl_u64 host_nkthread, host_nparked, host_nwaiters, host_entries_open;
    /* Identity fast table (BOOT flag LKL_BOOT_F_FASTIDENT; core/vec/vec_fast.c): hits per call, then the refusals by class.  A refusal is the
     * ordinary Linux entry answering; refused = policy + busy + stale + acct + the native ones (kick, signal, exit, not quiet, DEAD). */
    lkl_u64 fast_ident_enabled;     /* 1 while the identity table is enabled */
    lkl_u64 fast_ident_per_call[7]; /* hits: getpid, gettid, getppid, getuid, geteuid, getgid, getegid */
    lkl_u64 fast_ident_refused, fast_ident_policy, fast_ident_busy, fast_ident_stale, fast_ident_acct;
    /* Segment ABI (docs/KERNEL_LKL_SEGMENT_ABI.md 6.1): register-image selectors refused by the write-back, and syscalls entered from compat-mode code. */
    lkl_u64 vec_sel_rejects, vec_compat_syscalls;
    /* Decoded Wine #GP forms completed / declined; int80 ia32-table calls served / answered -ENOSYS (both ELF32 and ELF64 callers). */
    lkl_u64 vec_segemu_done, vec_segemu_declined, vec_int80_served, vec_int80_enosys;
    /* LKL_BOOT_F_ONE_HOST_CPU: 0 = LKL threads run on any host CPU (default); n = every LKL kthread was confined to host CPU n-1 at its start. */
    lkl_u64 host_one_cpu_plus1;
    /* Host memory shortage (core/mm): native MAPs refused with -EAGAIN because pmap_enter (PMAP_ENTER_NOSLEEP) found no page; 5 ms naps faulting threads took outside the lease. */
    lkl_u64 mm_map_shortage, mm_backoff_naps;
    /* The core's host clock at which this BOOT's guest CLOCK_MONOTONIC / CLOCK_MONOTONIC_RAW / CLOCK_BOOTTIME read 0 (every BOOT starts the guest's clocks at zero); 0 until the guest's clocksource is up
     * (and in any state but RUNNING).  It is NOT an offset for the caller's CLOCK_MONOTONIC: on the PS5 the core's host clock (nanouptime) and a title's clock are seconds apart, and the guest clock drifts
     * from both.  Convert host stamps with lkl_ctl_state_args.guest_monotonic_ns. */
    lkl_u64 guest_clock_origin_ns;
    lkl_u64 vec_segemu_redirect_count, vec_segemu_redirect_cycles;
    /* Native address-space ENOMEM (Sony PASID retirement can be delayed):
     * one retry count per additional fork1/vmspace_exec attempt, one terminal
     * failure count after the bounded ~2 s wait.  Zero on non-PS5 builds. */
    lkl_u64 proc_fork1_retries, proc_fork1_retry_failed;
    lkl_u64 proc_vmspace_retries, proc_vmspace_retry_failed;
};
#define LKL_SNAP_CORE_REDIRECT_TIMING 1 /* accepted Wine far-jump / iretq count and decoded-service TSC cycles */
#define LKL_SNAP_CORE_CLOCK_ORIGIN 1 /* struct lkl_snap_core.guest_clock_origin_ns exists (appended) */
#define LKL_SNAP_CORE_MM_SHORTAGE 1  /* struct lkl_snap_core.mm_map_shortage/mm_backoff_naps exist (appended) */
#define LKL_SNAP_CORE_TEST_START_ERROR 1 /* TEST-only cold failure record in flags; PROD stays zero */
#define LKL_SNAP_CORE_ONE_CPU 1     /* struct lkl_snap_core.host_one_cpu_plus1 exists */
#define LKL_SNAP_CORE_FASTIDENT 1   /* struct lkl_snap_core.fast_ident_* exist */
#define LKL_SNAP_CORE_STOCKWINE 1   /* struct lkl_snap_core.vec_segemu_* / vec_int80_* exist */
#define LKL_SNAP_CORE_SEGABI 1      /* struct lkl_snap_core.vec_sel_rejects / vec_compat_syscalls exist */
#define LKL_SNAP_CORE_HOSTSTATS 1   /* struct lkl_snap_core.host_nkthread/nparked/nwaiters/entries_open exist */
#define LKL_SNAP_CORE_SCHED_STALE 1 /* struct lkl_snap_core.sched_stale_new* exist */
#define LKL_SNAP_CORE_FAST 1        /* struct lkl_snap_core.fast_* exist */
#define LKL_SNAP_CORE_BOOTFLAGS 1   /* struct lkl_snap_core.boot_flags / fast_enabled exist */

/* LKL_SNAP_TASKS: one record per live endpoint THREAD (a Linux task with a bound FreeBSD thread).  Terminated tasks are
 * absent (the record is unlinked when the thread reports EXIT).  Records are copied into `entries`; `total` is the number
 * of live records (> count when the buffer was too small). */
#define LKL_SNAP_TASK_F_THREAD     0x1u     /* NEW_THREAD task (not the process' first task) */
#define LKL_SNAP_TASK_F_KILLED     0x2u     /* FreeBSD SIGKILL seen: Linux SIGKILL was queued for the group */
#define LKL_SNAP_TASK_F_PID1       0x4u
#define LKL_SNAP_TASK_LINUX_TID 1       /* struct lkl_snap_task.linux_tid exists (was reserved32) */
struct lkl_snap_task {              /* 168 bytes (152 in TASKS version 1) */
    lkl_s32 linux_pid, linux_tgid, linux_ppid, bsd_pid;
    lkl_u32 bsd_tid, flags;
    lkl_u32 uid, euid, gid, egid;   /* Linux credentials */
    lkl_s32 linux_tid;              /* the task's own Linux id (linux_pid is the thread GROUP id = tgid; equal for a single-threaded process) */
    lkl_u64 mm_id;                  /* the Linux mm identity this task's projector is attached to */
    lkl_u64 vmspace_id;             /* the FreeBSD struct vmspace * (identity only; changes when exec replaces it) */
    lkl_u64 placeholder_start, placeholder_end;   /* the NONE/NONE placeholder entry that makes vm_fault fail for the Linux range */
    lkl_u64 initial_resident_pages; /* pmap resident count right after attach (0: nothing is mapped before the first fault) */
    lkl_u64 resident_pages;         /* pmap resident count now */
    lkl_u64 exec_generation;        /* 0 at creation, +1 per in-place exec */
    lkl_u64 files_id;               /* Linux files_struct identity (equal only for CLONE_FILES sharers) */
    lkl_u64 fs_id;                  /* Linux fs_struct identity (equal only for CLONE_FS sharers; NOT the filesystem) */
    lkl_u64 root_sb_id;             /* identity of the superblock of the task's root directory (equal = same filesystem) */
    char    comm[20];
    lkl_u32 reserved2;             /* TEST blob only: ia32 CPU mask[7:0], saturated host CPU changes[31:8]; production always zero */
    lkl_u64 utime_ns, stime_ns;     /* Linux task->utime / task->stime (TASKS version >= 2).  Native user time is charged from the
                                     * FreeBSD thread's statclock ticks (td_uticks) at each entry, so utime is real user-mode time */
};
#define LKL_SNAP_TASK_CPUTIME 1         /* struct lkl_snap_task.utime_ns/stime_ns exist */
_Static_assert(sizeof(struct lkl_snap_task) == 168, "lkl_snap_task layout");
struct lkl_snap_tasks {
    lkl_u32 size, version;          /* version 2 (1: 152-byte records without utime_ns/stime_ns) */
    lkl_u32 count;                  /* records copied */
    lkl_u32 total;                  /* live records */
    lkl_u32 entry_size;             /* sizeof(struct lkl_snap_task) as the core built it */
    lkl_u32 reserved32;
    lkl_u64 reserved[2];
    struct lkl_snap_task entries[];
};
/* LKL_SNAP_CPU_ACCT: the LKL kernel's lease accounting (kernel/arch/lkl/include/asm/cpu_acct.h struct lkl_cpu_acct_snapshot),
 * lock-free reads; zeros while the core is not RUNNING.  Times are TSC cycles. */
#define LKL_SNAP_CPU_ACCT_VERSION 1u
#define LKL_SNAP_ACCT_HOLD_KINDS  6     /* syscall, fault, ext_other, irq, kthread, idle (enum lkl_cpu_acct_hold_kind) */
#define LKL_SNAP_ACCT_WAIT_BUCKETS 8    /* waiters 0,1,2,3-4,5-8,9-16,17-32,33+ */
struct lkl_snap_cpu_acct {
    lkl_u32 size, version, state, reserved32;
    lkl_u64 gets, waits, wait_tsc, max_waiters;
    lkl_u64 holds[LKL_SNAP_ACCT_HOLD_KINDS], held_tsc[LKL_SNAP_ACCT_HOLD_KINDS];
    lkl_u64 waiters_hist[LKL_SNAP_ACCT_WAIT_BUCKETS];
    lkl_u64 exec_replace_count, exec_replace_tsc, exec_image_count, exec_image_tsc;
    lkl_u64 exit_count, exit_tsc, mm_teardown_count, mm_teardown_tsc;
};

/* LKL_SNAP_IRQ_TIMER: the existing CPU lease's per-IRQ and per-softirq TSC
 * counters plus the host clockevent's arm/callout/handler counts.  Reading
 * adds no work to either producer.  All fields are zero when not RUNNING. */
#define LKL_SNAP_IRQ_TIMER_VERSION 1u
#define LKL_SNAP_SIRQS 10u
#define LKL_SNAP_IRQS 64u
struct lkl_snap_irq_timer {
    lkl_u32 size, version, state, reserved32;
    lkl_u64 sirq_count[LKL_SNAP_SIRQS], sirq_tsc[LKL_SNAP_SIRQS], sirq_max[LKL_SNAP_SIRQS];
    lkl_u64 irq_count[LKL_SNAP_IRQS], irq_tsc[LKL_SNAP_IRQS], irq_max[LKL_SNAP_IRQS];
    lkl_u64 irq_exit_count, irq_exit_tsc, irq_exit_max;
    lkl_u64 defer_count, defer_tsc, defer_max;
    lkl_u64 timer_set, timer_callout, timer_run;
};

/* LKL_SNAP_EXT_USER: external-user-mode profiles of the LKL kernel: user-copy volume, native page-fault service accounting
 * (TSC cycles), the access-ready shortcut, and the projection-notifier path counters.  Zeros while not RUNNING; a group the
 * kernel build does not count (uaccess copy counters need PS5_HOTPATH) reads as zeros with its `valid` bit clear. */
#define LKL_SNAP_EXT_USER_VERSION 1u
#define LKL_SNAP_EXT_USER_V_UACCESS      0x1u   /* `valid` bits: the kernel build has that counter group; absent groups read as zeros */
#define LKL_SNAP_EXT_USER_V_FAULT        0x2u
#define LKL_SNAP_EXT_USER_V_NATIVE_READY 0x4u
#define LKL_SNAP_EXT_USER_V_INVAL        0x8u
#define LKL_SNAP_EXT_USER_V_LOCKLESS     0x10u
#define LKL_SNAP_EXT_USER_V_FAULTLOG     0x20u   /* fault_log_* (the deferred "segfault at" report ring) */
#define LKL_SNAP_EXT_USER_V_LDT          0x80u   /* ldt_* (native LDT size read from the kernel, the TLS-alias pool and its exhaustion counter) */
#define LKL_SNAP_EXT_USER_V_FAULTSPLIT   0x100u /* fault_queue_* .. fault_handoff_* (the kernel's split of fault_wait_cycles; absent = zeros) */
#define LKL_SNAP_EXT_USER_V_FAULTNATIVE  0x200u /* fault_native_* (native fault-entry aggregate stamps) */
#define LKL_SNAP_EXT_USER_V_ENTRYDIAG    0x40u   /* entry_diag_* (the -EIO diagnostics of the entry path, counted instead of printed) */
#define LKL_SNAP_EXT_USER_V_WINEPATCH    0x400u /* wine_patch_* (the stock-Wine transition patch, boot parameter lkl_wine_patch; docs/KERNEL_LKL_SEGMENT_ABI.md section 14) */
struct lkl_snap_ext_user {
    lkl_u32 size, version, state;
    lkl_u32 valid;                  /* LKL_SNAP_EXT_USER_V_* */
    lkl_u64 uaccess_bytes, uaccess_pages, raw_pointer_rejections;
    lkl_u64 native_ready_hits, native_ready_misses;
    lkl_u64 fault_calls, fault_wait_cycles, fault_lease_cycles, fault_mm_fault_cycles, fault_major_calls, fault_major_cycles;
    lkl_u64 fault_file_calls, fault_write_calls, fault_retries, fault_project_calls, fault_project_cycles, fault_max_lease_cycles;
    lkl_u64 fault_class_calls[8], fault_class_blocks[8], fault_class_cycles[8];
    lkl_u64 inval_count[9][8];
    lkl_u64 dead_unwinds, dead_unwind_blocked;           /* DEAD found the lease owner running Linux and unwound it at a kernel check point / refused (no entry frame, host lock held, critical section): zeros are normal */
    lkl_u64 mm_notifiers_live, mm_init_failures;         /* live MMU notifiers (one per mm: registered at mm_init) / mm_init() failures injected by a LKL_MM_INIT_FAIL_TEST kernel (0 otherwise) */
    lkl_u64 lockless_maps, lockless_switch_violations;   /* atomic user accesses that ran without mmap_lock (a writer merely queued) / context switches seen inside such a window: must stay 0 */
    lkl_u64 fault_log_recorded, fault_log_drops, fault_log_suppressed;   /* unhandled-fault reports queued for the deferred printer / lost because the 16-slot ring was full / skipped by printk_ratelimit() */
    lkl_u64 entry_diag_count[4];                        /* -EIO returned by: post_syscall (lease held), exit_to_user (lease held), syscall_begin (lease not held), syscall_result (lease released); was a pr_emerg from the entry path */
    lkl_u64 entry_diag_last_syscall[4], entry_diag_last_result[4];   /* the syscall number / result of the last such event per stage (0 until the first) */
    lkl_u64 ldt_entries, ldt_tls_capacity, ldt_tls_exhausted, ldt_tls_exhausted_tgid, ldt_tls_exhausted_live, ldt_sync_errors;   /* machdep.max_ldt_segment (READ, never set) / TLS aliases one process can hold / set_thread_area -ENOSPC count / tgid of the last / aliases it held / native LDT sync errors */
    lkl_u64 entry_diag_drops, entry_diag_suppressed;    /* held-lease stages only: records lost to the full 16-slot ring / skipped by printk_ratelimit() in the deferred printer */
    /* TSC cycles.  fault_wait_cycles = fault_queue_cycles + fault_bind_cycles. */
    lkl_u64 fault_queue_cycles, fault_bind_cycles, fault_release_cycles;     /* entry -> lease acquired (lkl_cpu_get) / acquired -> bound to the Linux task (lease held) / park + lease release */
    lkl_u64 fault_contended_calls, fault_handoff_calls, fault_handoff_cycles;/* queued faults / those served by a sleeping hand-off / sum of (acquired - previous holder's hold end) */
    lkl_u64 fault_queue_hist[24];                       /* fault_queue_cycles by significant bits of the per-fault value (bucket 23 = larger) */
    lkl_u64 fault_tail_cycles, fault_total_cycles;      /* the kernel fault function: after the lease release (resume) / entry -> return */
    lkl_u64 fault_native_calls, fault_native_pre_cycles, fault_native_ext_cycles, fault_native_post_cycles;   /* faults seen by the native hook: hook entry -> before the Linux call / the whole Linux call / after it -> before return to user mode */
    lkl_u64 wine_patch_enabled, wine_patch_fs, wine_patch_cs, wine_patch_declined, wine_patch_failed, wine_tls_reserved;   /* lkl_wine_patch set / TEB DWORDs rewritten / code loads replaced / Wine-selector #GPs that matched no template or check / matched but not written / cleared TLS slots that kept their alias */
};

/* LKL_SNAP_CENSUS: every retained Linux guest task (runnable, sleeping, zombie) from the kernel's bounded census: state,
 * pending signals, the sleeping PCs (relative to sleep_base = the blob address of lkl_cpu_get), notifier health.  Needs the CPU
 * lease without waiting: LKL_EBUSY when it is busy (retry).  Records are the kernel's struct lkl_external_guest_task. */
#define LKL_SNAP_CENSUS_VERSION 2u      /* version 2: 192-byte records (was 128): blocked time, projection_lock owner/waiters, 12 sleep frames */
#define LKL_SNAP_CENSUS_MAX     1024
#define LKL_SNAP_CENSUS_V_BLOCKED  0x1u     /* blocked_since_ms (kernel built with KCFLAGS=-DLKL_SLEEP_DIAG=1; default OFF: it adds work to every context switch) */
#define LKL_SNAP_CENSUS_V_FRAMES12 0x2u     /* sleep_pc[6..11] (same knob; without it the kernel keeps six frames) */
#define LKL_SNAP_CENSUS_V_LOCKINFO 0x4u     /* lock_owner_pid / lock_owner_state / lock_waiters / mm_id (always) */
struct lkl_snap_census_task {       /* 192 bytes (128 in version 1) */
    lkl_s32 pid, tgid, ppid, syscall_number;
    lkl_u32 state, exit_state, handle_state, flags;
    lkl_u32 notify_count, notify_missing;
    lkl_u32 blocked_since_ms;       /* not runnable: ms since it entered its current schedule() (0 = runnable / unknown) */
    lkl_u32 lock_waiters;           /* tasks queued on its mm's projection_lock */
    lkl_u64 pending_signals, shared_signals;
    lkl_s32 lock_owner_pid;         /* owner of its mm's projection_lock (0 = unlocked or the mm is not managed) */
    lkl_u32 lock_owner_state;       /* that owner's task state */
    lkl_u64 mm_id;                  /* the managed mm's id (0 = none): tasks with equal ids contend for the same lock */
    lkl_s64 sleep_pc[12];           /* the 12 innermost return addresses of its last schedule(), relative to sleep_base */
    char    comm[16];
};
_Static_assert(sizeof(struct lkl_snap_census_task) == 192, "lkl_snap_census_task layout");
struct lkl_snap_census {
    lkl_u32 size, version, state;
    lkl_u32 count;                  /* records copied */
    lkl_u32 entry_size;             /* sizeof(struct lkl_snap_census_task) */
    lkl_u32 valid;                  /* LKL_SNAP_CENSUS_V_*: the observations this kernel build produces; the others read as zero, NOT as "nothing blocked" */
    lkl_u64 scanned, overflow, sleep_base;
    struct lkl_snap_census_task entries[];
};

/* lkl_ctl_snapshot_args.reserved[0] flags for kind LKL_SNAP_CORE:
 * LKL_SNAPF_THREADS: also write the host thread table into the log ring, in any core state (RUNNING included - a stalled core is where it is needed):
 * a `thr-dump begin` line, then one `thr`/`ept` line per host thread (td, name, entry fn, wait channel, entry/noentry, PARKED; blob-relative
 * addresses; channel `none:0` = not asleep in a host wait).  Explicit and free unless asked for (`lklctl snapshot core --threads`). */
#define LKL_SNAPF_THREADS 0x1u
/* Kind LKL_SNAP_LEASE: request v3 (per-CPU records). Without it the core returns the v2 prefix. */
#define LKL_SNAPF_LEASE_CPUS 0x1u
#define LKL_SNAPF_LEASE_EXT_CPUS 0x2u /* with LEASE_CPUS, append records for CPUs 8..15 */
struct lkl_ctl_snapshot_args {
    lkl_u32 size;
    lkl_u32 kind;                   /* enum lkl_snapshot_kind */
    void   *buf;
    lkl_u32 buf_len;
    lkl_u32 out_len;                /* out; if > buf_len the buffer was too small (EINVAL not returned) */
    lkl_u64 reserved[2];
};

/* --- FRAME_READ ---------------------------------------------------- */
struct lkl_ctl_frame_read_args {
    lkl_u32 size;
    lkl_u32 flags;
    void   *buf;
    lkl_u32 buf_len;
    lkl_u32 scanout;                /* in: scanout id */
    lkl_u64 last_seq;               /* in: sequence the caller already has */
    lkl_u64 out_seq;                /* out: sequence of the copied frame (== last_seq: nothing new, out_len 0) */
    lkl_u32 out_width, out_height, out_stride, out_format;
    lkl_u32 out_len;
    lkl_u32 reserved0;
    lkl_u64 reserved[2];
};

/* --- RESET ---------------------------------------------------------
 * Allowed only in HALTED or DEAD-drained (else EBUSY).  Restores .data,
 * zeroes .bss, frees LKL RAM; afterwards state is BOOTING with the tables
 * still installed (no second INIT needed). */
struct lkl_ctl_reset_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 reserved[2];
};


/* ------------------------------------------------------------------ *
 * Host view ops (LKL_CTL_HOST_*): the guest's window onto its host.
 *
 * One host backend interface (core/include/lkl_host_backend.h) serves them; each platform supplies a backend (the PS5: core/target/ps5/ps5_hostbe.c;
 * native FreeBSD: kmod/lkl_loader/lkl_hostbe.c over kimports->host_backend).  An operation the backend does not implement is ENOSYS.
 * The ops are reachable two ways with the same argument structs: the control syscall (a controller, user or kernel pointers per the call flavour) and the
 * guest kernel's host op `host_ctl` (kernel pointers, kernel/arch/lkl/kernel/host_view.c).  They need INIT only, not a booted guest.
 *
 * Op numbers: 0x100-0x17f are the process/memory ops below (HostProc); 0x180-0x1ff are the host file-tree ops (HostFs).  Every arg struct starts with
 * `size` (the caller's sizeof) and `flags` (must be zero).  Buffers named `buf` are pointers of the call's flavour.
 * ------------------------------------------------------------------ */
#define LKL_CTL_HOST_BASE        0x100u
#define LKL_CTL_HOST_PROC_LAST   0x17fu   /* HostProc range end (inclusive) */
#define LKL_CTL_HOST_FS_BASE     0x180u   /* HostFs range */
#define LKL_CTL_HOST_LIMIT       0x200u

enum lkl_ctl_host_op {
    LKL_CTL_HOST_MEM        = 0x100,  /* struct lkl_ctl_host_mem_args: the host's memory counters */
    LKL_CTL_HOST_PHYS_INFO  = 0x101,  /* struct lkl_ctl_host_phys_info_args: physical view geometry, capabilities, the mmap alias */
    LKL_CTL_HOST_PHYS_READ  = 0x102,  /* struct lkl_ctl_host_phys_args: copy len (<= 4096) bytes from host physical address pa to buf */
    LKL_CTL_HOST_PHYS_WRITE = 0x103,  /* struct lkl_ctl_host_phys_args: copy len (<= 4096) bytes from buf to host physical address pa */
    LKL_CTL_HOST_PHYS_MAPPABLE = 0x104, /* struct lkl_ctl_host_phys_map_args: can the mmap alias enter every page of [pa, pa + npages * 4096)?  0, or ENXIO when a page has no host vm_page */
    LKL_CTL_HOST_PROC_LIST  = 0x110,  /* struct lkl_ctl_host_proc_list_args: the host's pids, fresh on every call */
    LKL_CTL_HOST_PROC_INFO  = 0x111,  /* struct lkl_ctl_host_proc_info_args: one process: name, state, threads, memory by type, backend extras */
    LKL_CTL_HOST_PROC_MAPS  = 0x112,  /* struct lkl_ctl_host_proc_maps_args: a window of one process's address space map */
    LKL_CTL_HOST_ACTIVE_GET = 0x120,  /* struct lkl_ctl_host_active_args: the foreground process */
    LKL_CTL_HOST_ACTIVE_SET = 0x121   /* struct lkl_ctl_host_active_args: make pid the foreground process (optional backend operation) */
};

#define LKL_HOST_NAME_MAX        32u      /* process / active name buffers */
#define LKL_HOST_PROC_MEMT_MAX   8u
#define LKL_HOST_PROC_EXTRA_MAX  4u
#define LKL_HOST_MAP_NAME_MAX    48u
#define LKL_HOST_POOL_MAX        4u

/* Memory counters.  `valid` bit per counter: a backend reports only what it can read. */
#define LKL_HOST_MEM_V_TOTAL     0x1u
#define LKL_HOST_MEM_V_FREE      0x2u
#define LKL_HOST_MEM_V_WIRED     0x4u
#define LKL_HOST_POOL_V_TOTAL    0x1u
#define LKL_HOST_POOL_V_FREE     0x2u
#define LKL_HOST_POOL_V_LARGEST  0x4u
struct lkl_host_pool {            /* a platform pool (PS5: "direct", "flexible"), sizes in bytes */
    char     name[16];
    lkl_u32  valid;               /* LKL_HOST_POOL_V_* */
    lkl_u32  pad;
    lkl_u64  total, free, largest;
};
struct lkl_host_mem_info {
    lkl_u32  valid;               /* LKL_HOST_MEM_V_* */
    lkl_u32  npools;              /* entries of pool[] filled */
    lkl_u64  page_size;           /* the host's page size: the unit of the three counts below */
    lkl_u64  total_pages, free_pages, wired_pages;
    struct lkl_host_pool pool[LKL_HOST_POOL_MAX];
};

/* Process state (struct lkl_host_proc_info.state). */
#define LKL_HOST_PS_NEW          0u
#define LKL_HOST_PS_NORMAL       1u
#define LKL_HOST_PS_ZOMBIE       2u
struct lkl_host_proc_memt {       /* one memory type of a process (PS5: "flexible", "direct", ...), bytes */
    char     name[16];
    lkl_u64  bytes;
};
struct lkl_host_proc_extra {      /* one extra field a backend supports (PS5: "titleid") */
    char     name[16];
    char     value[48];
};
struct lkl_host_proc_info {
    lkl_u32  pid;
    lkl_u32  state;               /* LKL_HOST_PS_* */
    lkl_u32  nthreads;
    lkl_u32  nmem;                /* entries of mem[] filled */
    lkl_u32  nextra;              /* entries of extra[] filled */
    lkl_u32  pad;
    char     name[LKL_HOST_NAME_MAX];
    struct lkl_host_proc_memt  mem[LKL_HOST_PROC_MEMT_MAX];
    struct lkl_host_proc_extra extra[LKL_HOST_PROC_EXTRA_MAX];
};

/* One mapping.  prot: r 1, w 2, x 4. */
#define LKL_HOST_MAP_R           0x1u
#define LKL_HOST_MAP_W           0x2u
#define LKL_HOST_MAP_X           0x4u
#define LKL_HOST_MAP_F_SHARED    0x1u
struct lkl_host_map_entry {
    lkl_u64  start, end, offset;
    lkl_u64  inode;
    lkl_u32  prot;
    lkl_u32  flags;               /* LKL_HOST_MAP_F_* */
    char     name[LKL_HOST_MAP_NAME_MAX];   /* a path, or a label such as "[direct]"; empty = anonymous */
};

struct lkl_ctl_host_mem_args {
    lkl_u32 size;
    lkl_u32 flags;
    struct lkl_host_mem_info info;          /* out */
};

/* PHYS_INFO.caps */
#define LKL_HOST_PHYS_C_READ     0x1u       /* PHYS_READ and the mmap alias exist */
#define LKL_HOST_PHYS_C_WRITE    0x2u       /* PHYS_WRITE exists (the guest still demands host.phys_rw=1) */
/* The guest-physical alias of host physical memory (what a /proc/host/phys mmap maps): Linux address alias_base + pa resolves to host physical pa.  Chosen above every
 * Linux RAM address and below every host kernel address (the shared-memory windows), 2^46 bytes long. */
#define LKL_HOST_PHYS_ALIAS_BASE 0xffff400000000000ull
#define LKL_HOST_PHYS_ALIAS_LEN  0x400000000000ull
struct lkl_ctl_host_phys_info_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 phys_max;                       /* out: first physical address past the host's addressable range (the view's size) */
    lkl_u64 dmap_base;                      /* out: the host kernel's direct-map base (informational) */
    lkl_u64 alias_base;                     /* out: LKL_HOST_PHYS_ALIAS_BASE */
    lkl_u64 alias_len;                      /* out: LKL_HOST_PHYS_ALIAS_LEN */
    lkl_u32 caps;                           /* out: LKL_HOST_PHYS_C_* */
    lkl_u32 pad;
};
#define LKL_HOST_PHYS_CHUNK      4096u
struct lkl_ctl_host_phys_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 pa;                             /* in: host physical address; a page the host's direct map does not cover is EFAULT (never a host fault) */
    lkl_u64 buf;                            /* in: pointer of the call's flavour */
    lkl_u32 len;                            /* in: 1..LKL_HOST_PHYS_CHUNK */
    lkl_u32 pad;
};
#define LKL_HOST_PHYS_MAP_PAGES  4096u
struct lkl_ctl_host_phys_map_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 pa;                             /* in: 4 KiB aligned host physical address of the first page */
    lkl_u32 npages;                         /* in: 1..LKL_HOST_PHYS_MAP_PAGES 4 KiB pages */
    lkl_u32 pad;
};

struct lkl_ctl_host_proc_list_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u64 buf;                            /* in: lkl_u32 pids[max] */
    lkl_u32 max;                            /* in */
    lkl_u32 skip;                           /* in: pids to skip first (a window into the list) */
    lkl_u32 count;                          /* out: pids stored */
    lkl_u32 total;                          /* out: processes the host had */
};
struct lkl_ctl_host_proc_info_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 pid;                            /* in */
    lkl_u32 pad;
    struct lkl_host_proc_info info;         /* out */
};
struct lkl_ctl_host_proc_maps_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 pid;                            /* in */
    lkl_u32 max;                            /* in: entries buf holds */
    lkl_u64 buf;                            /* in: struct lkl_host_map_entry[max] */
    lkl_u32 skip;                           /* in: entries to skip first */
    lkl_u32 count;                          /* out: entries stored */
    lkl_u32 total;                          /* out: entries the map has */
    lkl_u32 pad;
    lkl_u64 gen;                            /* out: the map's change stamp; equal across calls = the same map */
};
struct lkl_ctl_host_active_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 pid;                            /* GET out; SET in */
    lkl_u32 pad;
    char    name[LKL_HOST_NAME_MAX];        /* GET out */
};

/* ------------------------------------------------------------------ *
 * Host file tree and host programs (HostFs, ops 0x180-0x1ff; docs/HOST_FS.md).  The guest reaches the same code through the host ops `host_fs` / `host_exec`
 * (kernel/arch/lkl/include/uapi/asm/host_ops.h); these control ops are the controller's side: what the backend offers, the confinement of the guest's view, and
 * the PS5's one-loader-per-boot declaration.  Arg structs start with `size` and `flags` (must be zero); they need INIT only.
 * ------------------------------------------------------------------ */
#define LKL_CTL_HOST_FS_INFO      0x180u   /* struct lkl_ctl_host_fs_info_args */
#define LKL_CTL_HOST_FS_ROOT      0x181u   /* struct lkl_ctl_host_fs_root_args: confine (or release) the guest's view of the host tree */
#define LKL_CTL_HOST_EXEC_INFO    0x1c0u   /* struct lkl_ctl_host_exec_info_args */
#define LKL_CTL_HOST_EXEC_PROBE   0x1c1u   /* struct lkl_ctl_host_exec_probe_args: would binfmt_host take a file that starts with these bytes? */
#define LKL_CTL_HOST_EXEC_LOADER  0x1c2u   /* struct lkl_ctl_host_exec_loader_args: declare the loader family active this boot */

#define LKL_HOST_FS_ROOT_MAX      256u
struct lkl_ctl_host_fs_info_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 present;                        /* out: 1 when the backend has a file tree */
    lkl_u32 caps;                           /* out: LKL_HFS_CAP_* */
    lkl_u64 calls, errors;                  /* out: guest operations since the core loaded, and those that failed */
    lkl_u64 bytes_read, bytes_written;      /* out */
    char    backend[16];                    /* out: the backend's name */
    char    root[LKL_HOST_FS_ROOT_MAX];     /* out: the confinement root ("/" = none) */
};
struct lkl_ctl_host_fs_root_args {
    lkl_u32 size;
    lkl_u32 flags;
    char    root[LKL_HOST_FS_ROOT_MAX];     /* in: absolute directory path with no ".." component; "" or "/" = no confinement.  A guest path outside it is EACCES. */
};
struct lkl_ctl_host_exec_info_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 present;                        /* out: 1 when the backend can run programs */
    lkl_u32 caps;                           /* out: LKL_HEXEC_CAP_* */
    lkl_u32 family;                         /* out: the backend's loader family */
    lkl_u32 active_family;                  /* out: the family active this boot (0 = none yet) */
    lkl_u64 starts, refused, failed, exits; /* out */
};
struct lkl_ctl_host_exec_probe_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 len;                            /* in: bytes of hdr used (<= 64) */
    lkl_u32 result;                         /* out: 1 = a host program */
    lkl_u8  hdr[64];
};
struct lkl_ctl_host_exec_loader_args {
    lkl_u32 size;
    lkl_u32 flags;
    lkl_u32 family;                         /* in: LKL_HEXEC_FAMILY_* now active (the loader that installed this boot's hooks) */
    lkl_u32 prev;                           /* out: the family that was active (0 = none).  Another nonzero family is EBUSY. */
};

#endif /* LKL_CORE_ABI_H */
