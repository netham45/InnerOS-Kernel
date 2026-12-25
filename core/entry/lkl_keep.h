/*
 * lkl_keep.h - core control state that lives in .lkl_keep: outside the data
 * and bss ranges, so RESET (data restore + bss zero) never touches it, and
 * inside the blob, so the cloned vectors are reachable by the loader's
 * [base, base+total_size) p_sysent scan.
 *
 * Freestanding; no BSD headers.  Everything FreeBSD goes through
 * lkl_core_imports / lkl_core_kabi.
 */
#ifndef LKL_KEEP_H
#define LKL_KEEP_H

#include "lkl_core_abi.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"

/* EINVAL that records where it came from (file code f: 1 keep.c, 2 vec.c, 3 ctl.c, 4 vec_build). */
#define LKL_REJECT(f) (lkl_keep.init_why = (f) * 100000u + __LINE__, LKL_EINVAL)
#define LKL_HIDDEN  __attribute__((visibility("hidden")))
#define LKL_KEEP_SECTION(name) __attribute__((section(".lkl_keep." name), visibility("hidden"), used))

/* FreeBSD malloc(9) flags identical on 11.4 and 14.4. */
#define LKL_M_NOWAIT  0x0001
#define LKL_M_WAITOK  0x0002
#define LKL_M_ZERO    0x0100

/* Static storage for one cloned sysentvec + sysent table. */
#define LKL_VEC_MAX_SIZE      1024u   /* sizeof(struct sysentvec) upper bound */
#define LKL_VEC_MAX_ENTRIES   1024u   /* sv_size upper bound */
#define LKL_VEC_MAX_SYSENT    64u     /* sizeof(struct sysent) upper bound */

struct lkl_vecmem {
    _Alignas(16) lkl_u8 vec[LKL_VEC_MAX_SIZE];
    _Alignas(16) lkl_u8 table[LKL_VEC_MAX_ENTRIES * LKL_VEC_MAX_SYSENT];
};

enum lkl_life_counter {
    LKL_LIFE_PROC_VEC = 0,          /* endpoint processes on a blob vector (not controllers) */
    LKL_LIFE_KTHREAD,
    LKL_LIFE_CALLOUT,
    LKL_LIFE_UPCALL,
    LKL_LIFE_COUNT
};

struct lkl_keep {
    volatile lkl_u32 reloc_state;   /* MUST stay first: entry.S; 0 none, 1 relocating, 2 done */
    volatile lkl_u32 stage_lock;    /* INIT staging guard */
    volatile lkl_u32 init_state;    /* 0 none, 2 done */
    volatile lkl_u32 state;         /* enum lkl_state */
    volatile lkl_u32 prev_state;    /* state before SEAL */
    volatile lkl_u32 dead_reason;
    volatile lkl_u32 reset_active;
    volatile lkl_u32 inflight;      /* threads inside a blob entry */
    volatile lkl_u32 life[LKL_LIFE_COUNT];
    lkl_u32 booted;                 /* a BOOT claimed since INIT/RESET (K1); cleared by RESET */
    lkl_u32 host_up;                /* lkl_host_init() done (K1: between BOOT and teardown) */
    lkl_u32 prepared;               /* host_up was brought up by LKL_CTL_PREPARE (BOOT adopts it); cleared when the host layer is finalised */
    volatile lkl_u32 guest_init_ready; /* BOOT passed lkl_init; PREPARE's host_up alone cannot call kernel snapshot helpers */
    lkl_u32 dev_up;                 /* lkl_dev_init() done */
    lkl_u32 net_up;                 /* lkl_net_init() done */
    lkl_u32 proc_up;                /* lkl_proc_init() done (endpoint processes) */
    lkl_u32 pid1_orderly;           /* PID 1 left Linux through reboot(2)/halt (informational; HALT still required) */
    lkl_u32 sys_ctl_num;
    lkl_u32 init_why;               /* last INIT rejection: file*100000 + line (diagnostics) */
    const char *init_why_str;       /* ... and the offending table field when known */
    volatile lkl_u64 boot_generation;
    volatile lkl_u64 wired_bytes;   /* wired kernel memory owned by the core (K1 RAM blocks) */
    lkl_u64 native_vec;             /* the INIT caller's p_sysent */
    lkl_u64 ctl_vec;                /* &ctl_mem.vec */
    lkl_u64 linux64_vec;            /* &linux64_mem.vec */
    struct lkl_vecmem ctl_mem;
    struct lkl_vecmem linux64_mem;
    volatile lkl_u32 fini_step;     /* FINI progress outside RESET-cleared BSS; header.fini_step_off publishes its image offset */
    volatile lkl_u32 boot_fini_gate; /* 0 idle, 1 BOOT/PREPARE, 2 FINI; fail-closed ownership across loader dispatch and ctl */
};

