/*
 * ctl.c - control-op dispatcher: INIT, ATTACH, STATE, LIFECYCLE, HALT, RESET.
 *
 * Entered through lkl_ctl_entry (sysent sy_call, user pointers) or
 * lkl_blob_ctl (loader, kernel pointers) after entry.S relocated the image.
 * Nothing here prints or allocates.  BOOT, SPAWN, WAIT, LOG_READ, SNAPSHOT and
 * FRAME_READ belong to K1+ and return ENOSYS.
 *
 * Concurrency rules:
 *   - every entry counts itself in keep.inflight; LIFECYCLE reports the others;
 *   - RESET sets reset_active, then requires inflight == 1 (only itself); an
 *     entry that raced it sees reset_active and returns EBUSY;
 *   - INIT serialises on keep.stage_lock (EBUSY for a concurrent INIT);
 *   - BOOT/PREPARE and the PS5 FINI dispatcher share keep.boot_fini_gate:
 *     FINI must not tear down the host while BOOT/PREPARE is still inside ctl.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_ft.h"
#include "lkl_lease.h"
#include "lkl_target.h"
#if LKL_TARGET_AMPR_DIAG
#include "ps5_ampr_diag.h"
#include "ps5_hwdecomp.h"
#endif
#include "lkl_balloon.h"
#include "lkl_host_backend.h"
#include "host_fs.h"
#if LKL_TARGET_DMEM_POOL
#include "window.h"
#endif
#if LKL_TARGET_G0_PROBE
#include "ps5_mm_selftest.h"
extern int lkl_printf(const char *fmt, ...);
#endif
#if LKL_CORE_TEST
#include "lkl_ctl_test.h"
#endif

/* Bounce buffers for INIT; .bss, protected by keep.stage_lock. */
static struct lkl_kimports stg_imp;
static struct lkl_kabi stg_abi;

/* ------------------------------------------------------------------ *
 * Caller memory.  Before INIT only header.boot_copyin exists (PS5 payload
 * passing user pointers); copyout is available only afterwards.
 * ------------------------------------------------------------------ */
typedef int (*copyin_fn)(const void *, void *, unsigned long);

static int c_in(unsigned cf, void *kdst, const void *src, lki_ulong n)
{
    copyin_fn fn;

    if (!src)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) {
        lkl_copy(kdst, src, n);
        return 0;
    }
    fn = lkl_ld32(&lkl_keep.init_state) == 2 ? lki->copyin
                                              : (copyin_fn)(unsigned long)lkl_blob_header.boot_copyin;
    if (!fn)
        return LKL_ENXIO;
    return fn(src, kdst, n);
}

static int c_out(unsigned cf, const void *ksrc, void *dst, lki_ulong n)
{
    if (!dst)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) {
        lkl_copy(dst, ksrc, n);
        return 0;
    }
    if (lkl_ld32(&lkl_keep.init_state) != 2)
        return LKL_ENXIO;
    return lki->copyout(ksrc, dst, n);
}

/* Copy in an arg struct whose first member is `u32 size`. */
static int get_args(unsigned cf, void *arg, void *kbuf, lki_ulong sz)
{
    lkl_u32 have;
    int e;

    e = c_in(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sz)
        return LKL_EINVAL;
    return c_in(cf, kbuf, arg, sz);
}

/* ------------------------------------------------------------------ *
 * INIT
 * ------------------------------------------------------------------ */
