/*
 * ps5_abi.h - the contract between the PS5 core and the user's standalone module loader (retail 10.60).
 *
 * Assembler-safe numeric constants first (entry_ps5.S includes this file), C types after `#ifndef __ASSEMBLER__`.
 * Sources of every fact: docs/PS5_PORT_PLAN.md 3.1, ps5/loader-patches/README.md, ~/ps5_module_loader
 * (include/phase3_module1060.h, phase3_module1060.c router builders), docs/PS5_RESEARCH_ANSWERS.md 3.
 */
#ifndef PS5_ABI_H
#define PS5_ABI_H

/* Loader: syscall 500 init(ctx, 0, 0); syscall 504 dispatch(ctx, op, td, uap).  uap is the kernel's fetched argument record:
 * uap[0..5] are the six register arguments of the user's raw syscall (rdi, rsi, rdx, r10, r8, r9).  The hello router
 * requires uap[0] == op == 2 and counts a call only when dispatch returns 0.  Results: rax = errno, user value in td_retval. */
#define PS5_OP_HELLO            2
#define PS5_OP_FINI             3           /* the re-init contract (agreed with Ps5Loader, -DPHASE3_REINIT):
                                             * dispatch(ctx, 3, td, uap) with uap[0] == 3, errno 0 AND td_retval[0] ==
                                             * PS5_FINI_RESULT mean "nothing of the core runs or can be entered any more";
                                             * EBUSY (16) means the module keeps running (a retry is allowed).  td_retval[1] carries the status word.
                                             * Must finish within 10 s and sleep only interruptibly: HALT bounded by PS5_FINI_HALT_MS (drain, Linux halt body) plus the core's 2 s
                                             * quiesce, then PS5_FINI_LEAVE_MS for the last kernel threads to leave the text: at most about 9.5 s. */
#define PS5_FINI_RESULT         0x0301060a1f
#define PS5_FINI_HALT_MS        3000u
#define PS5_FINI_LEAVE_MS       1500u
#define PS5_HELLO_RESULT        0x0301060a11
#define PS5_CTX_ABI             1
#define PS5_CTX_SIZE            40
#define PS5_GENERATION          0x0000000300000001

/* Retail 10.60 kernel layout (RA 3, 4; ~/ps5_module_loader/firmware_profile1060.c). */
#define PS5_TD_PROC             0x8
#define PS5_TD_RETVAL0          0x408
#define PS5_TD_RETVAL1          0x410
#define PS5_PROC_SYSENT         0xa00
#define PS5_SV_FETCH            0xb0        /* sysentvec.sv_fetch_syscall_args, never replaced in the loader's private clone */
#define PS5_TEXT_FETCH_RAW      0x42ce70    /* raw image offset of the stock fetch function (text-relative) */
#define PS5_TEXT_FETCH_THUNK    0x2b64c8    /* what the 10.60 sysentvec slot really holds: a CFI thunk, `e9 rel32` to the function (first console run, KNOWN_FACTS 56:
                                             * ps5/iface/families/layout_entry.h PS5_THUNK_FETCH_SYSCALL_ARGS_OFFSET); the slot may equal the function OR this thunk */

/* The loader's core mode (-DPHASE3_CORE_MODE) passes: rdi = 2, rsi = text base, rdx = stage, r10 = data base, r8 = pid,
 * r9 = the magic below.  An unpatched loader leaves r9 unspecified: without the magic the call is a plain hello. */
#define PS5_UAP_OP              0
#define PS5_UAP_TEXT            1
#define PS5_UAP_STAGE           2
#define PS5_UAP_DATA            3
#define PS5_UAP_PID             4
#define PS5_UAP_MAGIC           5
#define PS5_ARG_MAGIC           0x3145524f434c4b4c      /* "LKLCORE1" little endian: not a pointer, not a small integer */

/* Stages (PS5_CORE_STAGE_MAX is the highest this build contains).  Each console run is one boot: stage N runs 0..N.
 *   0  ARGS   validate context + arguments + text base against the live thread; reads only, writes nothing of the image
 *   1  BIND   first entry into the core (self-relocation writes the image's RW pages), tables built and validated
 *   2  INIT   LKL_CTL_INIT with the bound tables (copies the caller's sysentvec into the core's static clones); STATE/LIFECYCLE
 *   3  BOOT   LKL_CTL_BOOT (no disks, no mounts, no network, default command line) then HALT in the same call: the Linux kernel boots to its printk
 *             ring (read by the loader), the core is stopped and joined, nothing is left running.  Present only in PS5_CORE_STAGES=2 builds.
 *             RAM: bits 8..19 of the stage argument = MiB (0 = 64; clamped to 32..2048).  Flags: bits 20..31 (PS5_STAGE_F_*).
 *             bit 36 selects all PS5 CPUs for stages 3/4; clear selects Game CPUs. */
