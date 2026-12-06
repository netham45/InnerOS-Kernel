/*
 * ps5_tables.c - the PS5 import and ABI tables (docs/PS5_PORT_PLAN.md 2.3, 4.2).
 *
 * `struct lkl_kimports` is filled here, inside the blob, from the typed survey bindings (ps5_bound_table.h, generated from
 * ps5/iface/ps5_bindings.json) and the two kernel bases the loader's 504 call carries; nothing about kernel addresses is a
 * constant of the build.  Each required import ends in exactly one of four states:
 *
 *   RAW      address = base + raw offset.  Rule: the survey's verdict is one_to_one with no adapter flag, OR the import
 *            is in `reviewed_raw` below (call ABI identical; the survey's present_different is a semantic difference the
 *            core is written not to depend on - reason beside each name).
 *   ADAPTED  an in-blob thunk over the raw entry, because the Sony call shape differs (kmem_malloc, free_soname).
 *   REFUSED  required by INIT's validation but not yet adapted: a thunk that logs `ps5: UNADAPTED import <name>` into the
 *            core's log ring and returns ENOSYS.  Stages <= 2 never call an import (tests/ps5_shim_host.c proves it);
 *            stage 3 (BOOT) is refused while ps5_tables_refused() is not empty for the names BOOT needs.
 *   NULL     optional imports without a proven address (the core degrades, the plan keeps them NULL on the PS5).
 */
#include "lkl_host.h"
#include "ps5_tables.h"
#include "ps5_adapt.h"
#include "ps5_ad_wait.h"
#include "ps5_ad_fdnet.h"
#include "ps5_ad_bridgenet.h"
#include "ps5_ad_shmkq.h"
#include "ps5_ad_shmmap.h"
void ps5_sig_scratch_install(void);
#include "ps5_pri.h"
#include "ps5_ad_signal.h"
#include "ps5_ad_fpu.h"
#include "ps5_ad_gdt.h"
#include "ps5_ad_ldt.h"

/* i386 guests (docs/ps5_p3/i386.md): binds update_gdt_fsbase/gsbase and ldt_set (blob-side pointers only, no kernel text written or read) and reads max_ldt_segment live.  Default OFF: a blob built
 * without it is the sealed behaviour (every ELF32 exec fails -ENOSYS, no i386 code of the core can run); the i386 blob (-DLKL_PS5_I386=1) is a separate sealed build for the short i386 console session. */
#ifndef LKL_PS5_I386
#define LKL_PS5_I386 0
#endif
#include "ps5_ad_thread2.h"
#include "ps5_ad_thread1.h"
#include "ps5_mm_adapt.h"
#include "ps5_ram.h"
#include "ps5_bound_table.h"

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;
#define U64(p) (*(ps5_u64a *)&(p))

struct reviewed {
    const char *name;
    const char *why;
};

static const struct reviewed reviewed_raw[] = {
    { "copyin", "same (user, kernel, len) ABI; the PS5-only process gate byte makes it fail with EFAULT, never succeed wrongly" },
    { "copyout", "as copyin" },
    { "copyinstr", "as copyin" },
    { "_sleep", "seven-argument ABI identical; interruptibility is priority & 0x1000: the core passes kabi k_PCATCH (4096)" },
    { "critical_enter", "no-argument helper; it counts in td+0x47c, which only the unwind-safety thunk reads (not yet bound)" },
    { "mtx_init", "word-pointer ABI identical; the unowned word is 4 (native 0): the core never interprets a lock word" },
    { "mtx_destroy_", "as mtx_init" },
    { "mtx_lock_flags_", "as mtx_init" },
    { "mtx_unlock_flags_", "as mtx_init" },
    { "mtx_unlock_spin_flags_", "as mtx_init" },
    { "PHYS_TO_VM_PAGE", "one-argument lookup; the four 4 KiB physical pages of a 16 KiB group return the same 0x78-byte descriptor (survey: dis 0x6346a0), which is what the adapters expect" },
    { "kern_clock_gettime", "(td, clock, timespec *) identical; CLOCK_MONOTONIC carries a fixed positive offset: guest time only" },
};