static int init_locked(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_init_args a;
    lkl_u8 prefix[16];
    int e;
    int already;

    /* args: magic, version, size first */
    e = c_in(cf, prefix, arg, sizeof(prefix));
    if (e)
        return e;
    a.magic = *(lkl_u64 *)prefix;
    a.version = *(lkl_u32 *)(prefix + 8);
    a.size = *(lkl_u32 *)(prefix + 12);
    if (a.magic != LKL_INIT_ARGS_MAGIC || a.version != LKL_CORE_ABI_VERSION ||
        a.size < sizeof(a))
        return LKL_REJECT(3);
    e = c_in(cf, &a, arg, sizeof(a));
    if (e)
        return e;
    if (a.flags != LKL_INIT_F_NONE || !a.kimports || !a.kabi)
        return LKL_REJECT(3);

    e = c_in(cf, &stg_imp, a.kimports, sizeof(stg_imp));
    if (e)
        return e;
    e = c_in(cf, &stg_abi, a.kabi, sizeof(stg_abi));
    if (e)
        return e;
    e = lkl_tables_validate(&stg_imp, &stg_abi);
    if (e)
        return e;
    if (stg_imp.version != lkl_blob_header.kimports_version ||
        stg_abi.version != lkl_blob_header.kabi_version)
        return LKL_REJECT(3);
    stg_imp.size = sizeof(stg_imp);
    stg_abi.size = sizeof(stg_abi);

    already = lkl_ld32(&lkl_keep.init_state) == 2;
    if (already) {
        if (!lkl_equal(&stg_imp, &lkl_core_imports, sizeof(stg_imp)) ||
            !lkl_equal(&stg_abi, &lkl_core_kabi, sizeof(stg_abi)) ||
            a.sys_ctl_num != lkl_keep.sys_ctl_num)
            return LKL_REJECT(3);
        e = LKL_EALREADY;
    } else {
        if (lkl_ld32(&lkl_keep.state) != LKL_STATE_NONE)
            return LKL_ENXIO;
        lkl_copy(&lkl_core_imports, &stg_imp, sizeof(stg_imp));
        lkl_copy(&lkl_core_kabi, &stg_abi, sizeof(stg_abi));
        e = lkl_vec_build(td, a.sys_ctl_num);
        if (e) {
            lkl_zero(&lkl_core_imports, sizeof(lkl_core_imports));
            lkl_zero(&lkl_core_kabi, sizeof(lkl_core_kabi));
            return e;
        }
        lkl_st32(&lkl_keep.guest_init_ready, 0);  /* a new INIT/soft re-arm must discard the previous guest's readiness */
        lkl_st32(&lkl_keep.state, LKL_STATE_BOOTING);
        lkl_st32(&lkl_keep.init_state, 2);
    }

    a.out_state = lkl_ld32(&lkl_keep.state);
    a.out_blob_version = lkl_blob_header.version;
    a.out_base = lkl_blob_header.relocated_base;
    {
        int e2 = c_out(cf, &a, arg, sizeof(a));
        if (e2 && !e)
            e = e2;     /* INIT succeeded; the caller just cannot see the result */
    }
    return e;
}

static int op_init(void *td, void *arg, unsigned cf)
{
    int e;

    if (!lkl_cas32(&lkl_keep.stage_lock, 0, 1))
        return LKL_EBUSY;
    e = init_locked(td, arg, cf);
    lkl_st32(&lkl_keep.stage_lock, 0);
    return e;
}

/* ------------------------------------------------------------------ *
 * STATE / ATTACH / HALT / RESET / LIFECYCLE
 * ------------------------------------------------------------------ */
extern unsigned long long lkl_guest_monotonic_ns(void);         /* kernel time.c: callable without the CPU lease */

static int op_state(void *arg, unsigned cf)
{
    struct lkl_ctl_state_args a;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    a.flags = lkl_ld32(&lkl_keep.pid1_orderly) ? LKL_STATE_F_PID1_ORDERLY : 0;
    a.state = lkl_ld32(&lkl_keep.state);
    a.dead_reason = a.state == LKL_STATE_DEAD ? lkl_ld32(&lkl_keep.dead_reason) : 0;
    a.boot_generation = lkl_keep.boot_generation;
    a.booted = lkl_ld32(&lkl_keep.booted);
    a.guest_monotonic_ns = a.state == LKL_STATE_RUNNING ? lkl_guest_monotonic_ns() : 0;
    return c_out(cf, &a, arg, sizeof(a));
}