#define PS5_STAGE_CPUS_ALL (1ull << 36)
#define PS5_STAGE_F_MEMSURVEY   0x2   /* stages >= 2 (after INIT, before BOOT): log how much the page allocator hands out in the NORMAL and SYSTEM classes (ps5_adapt_survey), then give it all back; read-only dump of the four direct-memory units (raw words, area table, root pointer value) and the DMAP index words */
#define PS5_STAGE_F_DMEMWALK    0x4   /* stages >= 2, with MEMSURVEY: bounded dump of the dmem segment-tree nodes (pointer chasing on a layout that is only partly proven: a wrong guess is a kernel panic, hence its own flag) */
/* Direct-memory units (docs/PS5_DIRECT_MEMORY_NOTE.md 2): TEXT_BASE-relative image offsets */
#define PS5_RAW_DMEM_UNITS      0x3395140ull
#define PS5_DMEM_UNIT_STRIDE    0x138
#define PS5_DMEM_NUNITS         4
#define PS5_RAW_DMEM_AVAILABLE  0x407400ull     /* int dmem_available(int unit, u64 *inout_start, u64 search_end, u64 align, u64 *out_size): the kernel's own read-only query, largest free run in [start,end) at that
                                             * alignment; 0 or 12 (ENOMEM = none); locks the unit mutex, claims nothing (Ps5Mem, docs/PS5_DIRECT_MEMORY_NOTE.md) */
#define PS5_RAW_DMAP_PML4_IDX   0x39b1194ull    /* u32 */
#define PS5_RAW_DMAP_PDP_IDX    0x39b1198ull    /* s32 */
#define PS5_STAGE_F_MEMSELF     0x8   /* stages >= 2, after INIT, before BOOT: Ps5Mem's user-pmap self test on the runtime process's own pmap (core/target/ps5/ps5_mm_selftest.c); a failing result ends the run with PS5_E_MEMSELF */
#define PS5_STAGE_F_MEMPROJ     0x10  /* stage 3, after a successful BOOT and before HALT/KEEP: Ps5Mem's projector test over the booted core's RAM frames (ps5_mm_projtest); failure = PS5_E_MEMSELF */
#define PS5_STAGE_F_LINGER      0x20  /* stage 3, after a successful BOOT: sleep up to PS5_LINGER_S seconds (interruptibly) before the HALT, so the loader process can be killed with the guest running and the thread inside
                                       * the core (S3b kill case).  An interrupted sleep (signal) skips the HALT and returns OK with the guest left RUNNING: a later FINI must stop it. */
#define PS5_LINGER_S            20
#define PS5_STAGE_F_ROUTE       0x40  /* stages >= 2, after INIT: install every one of the core's CFI routes (PS5_ROUTE_COUNT, seven today: syscall, fetch, trap, retval, sendsig, Linux dispatch, socket upcall) with a probe handler, read the landings back into the ring, remove them again and verify the stock bytes (no kernel
                                       * callback is ever made through them): the first console test of ps5_cfi_route.h inside the blob */
#define PS5_STAGE_F_ATTACH      0x80  /* stages >= 2, after INIT: route syscall 210 (the ctl slot of the core's cloned vector) through a CFI thunk to lkl_ctl_entry and install that vector on the RUNTIME process
                                       * (LKL_CTL_ATTACH).  The runtime process (the loader's) can then issue syscall 210 (op, arg: the LKL_CTL_* ABI with user pointers: STATE, LIFECYCLE, BOOT, LOG_READ, SPAWN,
                                       * HALT, ...).  FINI restores the vector (when the calling process still carries it) and removes the route.  Stage 2 returns with the vector attached. */
#define PS5_STAGE_F_RAMTEST     0x800 /* RAM donation path without a foreground app (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md F1-F4, ps5_ram_selftest.c): stage 2 = after INIT run the donation/arena self-test on pages this process donates from its OWN mapping (8 MiB + a 2 MiB block when available), no BOOT; stage 3 = donate MiB (<= 512) the same way before BOOT, so the guest boots on DONATED frames and HALT returns everything; failure = PS5_E_MEMSELF */
#define PS5_STAGE_F_KEEP        0x1   /* stage 3: skip the HALT after a successful BOOT: the guest keeps running after this call returns, for the kill/unload safety cases
                                       * (S3b: the loader process dies or moves on, then a later FINI must stop everything).  Never the default. */