/* ---------------------------------------------------------------- adapters */

static ps5_u64 raw_kmem_malloc;     /* 0x52a940(arena, size, flags, low, high, memattr) */
static ps5_u64 raw_free;            /* 0xc04cf0(ptr, type) */
static ps5_u64 addr_m_soname;       /* &M_SONAME */

/* The core's kmem_malloc is the FreeBSD 11 three-argument form.  The Sony allocator takes the arena first and three more
 * register arguments (physical low/high bounds and a memory attribute); the plan's ordinary call is (arena, n, flags, 0, ~0, 6). */
static ps5_u64 ps5_ki_kmem_malloc(void *vmem, ps5_u64 size, int flags)
{
    return ((ps5_u64 (*)(void *, ps5_u64, int, ps5_u64, ps5_u64, long))raw_kmem_malloc)(vmem, size, flags, 0, ~0ull, 6);
}

/* free_soname(sa) is a loader thunk on every tier: free(sa, M_SONAME). */
static void ps5_ki_free_soname(void *sa)
{
    ((void (*)(void *, void *))raw_free)(sa, (void *)addr_m_soname);
}

/* ---------------------------------------------------------------- refusal thunks */

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
static volatile ps5_u32 refusal_calls;

static long ps5_refused(const char *name)
{
    __atomic_add_fetch(&refusal_calls, 1, __ATOMIC_RELAXED);
    lkl_printf("ps5: UNADAPTED import %s called\n", name);
    return LKL_ENOSYS;
}

#define X(f) static long ps5_refuse_##f(void) { return ps5_refused(#f); }
LKL_KIMPORTS_REQUIRED(X)
#undef X

ps5_u32 ps5_tables_refusal_calls(void)
{
    return __atomic_load_n(&refusal_calls, __ATOMIC_RELAXED);
}

static const char *const refused_names[] = {
#define X(f) #f,
    LKL_KIMPORTS_REQUIRED(X)
#undef X
};
static ps5_u64 const refuse_thunks[] = {
#define X(f) (ps5_u64)ps5_refuse_##f,
    LKL_KIMPORTS_REQUIRED(X)
#undef X
};

ps5_u32 ps5_tables_refused(const struct lkl_kimports *imp, const char **names, ps5_u32 max)
{
    ps5_u32 n = 0, i = 0;

#define X(f) if (U64(imp->f) == refuse_thunks[i++]) { if (names && n < max) names[n] = refused_names[i - 1]; n++; }
    LKL_KIMPORTS_REQUIRED(X)
#undef X
    return n;
}

/* ---------------------------------------------------------------- build */

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int is_adapter(ps5_u64 v)
{
    return v == (ps5_u64)ps5_ki_kmem_malloc || v == (ps5_u64)ps5_ki_free_soname || v == (ps5_u64)ps5_ki_page_block_alloc ||
           v == (ps5_u64)ps5_ki_page_block_free || v == (ps5_u64)ps5_ki_pmap_qenter || v == (ps5_u64)ps5_ki_pmap_qremove ||
           v == (ps5_u64)ps5_ki_pause_sbt || v == (ps5_u64)ps5_ki_kern_wait6 || v == (ps5_u64)ps5_ki_vm_map_remove ||
           v == (ps5_u64)ps5_ki_thread_alloc ||
           v == (ps5_u64)ps5_ki_thread_free ||
           v == (ps5_u64)ps5_ki_thread_link ||
           v == (ps5_u64)ps5_ki_kern_thr_alloc ||
           v == (ps5_u64)ps5_ki_thread_lock_flags_ ||
           v == (ps5_u64)ps5_ki_thread_cow_get ||
           v == (ps5_u64)ps5_ki_cpu_copy_thread ||
           v == (ps5_u64)ps5_ki_thread_single ||
           v == (ps5_u64)ps5_ki_endpoint_cred_set ||
           v == (ps5_u64)ps5_ki_fpugetregs ||
           v == (ps5_u64)ps5_ki_fpusetregs ||
           v == (ps5_u64)ps5_ki_tdsignal ||
           v == (ps5_u64)ps5_ki_kern_sigaction ||
           v == (ps5_u64)ps5_ki_fget ||
           v == (ps5_u64)ps5_ki_kern_openat ||
           v == (ps5_u64)ps5_ki_kern_fsync ||
           v == (ps5_u64)ps5_ki_kern_socket ||
           v == (ps5_u64)ps5_ki_kern_listen ||
           v == (ps5_u64)ps5_ki_kern_accept ||
           v == (ps5_u64)ps5_ki_kern_sendit ||
           v == (ps5_u64)ps5_ki_kern_recvit ||
           v == (ps5_u64)ps5_ki_kern_setsockopt ||
           v == (ps5_u64)ps5_ki_kern_getsockopt ||
           v == (ps5_u64)ps5_ki_kern_shutdown ||
           v == (ps5_u64)ps5_ki_soupcall_set ||
           v == (ps5_u64)ps5_ki_soupcall_clear ||
           v == (ps5_u64)ps5_ki_solisten_upcall_set;
}