static int op_attach(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_attach_args a;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    e = lkl_vec_attach(td, &a.out_already);
    if (e)
        return e;
    return c_out(cf, &a, arg, sizeof(a));
}

static int op_ram(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_ram_args a;
    int e;

    if (!LKL_TARGET_RAM_DONATION)
        return LKL_ENOSYS;
    e = get_args(cf, arg, &a, sizeof(a));
    if (e)
        return e;
    if (a.cmd < LKL_RAM_DONATE || a.cmd > LKL_RAM_PROBE || (a.cmd == LKL_RAM_PROBE && (a.count == 0 || a.count > 8)) || (a.flags & ~(LKL_RAM_F_LEAVES | LKL_RAM_F_DMAP | LKL_RAM_F_KLEAVES)) != 0 || (a.cmd == LKL_RAM_DONATE && (a.count == 0 || a.count > LKL_RAM_MAX_EXTENTS)) || (a.cmd == LKL_RAM_ARENA && (a.count < LKL_RAM_ARENA_MAP || a.count > LKL_RAM_ARENA_DMAPWALK)))
        return LKL_EINVAL;
    e = lkl_target_ram_ctl(td, &a);
    if (c_out(cf, &a, arg, sizeof(a)) != 0 && e == 0)
        e = LKL_EFAULT;
    return e;
}

static int op_rammap(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_rammap_args a;
    int e;

    if (!LKL_TARGET_RAM_DONATION)
        return LKL_ENOSYS;
    e = get_args(cf, arg, &a, sizeof(a));
    if (e)
        return e;
    if (a.cmd < LKL_RAMMAP_MAP || a.cmd > LKL_RAMMAP_WINDOW_CLOSE || (a.flags & ~LKL_RAMMAP_F_WRITE) != 0 || (a.cmd == LKL_RAMMAP_MAP && (a.count == 0 || a.count > LKL_RAMMAP_MAX_SEGS)))
        return LKL_EINVAL;
    e = lkl_target_rammap_ctl(td, &a);
    if (c_out(cf, &a, arg, sizeof(a)) != 0 && e == 0)
        e = LKL_EFAULT;
    return e;
}

static int op_dmempool(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_dmempool_args a;
    int e;

#if !LKL_TARGET_DMEM_POOL
    (void)td; (void)arg; (void)cf; (void)a; (void)e;
    return LKL_ENOSYS;
#else
    e = get_args(cf, arg, &a, sizeof(a));
    if (e)
        return e;
    if (a.cmd < LKL_DMEMPOOL_EXPORT || a.cmd > LKL_DMEMPOOL_QUERY_BO || a.flags != 0)
        return LKL_EINVAL;
    e = lkl_target_dmempool_ctl(td, &a);
    if (e == 0 && a.cmd == LKL_DMEMPOOL_BUSY)
        a.nslots = lkl_win_pool_busy(a.handle, a.va, a.len);          /* after the target's range check; the window owns the slots */
    if (c_out(cf, &a, arg, sizeof(a)) != 0 && e == 0)
        e = LKL_EFAULT;
    return e;
#endif
}

static int op_balloon(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_balloon_args a;
    int e;

    if (!LKL_TARGET_RAM_DONATION && !LKL_CORE_TEST)   /* test blobs: the VM tier's test owner (core/dev/dev_balloon.c) */
        return LKL_ENOSYS;
    e = get_args(cf, arg, &a, sizeof(a));
    if (e)
        return e;
    if (a.cmd < LKL_BALLOON_TARGET || a.cmd > LKL_BALLOON_RUNS ||
        (a.flags & ~LKL_BALLOON_F_STARVED) != 0 || (a.flags != 0 && a.cmd != LKL_BALLOON_TARGET) || a.pad != 0)
        return LKL_EINVAL;
    e = lkl_dev_balloon_ctl(td, &a);
    if (c_out(cf, &a, arg, sizeof(a)) != 0 && e == 0)
        e = LKL_EFAULT;
    return e;
}