#define PS5_STAGE_ARGS          0
#define PS5_STAGE_BIND          1
#define PS5_STAGE_INIT          2
#define PS5_STAGE_BOOT          3
#define PS5_STAGE_CONTROL       5   /* controller steps (ATTACH / BIND flags only) for the calling process on a core that an earlier process INIT'd (PS5_E_NOT_INIT otherwise): no INIT, BOOT, table or kproc work */
#define PS5_STAGE_PROC          4   /* stage 3 plus ps5_proctest (the process-layer adapters, no Linux task) between BOOT and HALT; present in PS5_CORE_STAGES=2 builds */
#define PS5_STAGE_LADDER        6   /* INIT + an implicit PREPARE (no routes), then ONE endpoint-chain rung (ps5_epladder.c, docs/ps5_p3/epladder.md): the rung number is bits 8..19 of the stage argument (in place of MiB); no BOOT, the core is left prepared for the payload's FINI */
#define PS5_BOOT_RAM_DEFAULT_MIB 64    /* the first console run showed ~123 MiB allocatable from the kernel's page pool at idle (64 MiB guest + 59 MiB more): see docs/PS5_FIRST_CORE_RUN.md */
#define PS5_BOOT_RAM_MIN_MIB    32
#define PS5_BOOT_RAM_MAX_MIB    2048

/* td_retval[1] (rdx after the syscall): tag | build max stage | highest completed stage | requested stage | failure code. */
#define PS5_STATUS_TAG          0x5035
#define PS5_STATUS(maxs, done, req, code) \
    (((unsigned long long)PS5_STATUS_TAG << 48) | ((unsigned long long)(maxs) << 40) | \
     ((unsigned long long)(done) << 32) | ((unsigned long long)(req) << 24) | (unsigned long long)(code))