extern struct lkl_keep lkl_keep LKL_HIDDEN;
extern struct lkl_kimports lkl_core_imports LKL_HIDDEN;
extern struct lkl_kabi lkl_core_kabi LKL_HIDDEN;
extern struct lkl_blob_header lkl_blob_header LKL_HIDDEN;

#define lki  (&lkl_core_imports)
#define kab  (&lkl_core_kabi)

/* --- small helpers (no libc, no memcpy symbols) -------------------------- */
static inline void lkl_copy(void *dst, const void *src, lki_ulong n)
{
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
}
static inline void lkl_zero(void *dst, lki_ulong n)
{
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(0) : "memory");
}
static inline int lkl_equal(const void *a, const void *b, lki_ulong n)
{
    const lkl_u8 *x = a, *y = b;
    while (n--)
        if (*x++ != *y++)
            return 0;
    return 1;
}

static inline lkl_u32 lkl_ld32(const volatile lkl_u32 *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static inline void lkl_st32(volatile lkl_u32 *p, lkl_u32 v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
static inline int lkl_cas32(volatile lkl_u32 *p, lkl_u32 from, lkl_u32 to)
{
    return __atomic_compare_exchange_n(p, &from, to, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* Caller memory after INIT (pointers per call flags). */
static inline int lkl_caller_in(unsigned cf, void *dst, const void *src, lki_ulong n)
{
    if (!src)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) { lkl_copy(dst, src, n); return 0; }
    return lki->copyin(src, dst, n);
}
static inline int lkl_caller_out(unsigned cf, const void *src, void *dst, lki_ulong n)
{
    if (!dst)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) { lkl_copy(dst, src, n); return 0; }
    return lki->copyout(src, dst, n);
}

/* K1 test ops (test_k1.c, LKL_CORE_TEST only): VFS, FAULT, STACK, HOSTOPS. */
int lkl_k1_test_op(void *td, unsigned op, void *arg, unsigned cf) LKL_HIDDEN;
unsigned long lkl_core_guard_stack_high_water(unsigned long *stack_bytes) LKL_HIDDEN;

/* --- lifetime counters (plan section 5): unload requires all zero -------- */
static inline void lkl_life_inc(enum lkl_life_counter c) { __atomic_add_fetch(&lkl_keep.life[c], 1, __ATOMIC_SEQ_CST); }
static inline void lkl_life_dec(enum lkl_life_counter c) { __atomic_sub_fetch(&lkl_keep.life[c], 1, __ATOMIC_SEQ_CST); }

/* --- state machine ------------------------------------------------------- */
int  lkl_state_cas(lkl_u32 from, lkl_u32 to) LKL_HIDDEN;
/* Any state -> DEAD (except SEALED/NONE).  reason must be nonzero. */
void lkl_core_set_dead(lkl_u32 reason) LKL_HIDDEN;
void lkl_guard_arm(void) LKL_HIDDEN;        /* BOOT: shadow of host_ops/imports/kabi/lkl_ops (guard.c) */
void lkl_guard_report(void) LKL_HIDDEN;     /* first DEAD transition: "core: GUARD ..." ring lines */

/* --- K1: boot.c ------------------------------------------------------------ */
#define LKL_CORE_DEAD_PID1  6    /* dead_reason: PID 1 died by a signal / crash */
#define LKL_EOWNERDEAD  96       /* FreeBSD errno: the core is DEAD (containment fired) */
#define LKL_EIO         5
int lkl_core_boot(void *td, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_core_halt(void *td, lkl_u32 timeout_ms) LKL_HIDDEN;
void lkl_core_halt_body_bound(lkl_u32 ms) LKL_HIDDEN;
int lkl_target_ram_ctl(void *td, struct lkl_ctl_ram_args *a) LKL_HIDDEN;   /* LKL_CTL_RAM on a LKL_TARGET_RAM_DONATION target (core/target/ps5/ps5_ram.c); never referenced elsewhere */
int lkl_target_rammap_ctl(void *td, struct lkl_ctl_rammap_args *a) LKL_HIDDEN;   /* LKL_CTL_RAMMAP (core/target/ps5/ps5_ram.c); never referenced elsewhere */
int lkl_core_prepare(void *td, void *arg, unsigned cf) LKL_HIDDEN;      /* LKL_CTL_PREPARE (boot.c) */    /* the Linux halt body's bound for the next HALT; 0 = default (boot.c) */
int lkl_core_halt_boot(lkl_u32 timeout_ms) LKL_HIDDEN;      /* HALT while a BOOT is in progress: DEAD + drain (boot.c) */
/* DEAD/HALTED drain: join LKL threads, free devices+RAM, fini the host layer.
 * No-op when the host layer is down.  EBUSY if threads remain (or are parked). */
int lkl_core_teardown(lkl_u32 timeout_ms) LKL_HIDDEN;
int lkl_core_log_read(void *arg, unsigned cf) LKL_HIDDEN;
struct lkl_net_stats;
/* shutdown.c (K6): unmount what PID 1 left mounted, as ring events; closing events after the teardown. */
struct lkl_rootfs_cfg;
int lkl_core_shutdown_cleanup(const struct lkl_rootfs_cfg *cfg) LKL_HIDDEN;
/* storage.c: LKL_CTL_STORAGE (lkl_core_abi.h). */
int lkl_core_storage_ctl(lkl_u32 cmd, lkl_u32 timeout_ms) LKL_HIDDEN;
int lkl_core_storage(lkl_u32 cmd, lkl_u32 timeout_ms) LKL_HIDDEN;       /* only the disks: for a controller whose GPU server does not run any more */
int lkl_core_storage_busy(void) LKL_HIDDEN;      /* its thread has not left Linux yet */
long lkl_core_storage_freeze_bound(void) LKL_HIDDEN;       /* freeze and wait, on a thread that is bound to the launcher already */
struct lkl_lease_brief;
void lkl_core_emit_halt_timeout_event(lkl_u32 timeout_ms);
void lkl_core_emit_quiesce_event(int result, lkl_u32 waited_ms, int why, const struct lkl_lease_brief *lease);
void lkl_core_emit_lease_trip_event(lkl_u32 threshold_ms, const struct lkl_lease_brief *lease);   /* the lease watchdog tripped: who held it (ring event, before DEAD) */
void lkl_core_emit_halt_events(int halt_result, int teardown_result, int linux_halted, const struct lkl_net_stats *ns) LKL_HIDDEN;
int lkl_core_spawn(void *td, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_core_wait(void *td, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_core_snapshot(void *td, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_core_console(void *td, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_core_frame_read(void *td, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_core_bridge(void *td, void *arg, unsigned cf) LKL_HIDDEN;
struct lkl_core_counts {
    lkl_u32 nproc_vec, nkthread, ncallout, nupcall;
    lkl_u64 wired_bytes;
};
void lkl_core_counts(struct lkl_core_counts *c) LKL_HIDDEN;
/* Run fn(arg) inside an entry frame on a private big stack with the fault pad
 * armed (td = curthread).  Returns fn's result, or LKL_EOWNERDEAD after the
 * core went DEAD and the thread was unwound.  Needs the host layer up. */
int lkl_core_guarded(void *td, int (*fn)(void *), void *arg) LKL_HIDDEN;
/* Mirror a host-layer DEAD into the core state (cheap; every entry calls it). */
void lkl_core_sync_dead(void) LKL_HIDDEN;

/* --- relocator / RESET image restore (host-testable, base = header addr) - */
int lkl_core_relocate(void *base) LKL_HIDDEN;
int lkl_core_reset_image(void *base) LKL_HIDDEN;

/* --- vectors ------------------------------------------------------------- */
int lkl_vec_build(void *td, lkl_u32 sys_ctl_num) LKL_HIDDEN;
int lkl_vec_attach(void *td, lkl_u32 *already) LKL_HIDDEN;
int lkl_vec_detach(void *td, lkl_u32 *was_attached) LKL_HIDDEN;      /* LKL_CTL_DETACH (vec.c) */

/* --- tables -------------------------------------------------------------- */
int lkl_tables_validate(const struct lkl_kimports *imp, const struct lkl_kabi *kb) LKL_HIDDEN;

/* the asm entry; its address is stored in the ctl slot */
int lkl_ctl_entry(void *td, struct lkl_sys_ctl_args *uap) LKL_HIDDEN;

#endif