/* CPUSET: the calling thread's own CPU set (lkl_core_abi.h, struct lkl_ctl_cpuset_args). */
static int op_cpuset(void *td, void *arg, unsigned cf)
{
#if LKL_TARGET_FIXED_CPU_SET
    struct lkl_ctl_cpuset_args a;
    int e;

    e = get_args(cf, arg, &a, sizeof(a));
    if (e)
        return e;
    if ((a.cmd != LKL_CPUSET_SET && a.cmd != LKL_CPUSET_GET) || (a.flags & ~LKL_CPUSET_F_ONE_CPU) != 0 || (a.cmd == LKL_CPUSET_SET && a.mask == 0))
        return LKL_EINVAL;
    e = lkl_target_ps5_cpu_set_self(td, a.cmd == LKL_CPUSET_SET ? ((a.flags & LKL_CPUSET_F_ONE_CPU) ? 2 : 1) : 0, a.mask, &a.mask, &a.allowed, &a.kerrno);
    if (c_out(cf, &a, arg, sizeof(a)) != 0 && e == 0)
        e = LKL_EFAULT;
    return e;
#else
    (void)td;
    (void)arg;
    (void)cf;
    return LKL_ENOSYS;
#endif
}

#if LKL_CORE_TEST
int lkl_test_halt_unbooted_ready = -1;  /* host tests: -1 = the target's constant, 0/1 forces the policy */
#define HALT_UNBOOTED_READY() (lkl_test_halt_unbooted_ready >= 0 ? lkl_test_halt_unbooted_ready : LKL_TARGET_HALT_UNBOOTED_READY)
#else
#define HALT_UNBOOTED_READY() LKL_TARGET_HALT_UNBOOTED_READY
#endif

static int halt_state_machine(void *td, const struct lkl_ctl_halt_args *a)
{
    lkl_u32 s = lkl_ld32(&lkl_keep.state);

    if (s == LKL_STATE_HALTED)
        return 0;                       /* already stopped */
    if (s == LKL_STATE_DEAD)
        return lkl_core_teardown(a->timeout_ms);     /* drain so unload/RESET can proceed */
    if (s == LKL_STATE_RUNNING)
        return lkl_core_halt(td, a->timeout_ms);
    if (s == LKL_STATE_BOOTING && lkl_ld32(&lkl_keep.booted))
        return lkl_core_halt_boot(a->timeout_ms);    /* a BOOT is in progress (maybe for ever): abort it through DEAD and drain */
    if (s != LKL_STATE_BOOTING)
        return LKL_EBUSY;               /* HALTING elsewhere */
    if (HALT_UNBOOTED_READY() && !(a->flags & LKL_HALT_F_FINALISE))
        return 0;                       /* never booted (this arm is BOOTING without a BOOT in progress): nothing of LKL runs and the host layer stays PREPAREd, so the next controller can BIND/BOOT without a re-prepare (an app whose donation failed halts its core on the way out) */
    if (!lkl_state_cas(s, LKL_STATE_HALTING))
        return LKL_EBUSY;
    /* Never booted: nothing of LKL is running (no LKL kernel, callouts or upcalls).  A PREPAREd core still has its host layer (the kproc and the anchor thread): finalise it; a failure
     * declares the core DEAD so the next HALT drains it (HALTING could not be retried). */
    if (lkl_ld32(&lkl_keep.prepared)) {
        int e = lkl_core_teardown(a->timeout_ms);

        if (e) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
            return e;
        }
    }
    lkl_state_cas(LKL_STATE_HALTING, LKL_STATE_HALTED);
    return 0;
}

static int op_detach(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_detach_args a;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    e = lkl_vec_detach(td, &a.out_was_attached);
    if (e)
        return e;
    return c_out(cf, &a, arg, sizeof(a));
}