/* Failure codes (low 24 bits of the status).  0 = every requested step succeeded. */
#define PS5_E_OK                0
#define PS5_E_CTX               1           /* module context is not what the loader contract says */
#define PS5_E_STAGE             2           /* requested stage is above PS5_CORE_STAGE_MAX */
#define PS5_E_BASES             3           /* text/data base not kernel-canonical, page aligned, ordered */
#define PS5_E_TD                4           /* td -> proc -> sysentvec -> fetch chain is not canonical kernel pointers */
#define PS5_E_FETCH             5           /* the stock fetch slot is neither the function (text + 0x42ce70) nor its thunk (text + 0x2b64c8, `e9` to the function): wrong text base or a patched vector; bits 8..23 = (slot - text) & 0xffff */
#define PS5_E_ALIGN             6           /* ctx->module_base is not the image's own base */
#define PS5_E_RELOC             7           /* first entry (self-relocation) failed: low bits carry the errno << 8 below */
#define PS5_E_TABLES            8           /* table validation refused: line code in bits 8.. */
#define PS5_E_INIT              9           /* LKL_CTL_INIT refused: errno in bits 8.. */
#define PS5_E_STATE             10          /* STATE/LIFECYCLE after INIT disagree */
#define PS5_E_BOOT_BLOCKED      11          /* stage 3 requested but adapters are missing (names in the ring) */
#define PS5_E_FINI_BUSY         12          /* FINI refused: something of the core is still alive */
#define PS5_E_SEALED            13          /* entered after a successful FINI */
#define PS5_E_BOOT              14          /* LKL_CTL_BOOT refused/failed: errno in bits 8.. (the ring has the core's and Linux's lines) */
#define PS5_E_HALT              15          /* LKL_CTL_HALT after a booted core failed or left something alive: errno/state in bits 8.. */
#define PS5_E_FINI_HALT         16          /* FINI: stopping a running core failed (EBUSY returned, nothing sealed): errno in bits 8..; FINI may be retried */
#define PS5_E_FINI_LEAVERS      17          /* FINI: a core kernel thread is still on a CPU in the blob's text after the bounded wait (EBUSY, nothing sealed) */
#define PS5_E_MEMSELF           18          /* MEMSELF test failed: bits 8..23 = its result word & 0xffff (PS5_MEMSELF_* | failed check << 8); the ring names the check */
#define PS5_E_FINI_ROUTES       19          /* FINI: a CFI route could not be verified removed (EBUSY, nothing sealed; the routed landing still points into this image): count in bits 8.. ; or socket upcalls are still armed (EBUSY, every route kept, nothing sealed): bits 8.. = 0x100 | min(armed, 0xff) */
#define PS5_E_ROUTE             20          /* ROUTE test: a route was refused or the read-back differs: bits 8..15 = route id, 16..23 = code */
#define PS5_E_ATTACH            21          /* ATTACH failed: bits 8..15 = step (1 route, 2 attach), 16..23 = code/errno; the route is removed again */
#define PS5_RAW_EH_REGISTER     0x759080    /* eventhandler_register(list|NULL, name, fn, metadata, arg, priority) -> tag (RA 4); dmem registers its process_exit_vmspace_exit_done handler at 0x41101b with list NULL, prio 0x4e20 */
#define PS5_RAW_EH_FIND         0x759630    /* eventhandler_find_list(name) -> the list with its lock (list+0x28) HELD, or NULL */
#define PS5_RAW_EH_DEREGISTER   0x7593d0    /* eventhandler_deregister(list, tag): list locked by the caller; an entry is only marked dead (priority -1) while list+0xc (runcount) != 0 */
#define PS5_EXIT_PRIORITY       0x1000      /* below the generic process_exit handlers (0x2710) and dmem's vmspace_exit_done (0x4e20): runs first */
#define PS5_EXIT_HALT_MS        PS5_FINI_HALT_MS
#define PS5_EXIT_UNBIND_MS      2000u
#define PS5_STAGE_FLAG_SHIFT    20          /* stage argument: stage bits 0..7, MiB bits 8..19 (0..4095, 0 = 64, clamped to 32..2048), flags bits 20..31 (PS5_STAGE_F_*) */
#define PS5_STAGE_FLAG_MASK     0xfffu
#define PS5_STAGE_F_PREPARE     0x200       /* stages >= 2, after INIT: LKL_CTL_PREPARE: the core's host layer (the kproc "lkl", forked from thread0, and its anchor thread) is created in THIS process's context and the guest is NOT booted: stage 2 ends with the module ACTIVE, the payload exits normally, and a later BOOT (the app, through syscall 210) adopts it.  Stages 3/4 prepare implicitly. */
#define PS5_STAGE_F_NOREAP      0x400       /* stage 4: do not clear the kproc's PS_NOCLDWAIT and do not reap the test child (it is reparented to proc0 and stays a zombie there, as in m3j): the A/B switch against the reaped path */
#define PS5_STAGE_F_BLKPROBE    0x400       /* STAGE 2 ONLY (the same bit is NOREAP at stage 4; the 12 flag bits are all used: 0x800 is Ps5Mem's RAMTEST), after INIT (+ an implicit PREPARE if needed): ladder rung L0 of docs/ps5_p3/blk_readiness.md (ps5_blkprobe.c): read-only look at the kproc's descriptor table and credentials, one /dev/null descriptor opened/fget/finstall/fdrop/closed from a kproc kthread; failure = PS5_E_BLKPROBE */
#define PS5_STAGE_F_BIND        0x100       /* stages >= 2, after INIT: BIND (ps5_exit.h): the core's lifetime is the lifetime of THIS process; its exit runs DEAD + bounded HALT before dmem frees anything */
#define PS5_CFI_TABLE_RAW       0x2b5980    /* the CFI thunk table amd64_syscall range-checks sv_fetch_syscall_args and sy_call against: 0x39c eight-byte entries, `(x - table) ror 3 <= 0x39b` */
#define PS5_CFI_TABLE_LAST      0x39b
#define PS5_E_BIND              23          /* the process_exit handler could not be registered (BIND): detail = ps5_exit_bind code */
#define PS5_E_FINI_EXIT         24          /* FINI: the process_exit handler could not be shown drained within PS5_EXIT_UNBIND_MS (EBUSY, nothing sealed): the entry is dead, FINI may retry */
#define PS5_E_NOT_INIT          25          /* stage 5 on a core that was not INIT'd by an earlier process */
#define PS5_E_FLAGS             26          /* stage 5 with a flag other than ATTACH / BIND: nothing done */
#define PS5_E_PREPARE           27          /* PREPARE (the kproc + anchor thread in this context) failed: detail = the errno */
#define PS5_E_BLKPROBE          28          /* BLKPROBE failed: detail = the probe's result word & 0xffff (PS5_BLKPROBE_* | step << 8) */
#define PS5_E_EPLADDER          29          /* stage 6: the ladder rung failed: detail = its result word & 0xffff (PS5_EPLADDER_* | step << 8) */
#define PS5_E_NETPROBE          30          /* stage 6, rung 100: the bridge/device adapter probe failed: detail = its result word & 0xffff (PS5_NETPROBE_* | check << 8); the ring has the line */
#define PS5_E_PROCTEST          22          /* stage 4: the process-layer test failed: bits 8..23 = its result word & 0xffff (PS5_PROCTEST_* | step << 8); the core is HALTed first */
#define PS5_E_HALF_FINALIZED    31          /* ATTACH/BIND on a core whose FINI got past its first destructive step (exit handler unbound, vector detached, CFI routes removed) without sealing: refused until FINI completes */
#define PS5_E_DETAIL(code, detail) ((code) | ((unsigned long long)(detail) << 8))