static int is_reviewed(const char *name)
{
    ps5_u32 i;

    for (i = 0; i < sizeof(reviewed_raw) / sizeof(reviewed_raw[0]); i++)
        if (streq(reviewed_raw[i].name, name))
            return 1;
    return 0;
}

static ps5_u64 raw_to_va(const struct ps5_bases *b, char space, ps5_u64 raw)
{
    return (space == 'T' ? b->text : b->data) + raw;
}

void ps5_tables_build(const struct ps5_bases *b, struct lkl_kimports *imp, struct lkl_kabi *abi,
                      struct ps5_table_stats *st)
{
    ps5_u32 i;
    int stathz;

    lkl_zero(imp, sizeof(*imp));
    lkl_zero(st, sizeof(*st));
    imp->magic = LKL_KIMPORTS_MAGIC;
    imp->version = LKL_KIMPORTS_VERSION;
    imp->size = sizeof(*imp);
    imp->target_major = 11;

    /* RAW: every survey-proven address whose rule above says "call ABI identical". */
#define X(f, sp, off, verdict, adapter) \
    if (((verdict) == 1 && !(adapter)) || is_reviewed(#f)) \
        U64(imp->f) = raw_to_va(b, #sp[0], off);
    PS5_BOUND_KIMPORTS(X)
#undef X
    /* 10.60 tdfind: the TID hash lookup returns with the matching process's
     * +0x148 mutex held (see the tidhash_add survey's find-after-add proof). */
    U64(imp->tdfind) = raw_to_va(b, 'T', 0xb8a5a0ull);
    /* ADAPTED: the raw entries the thunks wrap, then the thunks themselves. */
    raw_kmem_malloc = b->text + 0x52a940ull;
    raw_free = b->text + 0xc04cf0ull;
    addr_m_soname = b->data + 0x1aaa0a0ull;
    U64(imp->kmem_malloc) = (ps5_u64)ps5_ki_kmem_malloc;
    U64(imp->free_soname) = (ps5_u64)ps5_ki_free_soname;
    {   /* ps5_adapt.c: page blocks, pmap_qenter/qremove, pause_sbt, thread_unwind_safe (BOOT answers Q1-Q6, Q14) */
        struct ps5_raw r;

        r.alloc_contig = (void *(*)(void *, ps5_u64, int, ps5_u64, ps5_u64, ps5_u64, ps5_u64, ps5_u64, int))(b->text + PS5_RAW_VM_PAGE_ALLOC_CONTIG);
        r.unwire = (int (*)(void *, ps5_u32))(b->text + PS5_RAW_VM_PAGE_UNWIRE);
        r.page_free = (void (*)(void *))(b->text + PS5_RAW_VM_PAGE_FREE);
        r.page_zero = (void (*)(void *))(b->text + PS5_RAW_PAGE_ZERO);
        r.qenter = (void (*)(ps5_u64, void **, int))(b->text + PS5_RAW_PMAP_QENTER);
        r.qremove = (void (*)(ps5_u64, int))(b->text + PS5_RAW_PMAP_QREMOVE);
        r.sleep_ = (int (*)(const void *, void *, int, const char *, long long, long long, int))(b->text + PS5_RAW_SLEEP);
        ps5_adapt_bind(&r);
    }
    U64(imp->page_block_alloc) = (ps5_u64)ps5_ki_page_block_alloc;
    U64(imp->page_block_free) = (ps5_u64)ps5_ki_page_block_free;
    U64(imp->pmap_qenter) = (ps5_u64)ps5_ki_pmap_qenter;
    U64(imp->pmap_qremove) = (ps5_u64)ps5_ki_pmap_qremove;
    U64(imp->pause_sbt) = (ps5_u64)ps5_ki_pause_sbt;
    U64(imp->thread_unwind_safe) = (ps5_u64)ps5_ki_thread_unwind_safe;
    ps5_ad_wait_bind(b);                    /* ps5_ad_wait.c: kern_wait6, vm_map_remove (docs/ps5_ad/wait.md) */
    ps5_ad_wait_install(imp);
    ps5_ad_fdnet_bind(b);
    ps5_ad_fdnet_install(imp);
    ps5_ad_bridgenet_bind(b);               /* ps5_ad_bridgenet.c: kern_socketpair, kern_writev, kern_readv, m_get2 (OPTIONAL imports; docs/ps5_ad/bridgenet.md) */
    ps5_ad_bridgenet_install(imp);
    ps5_ad_shmkq_bind(b);                   /* ps5_ad_shmkq.c: kern_ftruncate, shm_create, shm_file_info, kq_op (OPTIONAL; shm_map/shm_unmap come from ps5_ad_shmmap below) */
    ps5_ad_shmkq_install(imp);
    ps5_ad_shmmap_bind(b);                  /* ps5_ad_shmmap.c: shm_map, shm_unmap (OPTIONAL; object-page route: docs/ps5_ad/shmmap.md) */
    ps5_ad_shmmap_install(imp);
    ps5_ad_signal_bind(b, 0);
    ps5_sig_scratch_install();            /* ps5_sig_scratch.c: the kern_sigaction scratch page (endpoint readiness audit F1: without it every endpoint start fails ENOSYS) */
    ps5_ad_signal_install(imp);
    ps5_ad_fpu_bind(b);
    ps5_ad_fpu_install(imp);
#if LKL_PS5_I386
    ps5_ad_gdt_bind(b);                     /* ps5_ad_gdt.c: update_gdt_fsbase / update_gdt_gsbase (OPTIONAL; installed only over the entries' prologue bytes: docs/ps5_ad/gdt.md) */
    ps5_ad_gdt_install(imp);
    ps5_ad_ldt_bind(b);                     /* ps5_ad_ldt.c: ldt_set (OPTIONAL; allocate + validated store under dt_lock: docs/ps5_ad/ldt.md) */
    ps5_ad_ldt_install(imp);
#endif
    ps5_ad_thread2_bind(b);
    ps5_ad_thread2_install(imp);
    ps5_ad_thread1_bind(b);
    ps5_ad_thread1_install(imp);
    ps5_mm_bind(b, imp);
    ps5_pri_bind(b->text, imp);   /* LKL_PRI_ELEVATE != 0: sched_prio under the thread lock for the kthreads and the endpoint entries (ps5_pri.c); otherwise nothing */
    lkl_host_ram_exports_live = ps5_ram_exports_live;       /* the gpu device holds in-place DETACH/UNREF while a window of a lost server lives */
    ps5_ram_bind(b->text);        /* ps5_mm_adapt.c: the user-pmap entries of the projector (mm_proj_target.inc, mm_pte.c); needs the raw mtx_lock_flags_/mtx_unlock_flags_ bound above */

    /* Optional imports: counted before the refusal pass (which only touches required ones). */
#define X(f) if (U64(imp->f)) st->optional_bound++; else st->optional_null++;
    LKL_KIMPORTS_OPTIONAL(X)
#undef X
    /* The core's `printf` diagnostic import must stay NULL in production (survey note), even though the raw entry is known. */
    if (U64(imp->printf)) {
        U64(imp->printf) = 0;
        st->optional_bound--;
        st->optional_null++;
    }

    /* REFUSED: every required import still unbound (or bound only as an unreviewed present_different raw entry). */
    i = 0;
#define X(f) \
    if (!U64(imp->f)) { U64(imp->f) = refuse_thunks[i]; st->refused++; } \
    else if (is_adapter(U64(imp->f))) st->adapted++; \
    else st->raw++; \
    i++;
    LKL_KIMPORTS_REQUIRED(X)
#undef X

    /* ---- kabi ---- */
    lkl_zero(abi, sizeof(*abi));
    abi->magic = LKL_KABI_MAGIC;
    abi->version = LKL_KABI_VERSION;
    abi->size = sizeof(*abi);
    abi->target_major = 11;
    abi->target_flags = LKL_KABI_T_PS5;
    /* Every offset starts ABSENT; INIT refuses a required one that nothing below bound. */
#define X(s, f) abi->s##_##f = LKL_KABI_ABSENT;
    LKL_KABI_OFFSETS(X)
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
#define X(s, f, v) abi->s##_##f = (v);
    PS5_BOUND_KABI_OFFSETS(X)
#undef X
#define X(s, v) abi->sizeof_##s = (v);
    PS5_BOUND_KABI_SIZES(X)
#undef X
#define X(c, v) abi->k_##c = (v);
    PS5_BOUND_KABI_CONSTS(X)
#undef X
    /* Decided by hand (the survey marks them unproven or absent); docs/PS5_RESEARCH_ANSWERS.md section in brackets. */
    abi->proc_p_emuldata = 0xbb8;           /* [4] positional inference; the core frees its own td_emuldata */
    abi->thread_td_emuldata = 0x518;        /* [4] */
    abi->pcb_pcb_save = 0x148;              /* the pcb's save POINTER (FreeBSD 11's pcb_save): equals the inline save area at pcb+0x1c0 outside an fpu_kern section (0xa507a9, 0xa50b23, 0xa50caa, 0x24b42f; docs/ps5_ad/fpu.md) */
    abi->sysentvec_sv_minuser = 0x68;       /* [3] inferred candidate, zero on the stock vector */
    abi->sizeof_sysentvec = 0x120;          /* [3] copy extent, self pointer at +0x108 */
    abi->k_SYSENT_FLAGS_SIZE = 4;           /* [3] four bytes available between sy_flags +0x28 and sy_thrcnt +0x2c */
    abi->k_M_EXEC = 0;                      /* [2] absent: kernel malloc is NX, executability is by PTE */
#if LKL_PS5_I386
    abi->k_LDT_MAX = (ps5_u32)*(const volatile int *)(b->data + PS5_LDT_RAW_MAX_LDT);   /* max_ldt_segment (1024 in the image), read live: the LDT size the native allocator uses (docs/ps5_ad/ldt.md) */
#else
    abi->k_LDT_MAX = 0;                     /* unknown until read from max_ldt_segment (the i386 build reads it live) */
#endif
    /* Retail statclock increments td_uticks only on its user-mode branch.
     * Read its live frequency; TSC time between entries includes preemption.
     */
    stathz = *(const volatile int *)(b->data + PS5_BOUND_STATHZ);
    abi->k_UTICK_NS = stathz > 0 ? 1000000000u / (unsigned int)stathz : 0;
    abi->capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS;    /* [3] fetch is (td, sa) with a stack record; no td_sa */
    /* ABSENT by survey: sv_onexit/ontdexit/onexec, p_handler, original_code, fr_flags2, td_sa stay LKL_KABI_ABSENT. */
}