static int op_halt(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_halt_args a;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    if ((a.flags & LKL_HALT_F_BOUND_BODY) && a.timeout_ms)
        lkl_core_halt_body_bound(a.timeout_ms);
    e = halt_state_machine(td, &a);
    lkl_core_halt_body_bound(0);
    return e;
}

static int life_all_zero(void)
{
    struct lkl_core_counts c;

    lkl_core_counts(&c);
    return !c.nproc_vec && !c.nkthread && !c.ncallout && !c.nupcall && !c.wired_bytes;
}

static int op_reset(void *arg, unsigned cf)
{
    struct lkl_ctl_reset_args a;
    lkl_u32 s;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    if (!lkl_cas32(&lkl_keep.reset_active, 0, 1))
        return LKL_EBUSY;
    s = lkl_ld32(&lkl_keep.state);
    if ((s != LKL_STATE_HALTED && s != LKL_STATE_DEAD) || lkl_ld32(&lkl_keep.inflight) != 1) {
        e = LKL_EBUSY;
    } else if (s == LKL_STATE_DEAD && (e = lkl_core_teardown(0)) != 0) {
        /* DEAD: threads still unwinding or parked; retry later */
    } else if (!life_all_zero()) {
        e = LKL_EBUSY;
    } else {
        e = lkl_core_reset_image(&lkl_blob_header);
        if (e == 0) {
            lkl_keep.boot_generation++;
            lkl_keep.booted = 0;
            lkl_st32(&lkl_keep.pid1_orderly, 0);
            lkl_st32(&lkl_keep.dead_reason, 0);
            lkl_st32(&lkl_keep.state, LKL_STATE_BOOTING);
        }
    }
    lkl_st32(&lkl_keep.reset_active, 0);
    return e;
}

extern lkl_u32 lkl_proc_kproc_pid(void) __attribute__((weak));       /* core/proc/proc_core.c */

static void life_fill(struct lkl_ctl_lifecycle_args *a, lkl_u32 st)
{
    struct lkl_core_counts c;
    lkl_u32 eff = st == LKL_STATE_SEALED ? lkl_ld32(&lkl_keep.prev_state) : st;
    lkl_u32 nin = lkl_ld32(&lkl_keep.inflight) - 1;     /* excl. the caller */
    int okstate = eff == LKL_STATE_NONE || (eff == LKL_STATE_BOOTING && !lkl_keep.booted) ||
                  eff == LKL_STATE_HALTED || eff == LKL_STATE_DEAD;

    a->state = st;
    lkl_core_counts(&c);
    a->nproc_vec = c.nproc_vec;
    a->nkthread = c.nkthread;
    a->ncallout = c.ncallout;
    a->nupcall = c.nupcall;
    a->nin_blob = nin;
    a->kproc_pid = lkl_proc_kproc_pid != 0 ? lkl_proc_kproc_pid() : 0;
    a->mem_wired_bytes = c.wired_bytes;
    a->unload_ok = okstate && nin == 0 && !c.nproc_vec && !c.nkthread && !c.ncallout &&
                   !c.nupcall && !c.wired_bytes;
}