#ifndef __ASSEMBLER__
/* A kernel pointer the loader contract can hand us.  The host harness (-DPS5_HOST_TEST, tests/ps5_shim_host.c) runs the real
 * shims over user-space structures, so it only requires a nonnull aligned address. */
#ifdef PS5_HOST_TEST
#define PS5_KPTR_OK(p)  ((p) && !((p) & 7))
#else
#define PS5_KPTR_OK(p)  (((p) >> 48) == 0xffff && (p) >= 0xffff800000000000ull && !((p) & 7))
#endif

typedef unsigned char       ps5_u8;
typedef unsigned short      ps5_u16;
typedef unsigned int        ps5_u32;
typedef unsigned long long  ps5_u64;

/* Adapter statistics are diagnostics, but writers on different tokens
 * must not lose updates. UP retains its existing counter codegen. */
#ifdef LKL_SMP
typedef ps5_u32 __attribute__((__may_alias__)) ps5_stat_word;
static inline void ps5_stats_read(void *out, const void *stats, unsigned words)
{
    ps5_stat_word *d = out;
    const ps5_stat_word *s = stats;

    for (unsigned i = 0; i < words; i++)
        d[i] = __atomic_load_n(s + i, __ATOMIC_RELAXED);
}
#define PS5_STATS_READ(out, stats) ps5_stats_read((out), &(stats), sizeof(stats) / sizeof(ps5_u32))
#define PS5_STAT_INC(v) __atomic_fetch_add(&(v), 1, __ATOMIC_RELAXED)
#define PS5_STAT_DEC(v) __atomic_fetch_sub(&(v), 1, __ATOMIC_RELAXED)
#define PS5_STAT_SET(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELAXED)
#define PS5_STAT_GET(v) __atomic_load_n(&(v), __ATOMIC_RELAXED)
#define PS5_STAT_OR(v, x) __atomic_fetch_or(&(v), (x), __ATOMIC_RELAXED)
#else
#define PS5_STATS_READ(out, stats) (*(out) = (stats))
#define PS5_STAT_INC(v) ((v)++)
#define PS5_STAT_DEC(v) ((v)--)
#define PS5_STAT_SET(v, x) ((v) = (x))
#define PS5_STAT_GET(v) (v)
#define PS5_STAT_OR(v, x) ((v) |= (x))
#endif

struct ps5_module_ctx {                 /* module_context_v1 */
    ps5_u32 abi_version;
    ps5_u32 size;
    ps5_u64 generation;
    ps5_u64 module_base;                /* address of image offset 0 */
    ps5_u64 image_size;
    ps5_u64 allowed_operations;         /* bit per op */
};
_Static_assert(sizeof(struct ps5_module_ctx) == PS5_CTX_SIZE, "module_context_v1");

struct ps5_bases {
    ps5_u64 text;                       /* KERNEL_ADDRESS_TEXT_BASE: the survey's raw offsets (code AND data) are relative to it */
    ps5_u64 data;                       /* base for the survey's raw DATA offsets: equal to `text`.  NOT the loader's KERNEL_ADDRESS_DATA_BASE (KNOWN_FACTS 55: the survey's
                                         * data offsets are image offsets; DATA_BASE is 0xcc0000 above the text base and adding it reads the wrong object).  ps5_stage.c validates the
                                         * loader's value and then sets this field to `text`. */
};

int ps5_stage_main(const struct ps5_module_ctx *ctx, unsigned op, void *td, const ps5_u64 *uap);
#endif

#endif /* PS5_ABI_H */