static int op_lifecycle(void *arg, unsigned cf)
{
    struct lkl_ctl_lifecycle_args a;
    lkl_u32 st;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    if ((a.flags & ~(LKL_LC_SEAL | LKL_LC_UNSEAL)) ||
        (a.flags & (LKL_LC_SEAL | LKL_LC_UNSEAL)) == (LKL_LC_SEAL | LKL_LC_UNSEAL))
        return LKL_EINVAL;

    st = lkl_ld32(&lkl_keep.state);
    life_fill(&a, st);
    e = 0;
    if (a.flags & LKL_LC_SEAL) {
        if (!a.unload_ok) {
            e = LKL_EBUSY;
        } else if (st != LKL_STATE_SEALED) {
            lkl_st32(&lkl_keep.prev_state, st);
            if (!lkl_state_cas(st, LKL_STATE_SEALED)) {
                e = LKL_EBUSY;
            } else {
                /* Re-check after the seal is visible: an entry that passed the
                 * gate before it is counted now, one after it sees SEALED. */
                life_fill(&a, LKL_STATE_SEALED);
                if (!a.unload_ok) {
                    lkl_state_cas(LKL_STATE_SEALED, st);
                    life_fill(&a, st);
                    e = LKL_EBUSY;
                }
            }
        }
    } else if (a.flags & LKL_LC_UNSEAL) {
        if (st != LKL_STATE_SEALED || !lkl_state_cas(LKL_STATE_SEALED, lkl_ld32(&lkl_keep.prev_state)))
            e = LKL_EINVAL;
        else
            life_fill(&a, lkl_ld32(&lkl_keep.state));
    }
    {
        int e2 = c_out(cf, &a, arg, sizeof(a));
        if (e2 && !e)
            e = e2;
    }
    return e;
}

#if LKL_CORE_TEST
static int op_test(unsigned op, void *arg, unsigned cf)
{
    struct lkl_ctl_test_args a;
    int e = get_args(cf, arg, &a, sizeof(a));

    if (e)
        return e;
    switch (op) {
    case LKL_CTL_TEST_SET_STATE:
        lkl_st32(&lkl_keep.state, (lkl_u32)a.value);
        return 0;
    case LKL_CTL_TEST_LIFE:
        if (a.which >= LKL_LIFE_COUNT)
            return LKL_EINVAL;
        __atomic_add_fetch(&lkl_keep.life[a.which], (lkl_u32)a.value, __ATOMIC_SEQ_CST);
        return 0;
    case LKL_CTL_TEST_BOOTED:
        lkl_keep.booted = (lkl_u32)a.value;
        return 0;
    case LKL_CTL_TEST_DEAD:
        lkl_core_set_dead((lkl_u32)a.value);
        return 0;
    case LKL_CTL_TEST_RAM_PA: {
        lkl_u64 off = (lkl_u64)a.value - lkl_host_ram_base();

        if (lkl_ram_frame == (void *)0 || off / 4096 >= lkl_ram_nframes)
            return 34;                  /* ERANGE */
        a.value = (lkl_s64)(lkl_ram_frame[off / 4096].pa + (off & 4095));
        return c_out(cf, &a, arg, sizeof(a));
    }
    }
    return LKL_EINVAL;
}
#endif

/* Host view ops (LKL_CTL_HOST_*): copy functions of a user-flavoured call (INIT is done when they run). */
static int host_cin(void *kdst, const void *usrc, unsigned long n) { return lki->copyin(usrc, kdst, n); }
static int host_cout(void *udst, const void *ksrc, unsigned long n) { return lki->copyout(ksrc, udst, n); }

/* ------------------------------------------------------------------ */
static int route(void *td, unsigned op, void *arg, unsigned cf)
{
    int init_done = lkl_ld32(&lkl_keep.init_state) == 2;

    lkl_core_sync_dead();

    if (op >= LKL_CTL_TEST_BASE)
#if LKL_CORE_TEST
        return op >= 0x1010 ? lkl_k1_test_op(td, op, arg, cf) : op_test(op, arg, cf);
#else
        return LKL_EINVAL;
#endif
    if (op >= LKL_CTL_HOST_FS_BASE && op < LKL_CTL_HOST_LIMIT) {     /* HostFs: the host file tree and host programs (core/host/host_fs.c) */
        if (lkl_ld32(&lkl_keep.state) == LKL_STATE_SEALED || !init_done)
            return LKL_ENXIO;
        return lkl_hostfs_ctl(op, arg, cf, host_cin, host_cout);
    }
    if (op >= LKL_CTL_HOST_BASE && op < LKL_CTL_HOST_LIMIT) {
        if (lkl_ld32(&lkl_keep.state) == LKL_STATE_SEALED || !init_done)
            return LKL_ENXIO;
        return lkl_host_ctl(op, arg, cf, host_cin, host_cout);
    }
    if (op == LKL_CTL_NONE || op >= LKL_CTL_OP_MAX)
        return LKL_EINVAL;
    if (op == LKL_CTL_LIFECYCLE)
        return op_lifecycle(arg, cf);
    if (lkl_ld32(&lkl_keep.state) == LKL_STATE_SEALED)
        return LKL_ENXIO;
    if (op == LKL_CTL_INIT)
        return op_init(td, arg, cf);
    if (op == LKL_CTL_STATE)
        return op_state(arg, cf);
    if (!init_done)
        return LKL_ENXIO;
    /* Ops that act on a booted core (the process layer, the frame reader) need the host layer, which BOOT brings up.  Between
     * INIT and a BOOT that never ran (or one that failed before the host came up) there is nothing for them to act on: ENXIO here, so none of them can
     * reach host/proc code whose statics BOOT initialises.  CONSOLE is not listed: its rings outlive HALT (host_up is 0 again then) and it has its own
     * use gate; what made `console read-out` after a failed BOOT panic FreeBSD (slot4) was its gate_leave() waking a host wait bucket that did not exist
     * (NULL host_kabi + 0x1b0): host_wake_* now return when the wait layer is down.  ATTACH (an endpoint's vector install, valid before BOOT), STATE, LOG_READ,
     * SNAPSHOT, HALT, RESET, LIFECYCLE, BOOT and INIT check their own state. */
    if (!lkl_ld32(&lkl_keep.host_up) &&
        (op == LKL_CTL_SPAWN || op == LKL_CTL_WAIT || op == LKL_CTL_FRAME_READ || op == LKL_CTL_BRIDGE))
        return LKL_ENXIO;
    switch (op) {
    case LKL_CTL_ATTACH: return op_attach(td, arg, cf);
    case LKL_CTL_DETACH: return op_detach(td, arg, cf);
    case LKL_CTL_BOOT: {
        int e = lkl_core_boot(td, arg, cf);
#if LKL_TARGET_G0_PROBE
        if (e == 0) {
            ps5_u32 result = ps5_mm_g0probe(td, lkl_core_kabi.proc_p_vmspace, lkl_core_kabi.vmspace_vm_pmap, 1);

            lkl_printf("ps5: G0 BOOT result %08x\n", result);
        }
#endif
        return e;
    }
    case LKL_CTL_PREPARE:  return lkl_core_prepare(td, arg, cf);
    case LKL_CTL_RAM:      return op_ram(td, arg, cf);
    case LKL_CTL_RAMMAP:   return op_rammap(td, arg, cf);
    case LKL_CTL_DMEMPOOL: return op_dmempool(td, arg, cf);
    case LKL_CTL_BALLOON:  return op_balloon(td, arg, cf);
    case LKL_CTL_CPUSET:   return op_cpuset(td, arg, cf);
    case LKL_CTL_LOG_READ: return lkl_core_log_read(arg, cf);
    case LKL_CTL_SPAWN:    return lkl_core_spawn(td, arg, cf);
    case LKL_CTL_WAIT:     return lkl_core_wait(td, arg, cf);
    case LKL_CTL_SNAPSHOT: return lkl_core_snapshot(td, arg, cf);
    case LKL_CTL_CONSOLE:  return lkl_core_console(td, arg, cf);
    case LKL_CTL_FRAME_READ: return lkl_core_frame_read(td, arg, cf);
    case LKL_CTL_BRIDGE:   return lkl_core_bridge(td, arg, cf);
    case LKL_CTL_HALT:   return op_halt(td, arg, cf);
    case LKL_CTL_RESET:  return op_reset(arg, cf);
    default:             return LKL_ENOSYS;
    }
}

/* Function timers (docs/PS5_FN_TIMERS.md): one control op from dispatch to return.  WAIT and CONSOLE are blocking waits of the controller (idle by design: a process wait, a console read), not timed. */
static void
ctl_ft_end(unsigned op, lkl_u64 t0)
{
    switch (op) {
    case LKL_CTL_BOOT:       LKL_FT_END("ctl.boot", t0); break;
    case LKL_CTL_SPAWN:      LKL_FT_END("ctl.spawn", t0); break;
    case LKL_CTL_SNAPSHOT:
    case LKL_CTL_LOG_READ:
    case LKL_CTL_FRAME_READ: LKL_FT_END("ctl.read", t0); break;
    case LKL_CTL_BRIDGE:     LKL_FT_END("ctl.bridge", t0); break;
    case LKL_CTL_ATTACH:
    case LKL_CTL_DETACH:     LKL_FT_END("ctl.attach", t0); break;
    case LKL_CTL_HALT:
    case LKL_CTL_RESET:      LKL_FT_END("ctl.halt", t0); break;
    case LKL_CTL_WAIT:
    case LKL_CTL_CONSOLE:    break;
    default:                 LKL_FT_END("ctl.other", t0); break;
    }
}

static int dispatch(void *td, unsigned op, void *arg, unsigned cf)
{
    int e;
    const int boot_gate = LKL_TARGET_BOOT_NEEDS_PREPARE && (op == LKL_CTL_BOOT || op == LKL_CTL_PREPARE);

    if (cf > LKL_CALL_KERNEL)
        return LKL_EINVAL;
    __atomic_add_fetch(&lkl_keep.inflight, 1, __ATOMIC_SEQ_CST);
    if (lkl_ld32(&lkl_keep.reset_active))
        e = LKL_EBUSY;
    else if (boot_gate && !lkl_cas32(&lkl_keep.boot_fini_gate, 0, 1))
        e = LKL_EBUSY;
    else {
        /* A control thread (the ioctl/syscall of lklctl) must not sleep unboundedly or unkillably on the CPU lease: bounded EBUSY / EINTR. */
        int mark = cf == LKL_CALL_USER && op != LKL_CTL_WAIT && op != LKL_CTL_BOOT && op != LKL_CTL_INIT;

        if (mark)
            lkl_core_ctl_mark(1);
        lkl_u64 ft0 = lkl_ft_tsc();

        e = route(td, op, arg, cf);
#if LKL_TARGET_AMPR_DIAG
        if (cf == LKL_CALL_USER && e == 0 &&
            (op == LKL_CTL_BOOT ||
             (op != LKL_CTL_HALT && op != LKL_CTL_RESET &&
              lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING)))
            ps5_ampr_diag_tick(td, op == LKL_CTL_BOOT);
        if (cf == LKL_CALL_USER && e == 0 && op == LKL_CTL_BOOT)
            ps5_hwdecomp_boot();                /* opt-in (ps5_hwdecomp=1): starts the experiment thread, returns at once */
#endif
        ctl_ft_end(op, ft0);
        if (mark)
            lkl_core_ctl_mark(0);
        if (boot_gate)
            lkl_st32(&lkl_keep.boot_fini_gate, 0);
    }
    __atomic_sub_fetch(&lkl_keep.inflight, 1, __ATOMIC_SEQ_CST);
    return e;
}

/* Called from entry.S after the image is relocated. */
int lkl_ctl_entry_c(void *td, struct lkl_sys_ctl_args *uap) LKL_HIDDEN;
int lkl_ctl_entry_c(void *td, struct lkl_sys_ctl_args *uap)
{
    return dispatch(td, uap->op, uap->arg, LKL_CALL_USER);
}

int lkl_blob_ctl_c(void *td, unsigned op, void *arg, unsigned cf) LKL_HIDDEN;
int lkl_blob_ctl_c(void *td, unsigned op, void *arg, unsigned cf)
{
    return dispatch(td, op, arg, cf);
}
