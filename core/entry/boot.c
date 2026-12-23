/*
 * boot.c - K1: BOOT, HALT of a running LKL, teardown, LOG_READ, counters and
 * the DEAD-containment wrapper (lkl_core_guarded).
 *
 * Sequence (plan K1):
 *   BOOT : claim -> copy+validate args -> lkl_host_init -> lkl_dev_init ->
 *          disks (fd from the BOOT caller) -> lkl_init -> lkl_start_kernel on a
 *          private big stack inside an entry frame -> RUNNING.
 *   HALT : RUNNING -> HALTING -> lkl_sys_halt on the big stack -> teardown ->
 *          HALTED.
 *   DEAD : set by lkl_bug/panic/fault (host layer); every other thread unwinds;
 *          teardown (called by HALT or RESET) drains it.
 *   teardown: wait for the LKL kthreads to finish, lkl_dev_fini (joins I/O
 *          workers, closes descriptors), lkl_host_mem_release, lkl_host_fini.
 *
 * Nothing here prints; diagnostics are the log ring (LOG_READ).
 */
#include "lkl_keep.h"
#include "lkl_host_backend.h"
#include "host_fs.h"
#include "lkl_host.h"
#include "lkl_dev.h"
#include "lkl_rawhid.h"
#if LKL_TARGET_RAM_DONATION
#include "lkl_balloon.h"
#include "ps5_ram.h"
#endif
#if LKL_CORE_TEST
#include "lkl_balloon.h"
#endif
#include "lkl_fault.h"
#include "lkl_mm.h"
#include "lkl_net.h"
#include "dev_usbip.h"
#include "lkl_proc.h"
#include "lkl_console.h"
#include "lkl_frame.h"
#include "lkl_bridge.h"
#include "window.h"
#include "lkl_rootfs.h"
#include "lkl_lease.h"
#include "lkl_snap_kernel.h"
#include "lkl_vec.h"
#include "vec_fast.h"
#include "vec_trace.h"
#include "host_internal.h"
#include "lkl_exit_trace.h"

extern void ps5_exit_trace_step(unsigned step, int detail) __attribute__((weak));
#define EXIT_TRACE(step, detail) do { if (ps5_exit_trace_step != NULL) ps5_exit_trace_step((step), (detail)); } while (0)

/* Lease-owner check (kernel irq.c): armed after BOOT in test blobs only, see struct lkl_snap_core irq_lease_*. */
extern void lkl_irq_lease_check_enable(_Bool on);
extern void lkl_sched_stale_check_enable(_Bool on);       /* kernel sched/core.c: TASK_NEW stale-entity counter, same knob */
extern int lkl_cpu_quiesce_confirm(void);                 /* kernel cpu_irq.inc: strict "Linux stopped" check, needs an entry frame (see core/host host_dead.c) */

extern long lkl_sys_halt(void);
#if LKL_CORE_TEST
extern long lkl_test_k1_shutdown_mounts(void);
#endif
extern int lkl_set_initrd(const void *data, unsigned long size);
extern int lkl_module_meta_install(void *unused);
#if LKL_TARGET_RAM_DONATION
static int balloon_owner_check(void *ctx, lkl_u64 frame, int inflate)
{
    (void)ctx;
    return ps5_ram_balloon_check(frame, inflate);
}
static int balloon_owner_page(void *ctx, lkl_u64 frame, int inflate)
{
    (void)ctx;
    return ps5_ram_balloon_page(frame, inflate);
}
static int balloon_owner_get(void *ctx, lkl_u64 requested, lkl_u64 *off,
                             lkl_u64 *epoch, lkl_u64 *sdk, lkl_u64 *pa)
{
    (void)ctx;
    return ps5_ram_balloon_get(requested, off, epoch, sdk, pa);
}
static int balloon_owner_put(void *ctx, lkl_u64 off, lkl_u64 epoch)
{
    (void)ctx;
    return ps5_ram_balloon_put(off, epoch);
}
static int balloon_owner_bound(void *ctx, void *td)
{
    (void)ctx;
    return ps5_ram_balloon_bound(td);
}
static lkl_u64 balloon_owner_floor(void *ctx)
{
    (void)ctx;
    return ps5_ram_balloon_floor();
}
static int balloon_owner_get_run(void *ctx, lkl_u64 groups, lkl_u64 *off, lkl_u64 *epoch, lkl_u64 *sdk, lkl_u64 *pa)
{
    (void)ctx;
    return ps5_ram_balloon_get_run(groups, off, epoch, sdk, pa);
}
static int balloon_owner_put_run(void *ctx, lkl_u64 off, lkl_u64 groups, lkl_u64 epoch)
{
    (void)ctx;
    return ps5_ram_balloon_put_run(off, groups, epoch);
}
static void balloon_owner_runs(void *ctx, lkl_u64 *longest, lkl_u64 *ready)
{
    (void)ctx;
    ps5_ram_balloon_runs(longest, ready);
}
static const struct lkl_balloon_owner ps5_balloon_owner = {
    .check = balloon_owner_check, .page = balloon_owner_page,
    .get = balloon_owner_get, .put = balloon_owner_put,
    .bound = balloon_owner_bound, .floor = balloon_owner_floor,
    .get_run = balloon_owner_get_run, .put_run = balloon_owner_put_run, .runs = balloon_owner_runs,
};
#endif

#define INIT_MAX_ARGS   32
#define INIT_ARG_BYTES  4096
#define INIT_ENV_BYTES  8192
#define INIT_PATH_MAX   256
#define CALL_STACK_BYTES   (256ul * 1024)   /* private stack of every guarded call (K1 measures the real need) */
#define CMDLINE_MAX        1024
#define USER_CMDLINE_MAX   768
#define LOG_CHUNK          512
#define SBT_10MS           42949673ll       /* sbintime_t: 10 ms (2^32 per second) */

static struct lkl_ctl_boot_args bargs;       /* .bss; serialised by keep.booted claim */
static void *initrd_copy;                    /* host-owned ISO initramfs, only until Linux has unpacked it */
static int rootfs_active;                    /* BOOT mounted the root + extras: HALT releases them */
static struct lkl_rootfs_cfg rootfs_cfg;     /* BOOT_F_MOUNT_ROOT: kernel copies of the root/mount strings */
static char cmdline[CMDLINE_MAX];
static lkl_u32 boot_vcpus;                 /* the CPUs the guest reports (see the cmdline build in boot_body) */
static char ucmd[USER_CMDLINE_MAX];
/* pf= is a core BOOT option, not a Linux kernel option. Absence enables all
 * compiled-in PF sources; the empty list deliberately enables none. */
#define PF_CORE_REC   1u
#define PF_CORE_PROF  2u
#define PF_CORE_COORD 4u
#define PF_CORE_HOSTWAIT 8u
#define PF_CORE_GASP  16u   /* the heartbeat / vitals / crash-detector thread, with or without windows */
static unsigned pf_core_mask = PF_CORE_REC | PF_CORE_PROF | PF_CORE_COORD | PF_CORE_HOSTWAIT | PF_CORE_GASP;

static int pf_parse_cmdline(const char *line, unsigned *mask)
{
    const char *p = line;
    *mask = PF_CORE_REC | PF_CORE_PROF | PF_CORE_COORD | PF_CORE_HOSTWAIT | PF_CORE_GASP;
    while (*p) {
        const char *end, *name;
        unsigned bit = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        end = p;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        if (end - p < 3 || p[0] != 'p' || p[1] != 'f' || p[2] != '=') {
            p = end;
            continue;
        }
        *mask = 0;
        name = p + 3;
        while (name < end) {
            const char *next = name;
            while (next < end && *next != ',')
                next++;
            if (next - name == 8 && !__builtin_memcmp(name, "core_rec", 8))
                bit = PF_CORE_REC;
            else if (next - name == 9 && !__builtin_memcmp(name, "core_prof", 9))
                bit = PF_CORE_PROF;
            else if (next - name == 10 && !__builtin_memcmp(name, "core_coord", 10))
                bit = PF_CORE_COORD;
            else if (next - name == 13 && !__builtin_memcmp(name, "core_hostwait", 13))
                bit = PF_CORE_HOSTWAIT;
            else if (next - name == 4 && !__builtin_memcmp(name, "gasp", 4))
                bit = PF_CORE_GASP;
            else
                return LKL_EINVAL;
            *mask |= bit;
            name = next == end ? end : next + 1;
            if (name == end && next != end)
                return LKL_EINVAL;
        }
        p = end;
    }
    return 0;
}

/* A core option of the guest command line, `key=<decimal | 0xhex>` (like pf= it is the core's, the Linux kernel ignores it).  The value of the last occurrence; `dflt` when the key is absent, empty or
 * malformed, and before BOOT has copied the command line in.  Used by the PS5 target's runtime kill switches (ps5_unlend=, ps5_bind=, ps5_release=; recipe key cmdline.extra). */
unsigned long lkl_core_user_option(const char *key, unsigned long dflt)
{
    const char *p = ucmd;
    unsigned long klen = 0, result = dflt;

    while (key[klen])
        klen++;
    while (*p) {
        const char *end;

        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        end = p;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        unsigned long ki = 0;

        while (ki < klen && (unsigned long)(end - p) > klen + 1 && p[ki] == key[ki])
            ki++;
        if ((unsigned long)(end - p) > klen + 1 && ki == klen && p[klen] == '=') {
            const char *q = p + klen + 1;
            unsigned long v = 0, radix = 10;
            int ok = 1;

            if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
                radix = 16;
                q += 2;
            }
            if (q == end)
                ok = 0;
            for (; ok && q < end; q++) {
                unsigned long d;

                if (*q >= '0' && *q <= '9')
                    d = (unsigned long)(*q - '0');
                else if (radix == 16 && *q >= 'a' && *q <= 'f')
                    d = (unsigned long)(*q - 'a') + 10;
                else if (radix == 16 && *q >= 'A' && *q <= 'F')
                    d = (unsigned long)(*q - 'A') + 10;
                else {
                    ok = 0;
                    break;
                }
                v = v * radix + d;
            }
            if (ok)
                result = v;
        }
        p = end;
    }
    return result;
}

#if LKL_TARGET_PF
int lkl_pf_core_enabled(unsigned bit)
{
    return (pf_core_mask & bit) != 0;
}
#endif

/* A timed-out HALT body may remain in native code. Keep its host and Linux
 * objects pinned until its thread has actually left the guarded body. */
static lkl_u32 halt_worker_done = 1;
static volatile int halt_worker_rc;
static void *halt_worker_arg;
/* Device workers may be blocked in native joins. The device finalizer runs
 * separately so HALT never frees their queues after timing out. */
static volatile lkl_u32 dev_worker_started;
static lkl_u32 dev_worker_done = 1;


/* ------------------------------------------------------------------ */
static int c_in_buf(unsigned cf, void *dst, const void *src, lki_ulong n)
{
    if (!src)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) {
        lkl_copy(dst, src, n);
        return 0;
    }
    return lki->copyin(src, dst, n);
}

static int c_out_buf(unsigned cf, const void *src, void *dst, lki_ulong n)
{
    if (!dst)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) {
        lkl_copy(dst, src, n);
        return 0;
    }
    return lki->copyout(src, dst, n);
}

/* NUL-terminated string from the caller, at most max-1 bytes; user strings are
 * read up to page boundaries so a short string at the end of a mapping works. */
static int c_in_str(unsigned cf, char *dst, const char *src, lkl_u32 max)
{
    lkl_u32 n = 0;

    if (!src) {
        dst[0] = 0;
        return 0;
    }
    if (cf == LKL_CALL_KERNEL) {
        while (n + 1 < max && src[n])
            n++;
        if (src[n]) return LKL_EINVAL;
        lkl_copy(dst, src, n);
        dst[n] = 0;
        return 0;
    }
    while (n + 1 < max) {
        lkl_u64 a = (lkl_u64)(unsigned long)src + n;
        lkl_u32 chunk = 4096u - (lkl_u32)(a & 4095u), i;
        int e;

        if (chunk > max - 1 - n)
            chunk = max - 1 - n;
        e = lki->copyin(src + n, dst + n, chunk);
        if (e)
            return e;
        for (i = 0; i < chunk; i++)
            if (dst[n + i] == 0)
                return 0;
        n += chunk;
    }
    return LKL_EINVAL;      /* too long */
}

static lkl_u32 put_u64(char *p, lkl_u64 v)
{
    char tmp[24];
    lkl_u32 n = 0, i;

    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (i = 0; i < n; i++)
        p[i] = tmp[n - 1 - i];
    return n;
}

static int linux_errno_to_bsd(long neg)
{
    long e = -neg;

    if (e <= 0 || e == 11 || e > 34)
        return LKL_EIO;
    return (int)e;
}

/* ------------------------------------------------------------------ *
 * Guarded call: private stack + entry frame (+ fault pad via entry_run).
 * ------------------------------------------------------------------ */
struct guard {
    int (*fn)(void *);
    void *arg;
    void *top;
    volatile int rc;
};

static void guard_body(void *p)
{
    struct guard *g = p;

    g->rc = lkl_call_on_stack(g->top, g->fn, g->arg);
}

void lkl_core_sync_dead(void)
{
    if (lkl_ld32(&lkl_keep.host_up) && lkl_host_is_dead())
        lkl_core_set_dead(lkl_host_dead_reason());
}

#if LKL_CORE_TEST
static unsigned long guard_hw;                  /* deepest private-stack use seen (bytes) */
unsigned long lkl_core_guard_stack_high_water(unsigned long *stack_bytes)
{
    *stack_bytes = CALL_STACK_BYTES;
    return guard_hw;
}
#endif

int lkl_core_guarded(void *td, int (*fn)(void *), void *arg)
{
    struct lkl_host_entry e;
    struct guard g;
    lkl_u8 *stk;
    int r;

    (void)td;
    stk = lki->malloc(CALL_STACK_BYTES, lki->m_lkl, LKL_M_WAITOK);
    if (!stk)
        return LKL_ENOMEM;
    g.fn = fn; g.arg = arg; g.top = stk + CALL_STACK_BYTES; g.rc = 0;
    lkl_host_stack_set((unsigned long)stk, CALL_STACK_BYTES);
#if LKL_CORE_TEST
    lkl_host_stack_paint(stk, CALL_STACK_BYTES);
#endif
    r = lkl_host_entry_run(&e, guard_body, &g);
    lkl_host_stack_set(0, 0);
#if LKL_CORE_TEST
    {
        unsigned long used = CALL_STACK_BYTES - lkl_host_stack_untouched(stk, CALL_STACK_BYTES);

        if (used > guard_hw)
            guard_hw = used;
    }
#endif
    lki->free(stk, lki->m_lkl);
    if (r == LKL_HOST_ENTRY_NORMAL)
        return g.rc;
    lkl_core_set_dead(lkl_host_dead_reason() ? lkl_host_dead_reason() : LKL_HOST_DEAD_INTERNAL);
    return LKL_EOWNERDEAD;
}

/* ------------------------------------------------------------------ *
 * Counters
 * ------------------------------------------------------------------ */
void lkl_core_counts(struct lkl_core_counts *c)
{
    struct lkl_host_stats hs;
    struct lkl_dev_stats ds;

    c->nproc_vec = lkl_ld32(&lkl_keep.life[LKL_LIFE_PROC_VEC]);
    c->nkthread = lkl_ld32(&lkl_keep.life[LKL_LIFE_KTHREAD]);
    c->ncallout = lkl_ld32(&lkl_keep.life[LKL_LIFE_CALLOUT]);
    c->nupcall = lkl_ld32(&lkl_keep.life[LKL_LIFE_UPCALL]);
    c->wired_bytes = lkl_keep.wired_bytes;
    if (lkl_ld32(&lkl_keep.host_up)) {
        lkl_host_stats(&hs);
        c->nkthread += hs.nkthread + hs.nparked;
        c->ncallout += hs.ncallout;
        c->wired_bytes += hs.ram_wired_bytes;
    } else {
        c->nkthread += lkl_host_pinned_threads();       /* a failed host init left an unstarted thread pinning the layer: RESET/unload wait until it has run and drained */
    }
    if (lkl_ld32(&lkl_keep.host_up)) {
        struct lkl_mm_stats ms;

        lkl_mm_stats(&ms);
        c->nproc_vec += (lkl_u32)(ms.attached + ms.vmproj_live);   /* endpoint vmspaces still projected */
    }
    if (lkl_ld32(&lkl_keep.net_up)) {
        struct lkl_net_stats ns;

        lkl_net_stats(&ns);
        c->nupcall += ns.upcalls_armed + ns.sockets_live;
    }
    if (lkl_ld32(&lkl_keep.dev_up)) {
        lkl_dev_stats(&ds);
        c->nupcall += ds.nirq_src;
    }
    if (lkl_ld32(&lkl_keep.host_up)) {
        struct lkl_bridge_stats bs;

        lkl_bridge_stats_get(&bs);      /* zeros while no bridge endpoint was ever added */
        c->nupcall += bs.upcalls_armed + bs.conns_live + bs.window_slots + bs.window_objs;      /* an unreleased window slot or memfd object is a FreeBSD shared-memory object */
    }
    if (lkl_ld32(&lkl_keep.dev_up)) {
        struct lkl_gpu_stats gs;

        lkl_dev_gpu_stats(&gs);         /* zeros without a GPU device */
        c->nupcall += gs.fences_pending + gs.ctx_live + gs.ctx_lost_live + gs.blobs_live + gs.blobs_mapped_live;   /* live contexts, blobs and fences are leaks once the guest is gone */
    }
    if (lkl_ld32(&lkl_keep.dev_up)) {
        struct lkl_snd_stats ss;

        lkl_dev_snd_stats(&ss);         /* zeros without a sound device */
        c->nupcall += ss.streams_live;  /* a live server stream is a native connection that must not outlive the guest */
    }
}

/* ------------------------------------------------------------------ *
 * Teardown
 * ------------------------------------------------------------------ */
/*
 * A kthread that ended through the thread_exit host op (the init task, the swapper at shutdown) lingers
 * "asleep until joined" in the host layer, and LKL never joins those: they keep nkthread above the anchor.
 * After halt/DEAD nobody can join them any more, so release every finished, unjoined kthread.
 */
static void reap_one(struct host_rec *r, void *unused)
{
    u32 f = H_LOAD(&r->flags);

    (void)unused;
    if ((f & HOST_REC_KTHREAD) && (f & HOST_REC_DONE) && !(f & (HOST_REC_JOINED | HOST_REC_DETACHED))) {
        H_OR(&r->flags, HOST_REC_JOINED);
        host_wake_all(&r->flags);
    }
}

/*
 * Every refusal of the teardown is a ring record in EVERY build (it used to be LKL_CORE_TEST only: the PS5 blob that failed R39/R43t refused HALT for ever and said nothing).
 * The controller retries HALT every ~100 ms, so a record is written when the refusing step or its numbers CHANGE, and a short repeat line every TD_REPEAT_EVERY identical
 * refusals (a stuck teardown stays visibly alive without flooding the ring).  Teardown is not a fork/mm/fault path: writing the ring here is allowed.
 * Steps (what): frame, proc, net, bridge, console, kthreads, parked, rammap-quiesce, host_fini.
 */
#define TD_REPEAT_EVERY 64u
static const char *td_last_what;                    /* serialised by the lease-less, single HALT/RESET control thread (keep.inflight / reset_active) */
static lkl_u32 td_last_a, td_last_b, td_same, td_total;

static lkl_u32 put_str(char *p, const char *s)
{
    lkl_u32 n = 0;

    while (s[n] != '\0') {
        p[n] = s[n];
        n++;
    }
    return n;
}

static lkl_u32 put_kv(char *p, const char *k, lkl_u64 v)
{
    lkl_u32 n = put_str(p, k);

    return n + put_u64(p + n, v);
}

/* The numbers behind a refusal that waits for nothing (the proc layer's balance and the host layer's counts): what the next reader needs to name the leaked object. */
static void teardown_detail(void)
{
    char m[200];
    struct lkl_host_stats hs;
    struct lkl_proc_stats ps;
    lkl_u32 n = 0;

    lkl_host_stats(&hs);
    lkl_proc_stats_get(&ps);
    n += put_str(m + n, "core: teardown detail");
    n += put_kv(m + n, " nkthread=", hs.nkthread);
    n += put_kv(m + n, " nparked=", hs.nparked);
    n += put_kv(m + n, " ntask_stack=", hs.ntask_stack);
    n += put_kv(m + n, " nobject=", hs.nobject);
    n += put_kv(m + n, " live=", ps.live);
    n += put_kv(m + n, " created=", ps.endpoints_created);
    n += put_kv(m + n, " started=", ps.endpoints_started);
    n += put_kv(m + n, " failed=", ps.endpoints_failed);
    n += put_kv(m + n, " exits=", ps.exits);
    n += put_kv(m + n, " thread_exits=", ps.thread_exits);
    n += put_kv(m + n, " reaped=", ps.reaped);
    m[n++] = '\n';
    lkl_host_log_write(m, (int)n);
}

static void teardown_busy(const char *what, lkl_u32 a, lkl_u32 b)
{
    char m[120];
    lkl_u32 n = 0;
    lkl_u32 total = __atomic_add_fetch(&td_total, 1, __ATOMIC_RELAXED);
    int changed = td_last_what != what || td_last_a != a || td_last_b != b;

    if (changed) {
        td_last_what = what;
        td_last_a = a;
        td_last_b = b;
        td_same = 0;
    } else if (++td_same % TD_REPEAT_EVERY != 0) {
        return;
    }
    n += put_str(m + n, "core: teardown refused ");
    n += put_str(m + n, what);
    n += put_kv(m + n, " a=", a);
    n += put_kv(m + n, " b=", b);
    n += put_kv(m + n, " refusals=", total);
    if (!changed)
        n += put_kv(m + n, " repeats=", td_same);
    m[n++] = '\n';
    lkl_host_log_write(m, (int)n);
    if (changed && what[0] != 'f' /* frame */ && what[0] != 'c' /* console */)
        teardown_detail();
}
#define TEARDOWN_BUSY(what, a, b) teardown_busy(what, a, b)

static struct lkl_net_stats net_saved;
static int net_saved_valid;

extern void lkl_cpu_prof_configure(unsigned int flags);
extern unsigned long long lkl_guest_clock_origin_ns(void);      /* kernel time.c: host clock at the guest's CLOCK_MONOTONIC 0 */
extern int lkl_target_prof_start(void);       /* LKL_TARGET_PROF_SAMPLER: core/target/ps5/ps5_prof.c (strong: a build with the group on and the file missing must fail to link) */
extern int lkl_target_prof_stop(void);
#if LKL_TARGET_PF
extern int lkl_target_hostwait_start(void);   /* core/target/ps5/ps5_hostwait.c: the blk host-call wait sampler (pf=core_hostwait) */
extern int lkl_target_hostwait_stop(void);
extern int lkl_pf_start(void);
extern int lkl_pf_quiesce(void);
extern int lkl_pf_stop(void);
#endif
extern void ps5_panicdump_quiesce(void) __attribute__((weak));   /* core/target/ps5_diag/ps5_panicdump.c (PS5 builds only) */
extern void ps5_bthid_start(void) __attribute__((weak));         /* core/target/ps5/ps5_bthid.c (PS5 builds only): feeds the raw HID device */
extern int ps5_bthid_stop(void) __attribute__((weak));
extern int ps5_bthid_ds4_rumble(lkl_u32 player, lkl_u64 addr, unsigned char strong, unsigned char weak) __attribute__((weak));
extern void ps5_ds4_start(void) __attribute__((weak));           /* core/target/ps5/ps5_ds4.c (PS5 builds only): DualShock 4 for this app */
extern int ps5_ds4_stop(void) __attribute__((weak));

static void dev_fini_worker(void *unused)
{
    (void)unused;
    EXIT_TRACE(PS5_EX_DEV_BEGIN, 0);
    if (ps5_bthid_stop != NULL && ps5_bthid_stop() != 0)        /* before the device it feeds goes away */
        lkl_printf("bthid: the poller did not stop in time\n");
    if (ps5_ds4_stop != NULL && ps5_ds4_stop() != 0)
        lkl_printf("ds4: the watcher did not stop in time: pad classes not restored\n");
    lkl_dev_fini();
    EXIT_TRACE(PS5_EX_DEV_END, 0);
    lkl_core_host_ops.thread_detach();
    lkl_st32(&lkl_keep.dev_up, 0);
    __atomic_store_n(&dev_worker_done, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&dev_worker_done);
}

static lkl_u32 teardown_left(lkl_u64 start_ns, lkl_u32 timeout_ms)
{
    lkl_u64 now, elapsed;

    if (!start_ns)
        return timeout_ms;
    now = lkl_core_host_ops.time();
    elapsed = now > start_ns ? (now - start_ns) / 1000000ull : 0;
    return elapsed >= timeout_ms ? 0 : timeout_ms - (lkl_u32)elapsed;
}

/* A stage HALT, controller process_exit DEAD drain, and RESET can all reach
 * teardown. Its finalizers are retryable, not concurrently reentrant. */
static volatile lkl_u32 teardown_active;

static int teardown_once(lkl_u32 timeout_ms)
{
    lkl_u64 start_ns = lkl_ld32(&lkl_keep.host_up) ?
        lkl_core_host_ops.time() : 0;
    struct lkl_host_stats hs;
    int e;

    if (!timeout_ms)
        timeout_ms = 10000;
    if (!__atomic_load_n(&halt_worker_done, __ATOMIC_ACQUIRE)) {
        TEARDOWN_BUSY("halt-body", 0, 0);
        return LKL_EBUSY;
    }
    if (!lkl_vec_fast_drained()) {
        TEARDOWN_BUSY("fast-inflight", 0, 0);
        return LKL_EBUSY;
    }
    lkl_st32(&lkl_keep.guest_init_ready, 0);
    rootfs_active = 0;
    if (lkl_core_lease_stop() != 0) {   /* a wedged sampler still owns host objects */
        TEARDOWN_BUSY("lease-sampler", 0, 0);
        return LKL_EBUSY;
    }
    if (lkl_core_wake_watch_stop() != 0) {  /* same: a wedged watchdog thread still owns host objects */
        TEARDOWN_BUSY("wake-watch", 0, 0);
        return LKL_EBUSY;
    }
    if ((LKL_TARGET_PROF_SAMPLER || LKL_TARGET_PF) && lkl_target_prof_stop() != 0) {
        TEARDOWN_BUSY("profile-sampler", 0, 0);
        return LKL_EBUSY;
    }
#if LKL_TARGET_PF
    if (lkl_target_hostwait_stop() != 0) {
        TEARDOWN_BUSY("hostwait-sampler", 0, 0);
        return LKL_EBUSY;
    }
#endif
#if LKL_TARGET_PF
    if (lkl_pf_stop() != 0) {
        TEARDOWN_BUSY("pf-printer", 0, 0);
        return LKL_EBUSY;
    }
#endif
    lkl_vec_perf_enable(0);             /* stop stamping; the counters stay readable until the next BOOT */
    {   /* the trace ring is host memory: gone with the teardown (read it with `lklctl trace` before HALT) */
        void *tb = lkl_vec_trace_stop();

        if (tb != NULL)
            lkl_core_host_ops.mem_free(tb);
    }
    if (!lkl_ld32(&lkl_keep.host_up) && !lkl_ld32(&lkl_keep.dev_up) && !lkl_ld32(&lkl_keep.net_up))
        return 0;
    if (lkl_frame_fini() != 0) {        /* forgets the scanout: no Linux calls from here on; EBUSY = a FRAME_READ is still running */
        TEARDOWN_BUSY("frame", 0, 0);
        return LKL_EBUSY;
    }
    EXIT_TRACE(PS5_EX_PROC_BEGIN, 0);
    while (lkl_ld32(&lkl_keep.proc_up)) {
        /* endpoints must be gone (Linux killed them / DEAD exit1'd them) before LKL memory is freed */
        lkl_proc_wake_waiters();
        if (lkl_proc_fini() == 0) {
            lkl_st32(&lkl_keep.proc_up, 0);
            break;
        }
        if (!teardown_left(start_ns, timeout_ms)) {
            TEARDOWN_BUSY("proc", 0, 0);
            return LKL_EBUSY;
        }
        lki->pause_sbt("lklproc", SBT_10MS, 0, 0);
    }
    EXIT_TRACE(PS5_EX_PROC_END, 0);
#if LKL_TARGET_USBIP
    while (lkl_usbip_fini() != 0) {         /* joins the lkl-usb thread; the sockets the guest holds go with the net layer below */
        if (!teardown_left(start_ns, timeout_ms)) {
            TEARDOWN_BUSY("usbip", 0, 0);
            return LKL_EBUSY;
        }
        lki->pause_sbt("lklusb", SBT_10MS, 0, 0);
    }
#endif
    if (lkl_ld32(&lkl_keep.net_up)) {
        lkl_net_stats(&net_saved);          /* counters die with the fini: kept for the closing ring events */
        net_saved_valid = 1;
    }
    while (lkl_ld32(&lkl_keep.net_up)) {
        /* closes every host socket and stops the net kthread; EBUSY while a request is in flight */
        if (lkl_net_fini() == 0) {
            lkl_st32(&lkl_keep.net_up, 0);
            break;
        }
        if (!teardown_left(start_ns, timeout_ms)) {
            TEARDOWN_BUSY("net", 0, 0);
            return LKL_EBUSY;
        }
        lki->pause_sbt("lklnet", SBT_10MS, 0, 0);
    }
    EXIT_TRACE(PS5_EX_NET_END, 0);
    while (lkl_bridge_fini() != 0) {    /* closes every native bridge socket and stops the lkl-bridge kthread; withdraws the op table */
        if (!teardown_left(start_ns, timeout_ms)) {
            TEARDOWN_BUSY("bridge", 0, 0);
            return LKL_EBUSY;
        }
        lki->pause_sbt("lklbridge", SBT_10MS, 0, 0);
    }
#if LKL_TARGET_RAM_DONATION
    if (lkl_ld32(&lkl_keep.host_up)) {
        ps5_ram_balloon_quiesce_begin();
        if (ps5_ram_balloon_lent_count() != 0) {
            TEARDOWN_BUSY("gpu-balloon", ps5_ram_balloon_lent_count(), 0);
            return LKL_EBUSY; /* gpud retires/unmaps and PUTs before device shutdown */
        }
    }
#elif LKL_CORE_TEST
    if (lkl_ld32(&lkl_keep.host_up)) {
        const lkl_u32 lent = lkl_dev_balloon_test_quiesce();

        if (lent != 0) {
            TEARDOWN_BUSY("gpu-balloon", lent, 0);
            return LKL_EBUSY;     /* the test controller PUTs before device shutdown, as gpud does */
        }
    }
#endif
    /* A device finalizer can join a worker stuck in a native/Sony wait.
     * Leave both its thread and backing objects intact across a timeout. */
    if (lkl_ld32(&lkl_keep.dev_up)) {
        if (!__atomic_load_n(&dev_worker_started, __ATOMIC_ACQUIRE)) {
            lkl_u32 ms = teardown_left(start_ns, timeout_ms);
            if (!ms) {
                TEARDOWN_BUSY("dev-start", 0, 0);
                return LKL_EBUSY;
            }

            __atomic_store_n(&dev_worker_done, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&dev_worker_started, 1, __ATOMIC_RELEASE);
            if (!lkl_host_thread_create_bounded(dev_fini_worker, (void *)0, ms)) {
                __atomic_store_n(&dev_worker_started, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&dev_worker_done, 1, __ATOMIC_RELEASE);
                TEARDOWN_BUSY("dev-start", 0, 0);
                return LKL_EBUSY;
            }
        }
        if (!__atomic_load_n(&dev_worker_done, __ATOMIC_ACQUIRE) &&
            teardown_left(start_ns, timeout_ms))
            (void)lkl_host_wait_ms_teardown(&dev_worker_done, 0,
                                             teardown_left(start_ns, timeout_ms));
        if (!__atomic_load_n(&dev_worker_done, __ATOMIC_ACQUIRE)) {
            TEARDOWN_BUSY("dev-workers", 0, 0);
            return LKL_EBUSY;
        }
        /* The detached worker completed; a later BOOT must start a new finalizer. */
        __atomic_store_n(&dev_worker_started, 0, __ATOMIC_RELEASE);
    }
    if (lkl_console_fini() != 0) {      /* host memory: must go before the host layer is released; EBUSY = a ring user is still inside */
        TEARDOWN_BUSY("console", 0, 0);
        return LKL_EBUSY;
    }
    /* The panic dump's rescue kthread (core/target/ps5_diag/ps5_panicdump.c, PS5 only) is a host kthread of this layer: it must be gone before the kthread wait below.  A no-op when called from that
     * thread itself (its stage 2 runs this teardown) or while a panic is being handled; the thread is created again by the next ps5_panicdump_arm (PREPARE). */
    if (ps5_panicdump_quiesce)
        ps5_panicdump_quiesce();
    if (lkl_ld32(&lkl_keep.host_up)) {
        /* The spare kthreads wait for work, DEAD or this stop.  A HALT after a BOOT declared the host dead first (lkl_host_dead_nounwind), so they were gone; the FINI of a PREPAREd,
         * never-booted core reached this wait with all of them parked (13 of 14, `teardown refused kthreads a=14`) and refused after the whole bound (collector pf95b: FINI EBUSY after 3.07 s). */
        lkl_host_spare_stop();
        for (;;) {
            host_rec_for_each(reap_one, (void *)0);
            lkl_host_stats(&hs);
            if (hs.nkthread <= lkl_host_irq_pump_count()) /* the IRQ pumps remain until host_thread_fini */
                break;
            if (!teardown_left(start_ns, timeout_ms)) {
                TEARDOWN_BUSY("kthreads", hs.nkthread, hs.nparked);
                return LKL_EBUSY;
            }
            lki->pause_sbt("lklhalt", SBT_10MS, 0, 0);
        }
        if (hs.nparked) {
            TEARDOWN_BUSY("parked", hs.nkthread, hs.nparked);
            return LKL_EBUSY;
        }
    }
    if (initrd_copy != NULL) {
        (void)lkl_set_initrd((void *)0, 0);
        lkl_core_host_ops.mem_free(initrd_copy);
        initrd_copy = (void *)0;
    }
    if (LKL_TARGET_RAM_DONATION && lkl_ld32(&lkl_keep.host_up)) {
        lkl_u32 qwaited = 0;

        /* the app that serves in-place guest backing (gpud) must prove it holds no mapping before they are revoked (LKL_RAMMAP_QUIESCE_*): bounded wait, then HALT is EBUSY and can be retried */
        while (lkl_target_ram_quiesce() != 0) {
            if (qwaited + 10u > LKL_TARGET_RAM_QUIESCE_MS ||
                !teardown_left(start_ns, timeout_ms)) {
                TEARDOWN_BUSY("rammap-quiesce", lkl_host_ram_exports_live != NULL ? (lkl_u32)lkl_host_ram_exports_live() : 0, 0);      /* a = windows the app still holds */
                return LKL_EBUSY;
            }
            lki->pause_sbt("lklquiesce", SBT_10MS, 0, 0);
            qwaited += 10;
        }
    }
    if (lkl_ld32(&lkl_keep.host_up)) {
        /*
         * Decide whether host_fini can succeed BEFORE the guest's RAM is released: a refusal after the release (R39, R43t) left the console in a state that is neither running nor halted
         * (frame table gone, RAMMAP windows revoked, HALT -16 for ever).  The only non-waiting refusal left in lkl_host_fini is a task stack still handed out.  When the proc layer has
         * been stopped (lkl_proc_fini == 0 proved nlive == 0, no orphan, no queued spawn, reaper and spawner joined) no endpoint thread can run on one: a stack that is still counted is
         * a leaked accounting entry (its endpoint record never reached its final put).  Forget it, say so in the ring, and let the teardown complete; the pages stay allocated until the
         * next INIT/RESET (a bounded leak is the lesser evil: a refused HALT is a console restart).
         */
        lkl_host_stats(&hs);
        if (hs.ntask_stack != 0 && !lkl_ld32(&lkl_keep.proc_up)) {
            char m[100];
            lkl_u32 n = put_str(m, "core: teardown abandons leaked task stacks:");

            n += put_kv(m + n, " n=", hs.ntask_stack);
            m[n++] = '\n';
            lkl_host_log_write(m, (int)n);
            teardown_detail();
            (void)lkl_host_stack_abandon();
        }
        if (host_thread_fini() != 0) {
            TEARDOWN_BUSY("host-anchor", 0, 0);
            return LKL_EBUSY;
        }
        e = lkl_host_mem_release();
        if (e) {
            TEARDOWN_BUSY("ram-release", (lkl_u32)e, 0);
            return e;
        }
        e = lkl_host_fini();
        if (e) {
            TEARDOWN_BUSY("host_fini", (lkl_u32)e, 0);
            return e;
        }
        lkl_st32(&lkl_keep.host_up, 0);
        lkl_st32(&lkl_keep.prepared, 0);
        EXIT_TRACE(PS5_EX_HOST_END, 0);
    }
    td_last_what = (const char *)0;     /* the next session's first refusal is a change again */
    return 0;
}

int lkl_core_teardown(lkl_u32 timeout_ms)
{
    int e;

    if (!lkl_cas32(&teardown_active, 0, 1))
        return LKL_EBUSY;
    e = teardown_once(timeout_ms);
    lkl_st32(&teardown_active, 0);
    return e;
}

/* ------------------------------------------------------------------ *
 * BOOT
 * ------------------------------------------------------------------ */
static int start_body(void *unused)
{
    (void)unused;
    return lkl_start_kernel("%s", cmdline);
}

/* /dev/console follows the last console= argument. Keep older callers' console=lkl_console request
 * working, but always hand ttyLKL0 to Linux: its /dev name matches /proc/consoles and stock udev's
 * serial-tty rule tags it for systemd's dev-ttyLKL0.device dependency. */
static int console_option_end(char c)
{
    return c == 0 || c == ' ' || c == '\t' || c == ',';
}

static int cmdline_console(int *names_lkl)
{
    lkl_u32 i;
    int found = 0;

    *names_lkl = 0;
    for (i = 0; ucmd[i]; i++)
        if ((i == 0 || ucmd[i - 1] == ' ' || ucmd[i - 1] == '\t') && lkl_equal(ucmd + i, "console=", 8)) {
            found = 1;
            if ((lkl_equal(ucmd + i + 8, "ttyLKL0", 7) && console_option_end(ucmd[i + 15])) ||
                (lkl_equal(ucmd + i + 8, "lkl_console", 11) && console_option_end(ucmd[i + 19])))
                *names_lkl = 1;
        }
    return found;
}

/* An explicit different console disables host printk; warn without changing the caller's selection. */
static void warn_console_option(void)
{
    int lkl;
    static const char msg[] = "core: WARNING cmdline has console= without ttyLKL0: ttyLKL is disabled, printk will not reach the ring\n";

    if (cmdline_console(&lkl) && !lkl)
        lkl_host_log_write(msg, (int)sizeof(msg) - 1);
}

#if LKL_TARGET_FIXED_CPU_SET
/* The BOOT ABI owns these values (Linux accepts '-' in place of '_'). */
static int cmdline_has_cpu_override(void)
{
    const char *p;

    for (p = ucmd; *p; p++) {
        if (p[0] == 'l' && p[1] == 'k' && p[2] == 'l' &&
            (p[3] == '_' || p[3] == '-') && (p[4] == 'n' || p[4] == 'v') &&
            p[5] == 'c' && p[6] == 'p' && p[7] == 'u' && p[8] == 's' && p[9] == '=')
            return 1;
    }
    return 0;
}

/* PREPARE starts the IRQ anchor before the app selects the policy. Install
 * the selection before any other LKL thread is created, and let the anchor
 * narrow itself on its own native stack. */
static lkl_u32 anchor_cpu_ready;

static void anchor_apply_cpu_policy(void *arg)
{
    (void)arg;
    (void)lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, lkl_host_curthread(), "lkl-irq");
    lkl_st32(&anchor_cpu_ready, 1);
    lkl_host_wake(&anchor_cpu_ready);
}

static int boot_ps5_cpu_policy(int game)
{
    int src, rc;

    lkl_target_ps5_cpu_policy(game);
    if (!game || !lkl_ld32(&lkl_keep.prepared) || !lkl_host_cpu_hook)
        return 0;
    lkl_st32(&anchor_cpu_ready, 0);
    src = lkl_host_irq_src_alloc(anchor_apply_cpu_policy, NULL, NULL);
    if (src < 0)
        return -src;
    lkl_host_irq_raise(src);
    rc = lkl_host_wait_ms(&anchor_cpu_ready, 0, 5000);
    lkl_host_irq_src_free(src);
    return rc == 0 ? 0 : rc == 1 ? LKL_EOWNERDEAD : LKL_EBUSY;
}
#endif

static int boot_validate(void)
{
    const struct lkl_ctl_boot_args *a = &bargs;
    lkl_u32 i;

    if (a->ram_bytes == 0 || a->ram_bytes % 16384 != 0 || a->ram_bytes < (16ull << 20) ||
        a->ram_bytes > (1ull << 36))
        return LKL_EINVAL;
    if (a->ndisks > LKL_BOOT_MAX_DISKS)
        return LKL_EINVAL;
    if (a->flags & ~(LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS | LKL_BOOT_F_PERF | LKL_BOOT_F_ALLOC_AUDIT | LKL_BOOT_F_FASTCALL |
                    LKL_BOOT_F_TRACE | LKL_BOOT_F_FASTIDENT | LKL_BOOT_F_FASTFUTEX | LKL_BOOT_F_ONE_HOST_CPU | LKL_BOOT_F_INITRD | LKL_BOOT_F_PAD_INPUT |
                    LKL_BOOT_F_NO_FASTFUTEX |
                    (LKL_TARGET_FIXED_CPU_SET ? LKL_BOOT_F_PS5_CPUS_ALL : 0u)))
        return LKL_EINVAL;
    if (a->ncpus > LKL_BOOT_MAX_CPUS)
        return LKL_EINVAL;
#if LKL_TARGET_FIXED_CPU_SET
    if (a->flags & LKL_BOOT_F_ONE_HOST_CPU)
        return LKL_ENOTSUP;
    if (a->ncpus)
        return LKL_EINVAL;             /* the PS5 CPU set, not a count, selects K */
#endif
#ifndef LKL_SMP
    if (a->ncpus > 1)
        return LKL_ENOTSUP;
#else
    if (a->flags & LKL_BOOT_F_FASTIDENT)
        return LKL_ENOTSUP;         /* the identity gate depends on a global lease */
#endif
    if ((a->flags & LKL_BOOT_F_FASTFUTEX) && (a->flags & LKL_BOOT_F_NO_FASTFUTEX))
        return LKL_EINVAL;
    if ((a->flags & LKL_BOOT_F_FASTFUTEX) && !lkl_external_futex_fast_supported())
        return LKL_ENOTSUP;
    if ((a->flags & LKL_BOOT_F_EARLY_MOUNTS) && !(a->flags & LKL_BOOT_F_MOUNT_ROOT))
        return LKL_EINVAL;              /* the API mounts go into the new root */
    if (a->flags & LKL_BOOT_F_INITRD) {
        if ((a->flags & LKL_BOOT_F_MOUNT_ROOT) || !a->initrd_data || !a->initrd_size ||
            a->initrd_size > (512u << 20) || !a->init_path)
            return LKL_EINVAL;
    } else if (a->initrd_data || a->initrd_size) {
        return LKL_EINVAL;
    }
    for (i = 0; i < a->ndisks; i++) {
        const struct lkl_boot_disk *d = &a->disks[i];

        if (d->flags & ~(LKL_BOOT_F_DISK_RO | LKL_BOOT_F_DISK_SWAP |
                         LKL_BOOT_F_DISK_GROW | LKL_BOOT_F_DISK_STRIPED))
            return LKL_EINVAL;
        if (d->flags & LKL_BOOT_F_DISK_SWAP) {
            if ((d->flags & LKL_BOOT_F_DISK_GROW) || ((a->flags & LKL_BOOT_F_MOUNT_ROOT) && i == a->root_disk) ||
                d->size % 512 || d->size / LKL_SWAP_PAGE_BYTES < 2 || d->size / LKL_SWAP_PAGE_BYTES - 1 > 0xffffffffu)
                return lkl_core_swap_error(i, "node", LKL_EINVAL);
            if (d->flags & LKL_BOOT_F_DISK_RO)
                return lkl_core_swap_error(i, "open", 30); /* EROFS, same number on Linux and FreeBSD */
        }
        if ((d->flags & LKL_BOOT_F_DISK_GROW) &&
            (!(a->flags & LKL_BOOT_F_MOUNT_ROOT) || i != a->root_disk || (d->flags & LKL_BOOT_F_DISK_RO)))
            return LKL_EINVAL;
    }
    if (a->root_reserved != 0 || a->root_part > 255 || (!(a->flags & LKL_BOOT_F_MOUNT_ROOT) && (a->root_part != 0 || a->root_opts != NULL)))
        return LKL_EINVAL;              /* the root fields only exist with MOUNT_ROOT; a partition is 1..255 */
    if (a->flags & LKL_BOOT_F_MOUNT_ROOT) {
        if (a->root_disk >= a->ndisks || a->nmounts > LKL_BOOT_MAX_MOUNTS || (a->nmounts && !a->mounts))
            return LKL_EINVAL;
    } else if (a->nmounts != 0 || a->nxmounts != 0 || a->newroot != NULL) {
        return LKL_EINVAL;
    }
    if (a->xmounts_pad != 0 || a->nxmounts > LKL_BOOT_MAX_XMOUNTS || (a->nxmounts && !a->xmounts))
        return LKL_EINVAL;
    if (a->lease_watchdog_ms != 0 && (a->lease_watchdog_ms < 50 || a->lease_watchdog_ms > 3600000u))
        return LKL_EINVAL;              /* 0 = off, else 50 ms .. 1 h */
    if (a->netdev > 1 || a->reserved_net_count != 0)
        return LKL_EINVAL;              /* netdev 1 = same-port host-socket backend; remaps are no longer supported */
    if ((a->gpu_flags & LKL_BOOT_GPU_F_VIRGL) && a->gpu_name[0] == 0)
        return LKL_EINVAL;              /* host GL must have a virtio-gpu device */
    return 0;
}

/* Copy the root/extra-mount description (caller memory) into rootfs_cfg. */
static int rootfs_import(unsigned cf)
{
    struct lkl_boot_mount bm[LKL_BOOT_MAX_MOUNTS];
    char fst[sizeof(rootfs_cfg.root.fstype)];
    lkl_u32 i, j;
    int e;

    lkl_zero(&rootfs_cfg, sizeof(rootfs_cfg));
    for (i = 0; i < bargs.ndisks; i++)
        if (bargs.disks[i].flags & LKL_BOOT_F_DISK_SWAP)
            rootfs_cfg.swap_last_page[i] = (lkl_u32)(bargs.disks[i].size / LKL_SWAP_PAGE_BYTES - 1);
    rootfs_cfg.mount_root = (bargs.flags & LKL_BOOT_F_MOUNT_ROOT) != 0;
    if (!rootfs_cfg.mount_root)
        return 0;
    e = c_in_str(cf, fst, bargs.root_fstype, sizeof(fst));
    if (e)
        return e;
    for (j = 0; fst[j]; j++) rootfs_cfg.root.fstype[j] = fst[j];
    if (!j) { rootfs_cfg.root.fstype[0] = 'e'; rootfs_cfg.root.fstype[1] = 'x'; rootfs_cfg.root.fstype[2] = 't'; rootfs_cfg.root.fstype[3] = '4'; }
    rootfs_cfg.grow_root = (bargs.disks[bargs.root_disk].flags & LKL_BOOT_F_DISK_GROW) != 0;
    if (rootfs_cfg.grow_root && !lkl_equal(rootfs_cfg.root.fstype, "ext4", sizeof("ext4")))
        return LKL_EINVAL;
    rootfs_cfg.root.disk = bargs.root_disk;
    rootfs_cfg.root.part = bargs.root_part;
    e = c_in_str(cf, rootfs_cfg.root.options, bargs.root_opts, sizeof(rootfs_cfg.root.options));
    if (e)
        return e;
    rootfs_cfg.root.flags = (bargs.disks[bargs.root_disk].flags & LKL_BOOT_F_DISK_RO) ? LKL_BOOT_MOUNT_F_RO : 0;
    rootfs_cfg.early = (bargs.flags & LKL_BOOT_F_EARLY_MOUNTS) != 0;
    rootfs_cfg.nmounts = bargs.nmounts;
    if (bargs.nmounts) {
        e = c_in_buf(cf, bm, bargs.mounts, bargs.nmounts * (lkl_u32)sizeof(bm[0]));
        if (e)
            return e;
    }
    for (i = 0; i < bargs.nmounts; i++) {
        struct lkl_rootfs_mount *m = &rootfs_cfg.mounts[i];

        if ((bm[i].flags & ~(LKL_BOOT_MOUNT_F_RO | LKL_BOOT_MOUNT_F_NOSUID | LKL_BOOT_MOUNT_F_NODEV | LKL_BOOT_MOUNT_F_NOEXEC |
                             LKL_BOOT_MOUNT_F_MKDIR | LKL_BOOT_MOUNT_F_TMPFS | LKL_BOOT_MOUNT_PART_MASK)) ||
            ((bm[i].flags & LKL_BOOT_MOUNT_F_TMPFS) && (bm[i].flags & LKL_BOOT_MOUNT_PART_MASK)) ||
            (!(bm[i].flags & LKL_BOOT_MOUNT_F_TMPFS) && bm[i].disk >= bargs.ndisks))
            return LKL_EINVAL;
        if (!(bm[i].flags & LKL_BOOT_MOUNT_F_TMPFS) && (bargs.disks[bm[i].disk].flags & LKL_BOOT_F_DISK_SWAP))
            return lkl_core_swap_error(bm[i].disk, "node", LKL_EINVAL);
        m->disk = bm[i].disk;
        m->part = (bm[i].flags & LKL_BOOT_MOUNT_PART_MASK) >> LKL_BOOT_MOUNT_PART_SHIFT;
        m->flags = bm[i].flags & ~LKL_BOOT_MOUNT_PART_MASK;
        if (!(bm[i].flags & LKL_BOOT_MOUNT_F_TMPFS) && (bargs.disks[m->disk].flags & LKL_BOOT_F_DISK_RO))
            m->flags |= LKL_BOOT_MOUNT_F_RO;
        e = c_in_str(cf, m->options, bm[i].options, sizeof(m->options));
        if (e)
            return e;
        e = c_in_str(cf, fst, bm[i].fstype, sizeof(fst));
        if (e)
            return e;
        for (j = 0; fst[j]; j++) m->fstype[j] = fst[j];
        if (!j) { m->fstype[0] = 'e'; m->fstype[1] = 'x'; m->fstype[2] = 't'; m->fstype[3] = '4'; }
        if (bm[i].flags & LKL_BOOT_MOUNT_F_TMPFS) {
            const char t[] = "tmpfs";
            for (j = 0; j < sizeof(t); j++) m->fstype[j] = t[j];     /* the filesystem type of a tmpfs is not a choice */
        }
        if (!bm[i].path)
            return LKL_EINVAL;
        e = c_in_str(cf, m->path, bm[i].path, sizeof(m->path));
        if (e)
            return e;
        if (m->path[0] != '/')
            return LKL_EINVAL;
    }
    rootfs_cfg.nxmounts = bargs.nxmounts;
    if (bargs.nxmounts) {
        struct lkl_boot_xmount xm[LKL_BOOT_MAX_XMOUNTS];

        e = c_in_buf(cf, xm, bargs.xmounts, bargs.nxmounts * (lkl_u32)sizeof(xm[0]));
        if (e)
            return e;
        for (i = 0; i < bargs.nxmounts; i++) {
            struct lkl_rootfs_xmount *m = &rootfs_cfg.xmounts[i];
            lkl_u32 part = (xm[i].flags & LKL_BOOT_XMOUNT_PART_MASK) >> LKL_BOOT_XMOUNT_PART_SHIFT;

            if ((xm[i].flags & ~(LKL_BOOT_XMOUNT_F_RO | LKL_BOOT_XMOUNT_F_NOSUID | LKL_BOOT_XMOUNT_F_NODEV | LKL_BOOT_XMOUNT_F_NOEXEC | LKL_BOOT_XMOUNT_F_BIND |
                                 LKL_BOOT_XMOUNT_F_REC | LKL_BOOT_XMOUNT_F_MKDIR | LKL_BOOT_XMOUNT_F_DISK | LKL_BOOT_XMOUNT_F_PRIVATE | LKL_BOOT_XMOUNT_PART_MASK)) ||
                (part && !(xm[i].flags & LKL_BOOT_XMOUNT_F_DISK)) ||
                ((xm[i].flags & LKL_BOOT_XMOUNT_F_DISK) && (xm[i].disk >= bargs.ndisks || (xm[i].flags & LKL_BOOT_XMOUNT_F_BIND))) ||
                ((xm[i].flags & LKL_BOOT_XMOUNT_F_REC) && !(xm[i].flags & LKL_BOOT_XMOUNT_F_BIND)) ||
                ((xm[i].flags & LKL_BOOT_XMOUNT_F_BIND) && !xm[i].source) || !xm[i].path)
                return LKL_EINVAL;
            if ((xm[i].flags & LKL_BOOT_XMOUNT_F_DISK) && (bargs.disks[xm[i].disk].flags & LKL_BOOT_F_DISK_SWAP))
                return lkl_core_swap_error(xm[i].disk, "node", LKL_EINVAL);
            m->disk = xm[i].disk;
            m->part = part;
            m->flags = xm[i].flags & ~LKL_BOOT_XMOUNT_PART_MASK;
            if ((xm[i].flags & LKL_BOOT_XMOUNT_F_DISK) && (bargs.disks[m->disk].flags & LKL_BOOT_F_DISK_RO))
                m->flags |= LKL_BOOT_XMOUNT_F_RO;
            e = c_in_str(cf, m->source, xm[i].source, sizeof(m->source));
            if (!e) e = c_in_str(cf, m->fstype, xm[i].fstype, sizeof(m->fstype));
            if (!e) e = c_in_str(cf, m->path, xm[i].path, sizeof(m->path));
            if (!e) e = c_in_str(cf, m->options, xm[i].options, sizeof(m->options));
            if (e)
                return e;
            if (m->path[0] != '/' || ((m->flags & LKL_BOOT_XMOUNT_F_BIND) && m->source[0] != '/'))
                return LKL_EINVAL;
        }
    }
    e = c_in_str(cf, rootfs_cfg.newroot, bargs.newroot, sizeof(rootfs_cfg.newroot));
    if (e)
        return e;
    if (rootfs_cfg.newroot[0] != 0 && rootfs_cfg.newroot[0] != '/')
        return LKL_EINVAL;
    return 0;
}

#if LKL_CORE_TEST
int lkl_test_boot_needs_prepare = -1;   /* host tests: -1 = the target's constant, 0/1 forces the policy */
#define BOOT_NEEDS_PREPARE() (lkl_test_boot_needs_prepare >= 0 ? lkl_test_boot_needs_prepare : LKL_TARGET_BOOT_NEEDS_PREPARE)
#else
#define BOOT_NEEDS_PREPARE() LKL_TARGET_BOOT_NEEDS_PREPARE
#endif
static int boot_impl(void *td, void *arg, unsigned cf, int *step);
/* The target's veto over BOOT (PS5: a half-finalized core); the default allows every BOOT. */
__attribute__((weak)) int lkl_target_boot_blocked(void) { return 0; }
#if LKL_CORE_TEST
static int boot_raw;                    /* lkl_start_kernel's raw return (negative Linux errno) */
#endif

int lkl_core_boot(void *td, void *arg, unsigned cf)
{
    int step = 0;
    int e = boot_impl(td, arg, cf, &step);

#if LKL_CORE_TEST
    /* Test builds only: name the failing BOOT stage in the log ring (LOG_READ). */
    if (e == 0) {
        char m[48];
        lkl_u32 n = 0, i;
        static const char pre[] = "core: BOOT ok base=0x";
        lkl_u64 base = lkl_blob_header.relocated_base;

        for (i = 0; i + 1 < sizeof(pre); i++) m[n++] = pre[i];
        {
            static const char hx[] = "0123456789abcdef";
            int sh;
            for (sh = 60; sh >= 0; sh -= 4)
                m[n++] = hx[(base >> sh) & 15];
        }
        m[n++] = '\n';
        lkl_host_log_write(m, (int)n);
    }
    if (e) {
        char m[80];
        lkl_u32 n = 0, i;
        static const char pre[] = "core: BOOT err=";
        static const char mid[] = " stage=";
        static const char raw[] = " raw=";

        for (i = 0; i + 1 < sizeof(pre); i++) m[n++] = pre[i];
        n += put_u64(m + n, (lkl_u64)(unsigned)e);
        for (i = 0; i + 1 < sizeof(mid); i++) m[n++] = mid[i];
        n += put_u64(m + n, (lkl_u64)(unsigned)step);
        for (i = 0; i + 1 < sizeof(raw); i++) m[n++] = raw[i];
        if (boot_raw < 0)
            m[n++] = '-';
        n += put_u64(m + n, (lkl_u64)(boot_raw < 0 ? -boot_raw : boot_raw));
        m[n++] = '\n';
        lkl_host_log_write(m, (int)n);
    }
#endif
    return e;
}

static void proc_vec_inc(void) { lkl_life_inc(LKL_LIFE_PROC_VEC); }
static void proc_vec_dec(void) { lkl_life_dec(LKL_LIFE_PROC_VEC); }

/* Runs on the PID 1 endpoint thread right before it leaves (core/proc).  A crash kills the core; an orderly
 * exit (reboot/halt from Linux) is recorded and the controller's HALT completes the stop.
 *
 * While HALT is draining a live guest (state HALTING) PID 1 ends because HALT refuses it the CPU lease (the quiesce makes every new Linux entry fail, the
 * faulting/syscalling endpoints are then ended by the vec layer), not because it crashed.  Declaring DEAD there is wrong twice over: it turns an orderly
 * HALT into DEAD(PID1), and DEAD unwinds the lease owner mid-Linux, which leaves the lease held for ever so the quiesce wait can never see Linux stopped:
 * `lklctl halt` then fails -EBUSY after its 2 s quiesce bound (core_quiesce -16, owner = whatever Linux task was current: swapper, ksoftirqd/0). */
static void on_pid1_exit(const struct lkl_proc_pid1_exit *info)
{
    if (info->orderly) {
        lkl_st32(&lkl_keep.pid1_orderly, 1);
    } else if (lkl_ld32(&lkl_keep.state) == LKL_STATE_HALTING) {
        static const char m[] = "core: pid1 ended while HALTING (drained, not a crash)\n";

        lkl_host_log_write(m, (int)sizeof(m) - 1);
    } else {
        lkl_core_set_dead(LKL_CORE_DEAD_PID1);
    }
}

static char init_path_buf[INIT_PATH_MAX];
static char init_args[INIT_ARG_BYTES], init_env[INIT_ENV_BYTES];
static const char *init_argv[INIT_MAX_ARGS + 1], *init_envp[INIT_MAX_ARGS + 1];
static int init_linux_errno;

/* argc NUL-terminated strings back to back -> NULL-terminated pointer array (kernel memory). */
static int split_strings(char *buf, lkl_u32 len, lkl_u32 count, const char **vec)
{
    lkl_u32 i, off = 0;

    if (count > INIT_MAX_ARGS)
        return LKL_EINVAL;
    for (i = 0; i < count; i++) {
        lkl_u32 j = off;

        while (j < len && buf[j])
            j++;
        if (j >= len)
            return LKL_EINVAL;          /* unterminated */
        vec[i] = buf + off;
        off = j + 1;
    }
    vec[count] = (const char *)0;
    return 0;
}

static int init_body(void *unused)
{
    (void)unused;
    return lkl_proc_start_init(init_path_buf, init_argv, init_envp, &init_linux_errno);
}

/* The root step issues lkl_syscall()s; LKL gives every calling host thread a private "legacy" host task (a TLS binding)
 * that stays until the thread dies, and a thread with such a binding cannot claim PID 1 (lkl_external_task_claim_init:
 * EBUSY).  The controller thread must therefore stay clean: the mounts run on a short-lived LKL kthread whose exit
 * retires the binding through the normal TLS destructor path. */
struct root_job { void *td; int rc; int run_fs; };

static void root_job_thread(void *arg)
{
    struct root_job *j = arg;

    if (j->run_fs)
        j->rc = lkl_core_guarded(j->td, lkl_core_rootfs_body, &rootfs_cfg);
    else
        j->rc = 0;
    if (!j->rc && bargs.init_path != (const char *)0)
        j->rc = lkl_core_guarded(j->td, lkl_module_meta_install, (void *)0);
}

static int run_root_step(void *td, int run_fs)
{
    struct root_job job;
    lkl_thread_t t;

    job.td = td;
    job.run_fs = run_fs;
    job.rc = LKL_EOWNERDEAD;
    t = lkl_core_host_ops.thread_create(root_job_thread, &job);
    if (!t)
        return LKL_ENOMEM;
    lkl_core_host_ops.thread_join(t);
    return job.rc;
}

static int start_pid1(void *td, unsigned cf)
{
    struct lkl_proc_cfg pc;
    int e;

    if (bargs.argv_len > INIT_ARG_BYTES || bargs.envp_len > INIT_ENV_BYTES)
        return LKL_EINVAL;
    e = c_in_str(cf, init_path_buf, bargs.init_path, sizeof(init_path_buf));
    if (!e && bargs.argv_len)
        e = c_in_buf(cf, init_args, bargs.argv_buf, bargs.argv_len);
    if (!e && bargs.envp_len)
        e = c_in_buf(cf, init_env, bargs.envp_buf, bargs.envp_len);
    if (!e)
        e = split_strings(init_args, bargs.argv_len, bargs.argc, init_argv);
    if (!e)
        e = split_strings(init_env, bargs.envp_len, bargs.envc, init_envp);
    if (e)
        return e;
    if (bargs.argc == 0) {              /* Linux execve needs argv[0]: default to the init path */
        init_argv[0] = init_path_buf;
        init_argv[1] = (const char *)0;
    }
    lkl_hostfs_install();               /* the guest's host_fs / host_exec host ops (core/host/host_fs.c) */
    lkl_zero(&pc, sizeof(pc));
    pc.host_ops = &lkl_core_host_ops;
    pc.linux64_vec = (void *)(unsigned long)lkl_keep.linux64_vec;
    pc.proc_vec_inc = proc_vec_inc;
    pc.proc_vec_dec = proc_vec_dec;
    pc.boot_td = LKL_TARGET_ENDPOINT_CRED_FROM_BOOT ? td : (void *)0;
    pc.on_pid1_exit = on_pid1_exit;
    pc.vcpus = boot_vcpus;
    lkl_vec_set_vcpus(boot_vcpus);
    pc.spawn_prepare = lkl_console_spawn_prepare;
    e = lkl_proc_init(&pc);
    if (e)
        return e;
    lkl_st32(&lkl_keep.proc_up, 1);
    init_linux_errno = 0;
    e = lkl_core_guarded(td, init_body, (void *)0);
    if (e == LKL_EOWNERDEAD)
        return e;
    if (e)
        return e;                       /* a failing exec is LKL_EINVAL, Linux errno in init_linux_errno */
    {
        struct lkl_frame_cfg fc;

        lkl_zero(&fc, sizeof(fc));
        fc.run_bound = lkl_proc_launcher_run;   /* the launcher is bound while FRAME_READ talks to DRM */
        e = lkl_frame_init(&fc);
        if (e)
            return e;
    }
    return 0;
}

/* BOOT copies the disk array itself, but striped disks also contain pointers
 * to caller-owned set and descriptor arrays. Never dereference those from
 * kernel mode: on FreeBSD, even an otherwise valid user address may fault
 * with supervisor protection rather than returning EFAULT. The block backend
 * takes its own references to all descriptors before this function returns. */
static int boot_add_file_disk(void *td, const struct lkl_boot_disk *disk,
                              unsigned cf, lkl_u32 nqueues, int *id)
{
    struct lkl_boot_disk staged = *disk;
    struct lkl_boot_stripe_set *sets = NULL;
    lkl_s32 *fds = NULL;
    lkl_u32 parts = 0;
    int e;

    if (!(disk->flags & LKL_BOOT_F_DISK_STRIPED))
        return lkl_dev_blk_add_file(td, disk, nqueues, id);
    /* Bound caller-controlled metadata before allocating or multiplying. */
    if (!disk->stripe_sets || !disk->stripe_set_count ||
        disk->stripe_set_count > (1u << 20) / sizeof(*sets))
        return LKL_EINVAL;
    sets = lkl_core_host_ops.mem_alloc((lki_ulong)disk->stripe_set_count * sizeof(*sets));
    if (!sets)
        return LKL_ENOMEM;
    e = c_in_buf(cf, sets, disk->stripe_sets,
                 (lki_ulong)disk->stripe_set_count * sizeof(*sets));
    if (e)
        goto out;
    for (lkl_u32 s = 0; s < disk->stripe_set_count; s++) {
        if (sets[s].part_count < LKL_BOOT_STRIPE_MIN_PARTS ||
            sets[s].part_count > ((1u << 20) / sizeof(*fds)) - parts) {
            e = LKL_EINVAL;
            goto out;
        }
        parts += sets[s].part_count;
    }
    fds = lkl_core_host_ops.mem_alloc((lki_ulong)parts * sizeof(*fds));
    if (!fds) {
        e = LKL_ENOMEM;
        goto out;
    }
    parts = 0;
    for (lkl_u32 s = 0; s < disk->stripe_set_count; s++) {
        const lkl_s32 *user_fds = sets[s].fds;
        lkl_u32 count = sets[s].part_count;

        e = c_in_buf(cf, fds + parts, user_fds, (lki_ulong)count * sizeof(*fds));
        if (e)
            goto out;
        sets[s].fds = fds + parts;
        parts += count;
    }
    staged.stripe_sets = sets;
    e = lkl_dev_blk_add_file(td, &staged, nqueues, id);
out:
    if (fds)
        lkl_core_host_ops.mem_free(fds);
    lkl_core_host_ops.mem_free(sets);
    return e;
}

static int boot_impl(void *td, void *arg, unsigned cf, int *step)
{
    struct lkl_host_cfg cfg;
    lkl_u32 i, n;
    int e, id;
    lkl_u32 st;
    int run_fs = 0, detail_prof;

    if (!lkl_cas32(&lkl_keep.booted, 0, 1))
        return LKL_EBUSY;
    lkl_st32(&lkl_keep.guest_init_ready, 0);
    st = lkl_ld32(&lkl_keep.state);
    if (st != LKL_STATE_BOOTING) {
        lkl_st32(&lkl_keep.booted, 0);
        return st == LKL_STATE_DEAD ? LKL_EOWNERDEAD : LKL_EBUSY;
    }
    /* From here every early failure releases the claim and leaves BOOTING. */
    *step = 1;                          /* copy args */
    e = c_in_buf(cf, &bargs, arg, sizeof(lkl_u32));
    if (!e) {
        lkl_u32 have = *(lkl_u32 *)&bargs;
        const lki_ulong old_size = __builtin_offsetof(struct lkl_ctl_boot_args, ncpus);

        bargs.ncpus = bargs.ncpus_pad = 0;
        e = have < old_size ? LKL_EINVAL :
            c_in_buf(cf, &bargs, arg, have < sizeof(bargs) ? old_size : sizeof(bargs));
    }
    if (!e) {
        *step = 2;                      /* validate */
        e = boot_validate();
    }
    if (!e)
        e = c_in_str(cf, ucmd, bargs.cmdline, sizeof(ucmd));
    if (!e)
        e = pf_parse_cmdline(ucmd, &pf_core_mask);
#if LKL_TARGET_FIXED_CPU_SET
    if (!e && cmdline_has_cpu_override())
        e = LKL_EINVAL;
#endif
    if (!e) {
        run_fs = (bargs.flags & LKL_BOOT_F_MOUNT_ROOT) != 0;
        for (i = 0; !run_fs && i < bargs.ndisks; i++)
            run_fs = (bargs.disks[i].flags & LKL_BOOT_F_DISK_SWAP) != 0;
        if (run_fs)
            e = rootfs_import(cf);
    }
    if (e)
        goto early_fail;

    /* cmdline = "mem=<K>K " + caller's */
    n = 0;
    cmdline[n++] = 'm'; cmdline[n++] = 'e'; cmdline[n++] = 'm'; cmdline[n++] = '=';
    n += put_u64(cmdline + n, bargs.ram_bytes / 1024);
    cmdline[n++] = 'K'; cmdline[n++] = ' ';
    {
        /* A guest that lends memory to the GPU (virtio-balloon) lends whole 2 MiB blocks of a movable zone, as large as the most the balloon may hold (dev_balloon.c
         * BALLOON_MAX_PCT_STARVED): everything else in that zone can be moved, so a block can still be made after hours of use.  The kernel's own memory cannot live in
         * that zone, so at least 1 GiB stays outside it: in the pf276 SotTR session a 2.8 GiB guest peaked at 265 MiB of slab, kernel stacks, page tables, vmalloc and
         * per-CPU memory, and about 0.4 GiB of everything off the LRU lists. */
        int lends = 0;
#if LKL_TARGET_RAM_DONATION
        lends = ps5_ram_balloon_available();
#elif LKL_CORE_TEST
        static const char opt[] = "lkl_balloon_test=";
        unsigned k;

        for (k = 0; ucmd[k] && !lends; k++)
            lends = (k == 0 || ucmd[k - 1] == ' ' || ucmd[k - 1] == '\t') && lkl_equal(ucmd + k, opt, sizeof(opt) - 1);
#endif
        if (lends) {
            static const char mc[] = "movablecore=";

            lkl_copy(cmdline + n, mc, sizeof(mc) - 1);
            n += sizeof(mc) - 1;
            const lkl_u64 most = bargs.ram_bytes / 5 * 3, outside = bargs.ram_bytes > (1ull << 30) ? bargs.ram_bytes - (1ull << 30) : 0;

            n += put_u64(cmdline + n, (most < outside ? most : outside) / 1024);
            cmdline[n++] = 'K'; cmdline[n++] = ' ';
        }
    }
#if LKL_TARGET_FIXED_CPU_SET
    boot_vcpus = LKL_TARGET_PS5_CPU_COUNT(bargs.flags & LKL_BOOT_F_PS5_CPUS_ALL);
#ifdef LKL_SMP
    bargs.ncpus = boot_vcpus;
#endif
    lkl_printf("ps5: boot CPU set=%s vcpus=%u tokens=%u\n",
               bargs.flags & LKL_BOOT_F_PS5_CPUS_ALL ? "all" : "game",
               boot_vcpus, bargs.ncpus ? bargs.ncpus : 1);
#else
    /* FreeBSD reports the host's CPU count, or one under --one-host-cpu. */
    boot_vcpus = (bargs.flags & LKL_BOOT_F_ONE_HOST_CPU) ? 1 : (lki->mp_ncpus != NULL && *lki->mp_ncpus > 1 ? (lkl_u32)*lki->mp_ncpus : 1);
    if (boot_vcpus > 64)
        boot_vcpus = 64;
#endif
    {
        static const char vc[] = "lkl_vcpus=";
        unsigned k;

        for (k = 0; vc[k]; k++)
            cmdline[n++] = vc[k];
        n += put_u64(cmdline + n, boot_vcpus);
        cmdline[n++] = ' ';
    }
#ifdef LKL_SMP
    if (bargs.ncpus > 1) {
        static const char nc[] = "lkl_ncpus=";

        lkl_copy(cmdline + n, nc, sizeof(nc) - 1);
        n += sizeof(nc) - 1;
        n += put_u64(cmdline + n, bargs.ncpus);
        cmdline[n++] = ' ';
    }
#endif
    {
        /* With CONFIG_VT_CONSOLE the VT console could become /dev/console: keep the ring as
         * the default when the caller did not select any console. */
        static const char dflt[] = "console=ttyLKL0 ";
        int lkl;
        unsigned k;

        if (!cmdline_console(&lkl))
            for (k = 0; dflt[k]; k++)
                cmdline[n++] = dflt[k];
    }
    for (i = 0; ucmd[i] && n + 1 < sizeof(cmdline); i++) {
        static const char old[] = "console=lkl_console";
        static const char current[] = "console=ttyLKL0";
        unsigned k;

        if ((i == 0 || ucmd[i - 1] == ' ' || ucmd[i - 1] == '\t') &&
            lkl_equal(ucmd + i, old, sizeof(old) - 1) &&
            console_option_end(ucmd[i + sizeof(old) - 1])) {
            for (k = 0; k < sizeof(current) - 1; k++)
                cmdline[n++] = current[k];
            i += sizeof(old) - 2;
        } else {
            cmdline[n++] = ucmd[i];
        }
    }
    cmdline[n] = 0;
    warn_console_option();

    lkl_zero(&cfg, sizeof(cfg));
#if LKL_CORE_TEST
    cfg.flags |= LKL_HOST_CFG_STACK_PAINT | LKL_HOST_CFG_ALLOC_AUDIT;     /* test blobs always audit M_LKL allocations */
#endif
    if (bargs.flags & LKL_BOOT_F_ALLOC_AUDIT)
        cfg.flags |= LKL_HOST_CFG_ALLOC_AUDIT;                          /* default off in production */
    if (bargs.flags & LKL_BOOT_F_ONE_HOST_CPU)
        cfg.one_cpu_plus1 = bargs.one_host_cpu + 1;                     /* default off: every LKL kthread then confines itself to that host CPU (ENOTSUP without the import) */
    *step = 3;                          /* lkl_host_init */
    if (BOOT_NEEDS_PREPARE() && lkl_target_boot_blocked()) {
        static const char blocked[] = "core: BOOT refused (ENXIO): the core is half-finalized (a FINI removed its routes and did not seal); the loader must complete FINI and re-arm it\n";

        lkl_host_log_write(blocked, (int)sizeof(blocked) - 1);
        e = LKL_ENXIO;
        goto early_fail;
    }
    if (lkl_ld32(&lkl_keep.prepared)) {
        if (!lkl_ld32(&lkl_keep.host_up)) {         /* cannot happen: prepared is cleared with host_up */
            e = LKL_EINVAL;
            goto early_fail;
        }
    } else {
        if (BOOT_NEEDS_PREPARE()) {        /* the BOOT caller must not create the kproc (a process): LKL_CTL_PREPARE did that in another context */
            static const char refused[] = "core: BOOT refused (ENXIO): no prepared host layer (the core was HALTed, FINIed or never PREPAREd); the loader must re-arm it: FINI + re-init with PREPARE (core:2:prepare=1)\n";

            lkl_host_log_write(refused, (int)sizeof(refused) - 1);
            e = LKL_ENXIO;
            goto early_fail;
        }
        e = lkl_host_init(lki, kab, &cfg);
        if (e)
            goto early_fail;
        lkl_st32(&lkl_keep.host_up, 1);
    }
#if LKL_TARGET_FIXED_CPU_SET
    e = boot_ps5_cpu_policy(!(bargs.flags & LKL_BOOT_F_PS5_CPUS_ALL));
    if (e)
        goto early_teardown;
#endif
    /* Dispatch each native IRQ source on its own pump shard, with at least
     * one pump per configured guest CPU before devices allocate sources. */
    e = lkl_host_irq_configure(bargs.ncpus ? bargs.ncpus : 1);
    if (e)
        goto early_teardown;
    *step = 12;                         /* LKL RAM: reserved here so running out of memory is a clean BOOT failure (ENOMEM), not a DEAD half-started kernel */
    e = lkl_host_ram_reserve(bargs.ram_bytes);
    if (e)
        goto early_teardown;
    e = lkl_console_init();             /* stdio rings of SPAWN_F_CONSOLE (host memory: freed by teardown) */
    if (e)
        goto early_teardown;
    *step = 4;                          /* lkl_dev_init */
    /* A partial dev_init also owns resources; teardown must run its finalizer. */
    lkl_st32(&lkl_keep.dev_up, 1);
    lkl_dev_set_worker_create(lkl_host_device_thread_create);
    e = lkl_dev_init(lki, kab, &lkl_core_host_ops);
    if (e)
        goto early_teardown;
    *step = 5;                          /* disks */
    for (i = 0; i < bargs.ndisks; i++) {
        lkl_u32 nqueues = 1;
#ifdef LKL_SMP
        if (bargs.ncpus > 1)
            nqueues = bargs.ncpus;
#endif
        e = boot_add_file_disk(td, &bargs.disks[i], cf, nqueues, &id);
        if (e && (bargs.disks[i].flags & LKL_BOOT_F_DISK_SWAP))
            e = lkl_core_swap_error(i, "open", (unsigned)e);
        if (e)
            goto early_teardown;
    }
    /* After the disks: rootfs.c finds disk N at virtio-mmio.N (vd<a+N>). */
#if LKL_TARGET_RAM_DONATION
    /* Only retained donated RAM has authenticated SDK allocation offsets.
     * The device binds stock Linux; gpud's GET lends 16 KiB groups. */
    {
        struct ps5_ram_stats ram_stats;
        ps5_ram_stats_get(&ram_stats);
        if (ram_stats.taken == (lkl_u64)lkl_ram_nframes * 4096u &&
            ps5_ram_balloon_available()) {
            e = lkl_dev_balloon_add(&ps5_balloon_owner, lkl_ram_nframes, (int *)0);
            if (e)
                goto early_teardown;
        }
    }
#elif LKL_CORE_TEST
    /* Test blobs without donated RAM (the FreeBSD VM tier): `lkl_balloon_test=1` (or `=nofloor`: no deflate floor) on the BOOT command line adds the balloon over plain
     * guest RAM (core/dev/dev_balloon.c test owner).  Linux ignores the unknown option. */
    {
        static const char opt[] = "lkl_balloon_test=";
        unsigned k;

        for (k = 0; ucmd[k]; k++) {
            if ((k == 0 || ucmd[k - 1] == ' ' || ucmd[k - 1] == '\t') && lkl_equal(ucmd + k, opt, sizeof(opt) - 1)) {
                const char *v = ucmd + k + sizeof(opt) - 1;
                const int no_floor = lkl_equal(v, "nofloor", 7);
                const char end = no_floor ? v[7] : (v[0] == '1' ? v[1] : 'x');

                if (end == 0 || end == ' ' || end == '\t') {
                    e = lkl_dev_balloon_add_test(lkl_ram_nframes, no_floor, (int *)0);
                    if (e)
                        goto early_teardown;
                    break;
                }
            }
        }
    }
#endif
    if (bargs.gpu_name[0] != 0) {
        struct lkl_gpu_cfg gcfg;
        unsigned k;

        for (k = 0; k < sizeof(gcfg); k++)
            ((unsigned char *)&gcfg)[k] = 0;
        gcfg.size = sizeof(gcfg);
        if ((bargs.gpu_flags & ~(lkl_u32)(LKL_BOOT_GPU_F_REQUIRE_SERVER | LKL_BOOT_GPU_F_SCANOUT_CRC | LKL_BOOT_GPU_F_VIRGL)) != 0 || bargs.gpu_name[sizeof(bargs.gpu_name) - 1] != 0 ||
            bargs.gpu_scanout_pad != 0 || bargs.gpu_wl_pad != 0) {
            e = LKL_EINVAL;
            goto early_teardown;
        }
        gcfg.flags = ((bargs.gpu_flags & LKL_BOOT_GPU_F_REQUIRE_SERVER) ? LKL_GPU_F_REQUIRE_SERVER : 0) |
                     ((bargs.gpu_flags & LKL_BOOT_GPU_F_SCANOUT_CRC) ? LKL_GPU_F_SCANOUT_CRC : 0) |
                     ((bargs.gpu_flags & LKL_BOOT_GPU_F_VIRGL) ? LKL_GPU_F_VIRGL : 0);
        gcfg.scanout_w = bargs.gpu_scanout_w;
        gcfg.scanout_h = bargs.gpu_scanout_h;
        gcfg.scanout_hz = bargs.gpu_scanout_hz;
        gcfg.wl_dirfd = bargs.gpu_wl_dirfd;
        gcfg.wl_pad = bargs.gpu_wl_pad;
        if (bargs.gpu_wl_name[sizeof(bargs.gpu_wl_name) - 1] != 0) {
            e = LKL_EINVAL;
            goto early_teardown;
        }
        for (k = 0; k + 1 < sizeof(gcfg.wl_name) && k + 1 < sizeof(bargs.gpu_wl_name) && bargs.gpu_wl_name[k] != 0; k++)
            gcfg.wl_name[k] = bargs.gpu_wl_name[k];
        gcfg.dirfd = bargs.gpu_dirfd;
        gcfg.max_contexts = bargs.gpu_max_contexts;
        gcfg.region_bytes = (lkl_u64)bargs.gpu_region_mib << 20;
        for (k = 0; k + 1 < sizeof(gcfg.socket_name) && k + 1 < sizeof(bargs.gpu_name) && bargs.gpu_name[k] != 0; k++)
            gcfg.socket_name[k] = bargs.gpu_name[k];
        *step = 13;                     /* virtio-gpu */
        e = lkl_dev_gpu_add(&gcfg, (int *)0);
        if (e)
            goto early_teardown;
        if (gcfg.region_bytes != 0)     /* an explicit host-visible region is also the wired-memory budget of the window (the default region = the default budget); core/dev stays independent of core/bridge */
            lkl_win_budget_raise(gcfg.region_bytes);
        if (gcfg.scanout_w != 0) {      /* the scanout brings its input devices (plan 3.20): the outer compositor's keyboard and pointer */
            e = lkl_dev_input_add(LKL_INPUT_KEYBOARD, (int *)0);
            if (!e)
                e = lkl_dev_input_add(LKL_INPUT_TABLET, (int *)0);
            if (e)
                goto early_teardown;
        }
    } else if (bargs.gpu_scanout_w != 0 || bargs.gpu_scanout_h != 0 || bargs.gpu_scanout_hz != 0 ||
               bargs.gpu_scanout_pad != 0 || (bargs.gpu_flags & LKL_BOOT_GPU_F_SCANOUT_CRC) != 0 ||
               bargs.gpu_wl_name[0] != 0) {
        e = LKL_EINVAL;                 /* a scanout belongs to the virtio-gpu device */
        goto early_teardown;
    }
    if ((bargs.flags & LKL_BOOT_F_PAD_INPUT) && !LKL_TARGET_PAD_INPUT)
        lkl_printf("core: LKL_BOOT_F_PAD_INPUT ignored (this build has LKL_PAD_INPUT=0: no virtio touchpad/gamepad)\n");
    if ((bargs.flags & LKL_BOOT_F_PAD_INPUT) && LKL_TARGET_PAD_INPUT) {
        e = lkl_dev_input_add(LKL_INPUT_TOUCHPAD, (int *)0);
        for (lkl_u32 slot = 0; !e && slot < LKL_INPUT_GAMEPADS; slot++)
            e = lkl_dev_input_add(lkl_input_gamepad_kind(slot), (int *)0);
        if (!e)
            e = lkl_dev_input_add(LKL_INPUT_MOUSE, (int *)0);
        if (!e)
            e = lkl_dev_rawhid_add();   /* controllers the target reads at report level (lkl_rawhid.h) */
        if (e)
            goto early_teardown;
        if (ps5_bthid_start != NULL)
            ps5_bthid_start();
        if (ps5_ds4_start != NULL)
            ps5_ds4_start();
    }
    if (bargs.snd_name[0] != 0) {
        struct lkl_snd_cfg scfg;
        unsigned k;

        for (k = 0; k < sizeof(scfg); k++)
            ((unsigned char *)&scfg)[k] = 0;
        scfg.size = sizeof(scfg);
        if ((bargs.snd_flags & ~(lkl_u32)LKL_BOOT_SND_F_REQUIRE_SERVER) != 0 || bargs.snd_name[sizeof(bargs.snd_name) - 1] != 0) {
            e = LKL_EINVAL;
            goto early_teardown;
        }
        scfg.flags = (bargs.snd_flags & LKL_BOOT_SND_F_REQUIRE_SERVER) ? LKL_SND_F_REQUIRE_SERVER : 0;
        scfg.dirfd = bargs.snd_dirfd;
        for (k = 0; k + 1 < sizeof(scfg.socket_name) && k + 1 < sizeof(bargs.snd_name) && bargs.snd_name[k] != 0; k++)
            scfg.socket_name[k] = bargs.snd_name[k];
        *step = 14;                     /* virtio-snd */
        e = lkl_dev_snd_add(&scfg, (int *)0);
        if (e)
            goto early_teardown;
    }
    if (bargs.netdev == 1) {
        /* Give stock network managers a DHCP lease. TCP/UDP/DNS leave the guest through the host-socket bridge, not the NIC. */
        e = lkl_dev_net_add_nat(bargs.netdev_ipv4, (int *)0);
        if (e)
            goto early_teardown;
        *step = 9;                      /* lkl_net_init */
        e = lkl_net_init(bargs.netdev_ipv4);
        if (e)
            goto early_teardown;
        lkl_st32(&lkl_keep.net_up, 1);
        lkl_core_host_ops.host_socket = lkl_net_host_socket;
#if LKL_TARGET_USBIP
        e = lkl_usbip_init();               /* the imported devices' sockets live in the net layer's table */
        if (e)
            goto early_teardown;
#endif
    }
    *step = 6;                          /* lkl_init */
#ifdef LKL_SMP
    e = lkl_host_register_smp_ops();
    if (e < 0) {
        e = linux_errno_to_bsd(e);
        goto early_teardown;
    }
#endif
    lkl_host_view_install();            /* the guest's host_ctl host op and the /proc/host/phys projection hook (core/entry/host_ctl.c): before the kernel's late_initcall probes it */
    if (lkl_init(&lkl_core_host_ops) < 0) {
        e = LKL_EINVAL;
        goto early_teardown;
    }
    lkl_st32(&lkl_keep.guest_init_ready, 1);
    *step = 7;                          /* lkl_mm_register */
    e = lkl_mm_register();              /* projection ops live in LKL .data: every BOOT */
    if (e)
        goto early_teardown;
    e = lkl_bridge_register();          /* the socket bridge's op table (idle until LKL_CTL_BRIDGE adds an endpoint) */
    if (e)
        goto early_teardown;
    if (bargs.flags & LKL_BOOT_F_INITRD) {
        *step = 15;                         /* copy the ISO's unmodified initramfs before start_kernel */
        initrd_copy = lkl_core_host_ops.mem_alloc((lki_ulong)bargs.initrd_size);
        if (!initrd_copy) {
            e = LKL_ENOMEM;
            goto early_teardown;
        }
        e = c_in_buf(cf, initrd_copy, bargs.initrd_data, (lki_ulong)bargs.initrd_size);
        if (!e) {
            int r = lkl_set_initrd(initrd_copy, (unsigned long)bargs.initrd_size);
            if (r < 0)
                e = linux_errno_to_bsd(r);
        }
        if (e)
            goto early_teardown;
    }
    lkl_guard_arm();                    /* tables are final: shadow them for the DEAD-time comparison (guard.c) */

    lkl_vec_ept_track_enable(LKL_TARGET_EPT_PROBE);             /* the last syscall of every endpoint (ps5: ept; default off) */
    detail_prof = LKL_PROF_DETAIL || (bargs.flags & LKL_BOOT_F_PERF);
    /* Keep futex/workqueue aggregates; sample detailed slices/binds only on request. */
    lkl_cpu_prof_configure((LKL_TARGET_PROF_KERNEL ? 6u : 0u) | (detail_prof ? 9u : 0u) |
                           (LKL_TARGET_RCU_NOWAKE ? 32u : 0u) | (LKL_TARGET_SWTRACE ? 64u : 0u));
    *step = 8;                          /* lkl_start_kernel */
    e = lkl_core_guarded(td, start_body, (void *)0);
    if (e == LKL_EOWNERDEAD)
        return e;                       /* DEAD: RESET or HALT drains; claim stays */
#if LKL_CORE_TEST
    boot_raw = e;
#endif
    if (e != 0) {
        /* A failed lkl_start_kernel cannot be retried in place (kernel threads may
         * exist): declare the core DEAD so RESET drains it, like any other failure. */
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return e < 0 ? linux_errno_to_bsd(e) : e;
    }
    if (initrd_copy != NULL) {             /* kernel_init waits for asynchronous initramfs extraction */
        lkl_core_host_ops.mem_free(initrd_copy);
        initrd_copy = (void *)0;
    }
#if LKL_CORE_TEST
    /* Linux runs concurrently with this thread from here on (kernel_init, workers, then PID 1's endpoint): a BOOT-thread call that flips the global irqs_enabled without the lease
     * (the generic UP cmpxchg() in lkl_ext_user_register_umh_ops raced PID 1's first exec: check_irqs_on BUG, K1 matrix #4) counts.  Armed here, not after RUNNING. */
    lkl_irq_lease_check_enable(1);
#endif
    /* /dev/console for PID 1 / systemd: the kernel tty relays through the console rings.  A kernel without a tty
     * (ENXIO) keeps working: only a process that opens /dev/console notices. */
    (void)lkl_console_attach_tty();
    if (run_fs || bargs.init_path != (const char *)0) {
        /* Mount the root, then provide this kernel's module metadata on a
         * private tmpfs before the stock initramfs/distro can run modprobe. */
        *step = 11;
        e = run_root_step(td, run_fs);
        if (e == LKL_EOWNERDEAD)
            return e;
        if (e) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
            return e;
        }
        if (bargs.flags & LKL_BOOT_F_MOUNT_ROOT)
            rootfs_active = 1;
    }
    if (bargs.init_path != (const char *)0) {
        /* K2: endpoints + PID 1.  Without init_path the core boots bare LKL (K1: VFS/test ops only). */
        *step = 10;                     /* lkl_proc_init (endpoints, spawn/reap kthreads) */
        e = start_pid1(td, cf);
        if (e == LKL_EOWNERDEAD)
            return e;
        if (e) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);      /* LKL runs without usable processes: drain via RESET */
            return e;
        }
    }
    if (bargs.flags & LKL_BOOT_F_FASTCALL)
        lkl_vec_fast_enable();                                  /* raw syscall fast table (opt-in): on from RUNNING until HALT/RESET quiesces it */
    if (bargs.flags & LKL_BOOT_F_FASTIDENT)
        lkl_vec_fastident_enable();                             /* identity fast table (opt-in, independent of FASTCALL): on from RUNNING until HALT/RESET quiesces it */
#if LKL_SMP
    if (!(bargs.flags & LKL_BOOT_F_NO_FASTFUTEX) && lkl_external_futex_fast_supported())
#else
    if (bargs.flags & LKL_BOOT_F_FASTFUTEX)
#endif
        lkl_vec_fastfutex_enable();
    lkl_vec_sclat_enable(detail_prof);
    lkl_vec_perf_enable((detail_prof ? LKL_VEC_PERF_DETAIL : 0u) |
                        (detail_prof || LKL_TARGET_PROF_FAULT ? LKL_VEC_PERF_FAULT : 0u));
    if (bargs.flags & LKL_BOOT_F_TRACE) {                   /* default off: the syscall/process trace ring (freed by lkl_core_teardown) */
        void *tb = lkl_core_host_ops.mem_alloc(LKL_TRACE_RING_EVENTS * sizeof(struct lkl_trace_event));

        if (tb == NULL) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
            return LKL_ENOMEM;
        }
        lkl_zero(tb, LKL_TRACE_RING_EVENTS * sizeof(struct lkl_trace_event));
        lkl_vec_trace_start(tb, LKL_TRACE_RING_EVENTS);
    }
    e = lkl_core_lease_start(bargs.lease_watchdog_ms);      /* knob off (default): nothing starts */
    if (e) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return e;
    }
    e = lkl_core_wake_watch_start();                        /* always on: no knob; one sleeping kthread, no lease */
    if (e) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return e;
    }
    if ((LKL_TARGET_PF && (pf_core_mask & PF_CORE_PROF)) ||
        (!LKL_TARGET_PF && LKL_TARGET_PROF_SAMPLER))
        (void)lkl_target_prof_start();
#if LKL_TARGET_PF
    if (pf_core_mask & PF_CORE_HOSTWAIT)
        (void)lkl_target_hostwait_start();
#endif
#if LKL_TARGET_PF
    /* Always: with every pf layer off it starts only the GPU reader's thread (`pf core gc`, ps5_diag/ps5_gpuhang.c); the recorder, coordinator and heartbeat
     * threads still need their layer in pf_core_mask. */
    e = lkl_pf_start();
    if (e && (pf_core_mask & (PF_CORE_REC | PF_CORE_COORD | PF_CORE_GASP)))
        host_log_printf("core: PF recorder unavailable err=%d\n", e);
#endif
    if (!lkl_state_cas(LKL_STATE_BOOTING, LKL_STATE_RUNNING))
        return LKL_EOWNERDEAD;
    lkl_core_ctl_lease_arm(1);          /* ctl ops: a contended lease wait is bounded (EBUSY) and interruptible (EINTR) from now on */
#if LKL_CORE_TEST
    lkl_sched_stale_check_enable(1);    /* TASK_NEW children woken with a stale scheduling entity count (default off, test blobs) */
#endif
    lkl_keep.boot_generation++;
    return 0;

early_teardown:
    if (lkl_ld32(&lkl_keep.state) == LKL_STATE_DEAD)
        return LKL_EOWNERDEAD;          /* HALT (lkl_core_halt_boot) or the watchdog declared DEAD under this BOOT: the DEAD drain is theirs, never two teardowns at once */
    if (lkl_core_teardown(5000) != 0)
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);      /* cannot unwind cleanly: RESET will drain */
    else
        lkl_st32(&lkl_keep.booted, 0);
    return e;
early_fail:
    lkl_st32(&lkl_keep.booted, 0);
    return e;
}

/* LKL_CTL_PREPARE: the host layer (kproc + anchor) in the caller's context; see lkl_core_abi.h. */
int lkl_core_prepare(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_prepare_args pa;
    struct lkl_host_cfg cfg;
    int e;
    lkl_u32 have;

    (void)td;
    e = c_in_buf(cf, &have, arg, sizeof(lkl_u32));
    if (!e)
        e = have < sizeof(pa) ? LKL_EINVAL : c_in_buf(cf, &pa, arg, sizeof(pa));
    if (e)
        return e;
    if ((pa.flags & ~(LKL_PREPARE_F_ALLOC_AUDIT | LKL_PREPARE_F_ONE_HOST_CPU)) != 0 || pa.reserved != 0)
        return LKL_EINVAL;
    if (!lkl_cas32(&lkl_keep.booted, 0, 1))
        return LKL_EBUSY;                           /* a BOOT or another PREPARE owns the claim */
    if (lkl_ld32(&lkl_keep.state) != LKL_STATE_BOOTING || lkl_ld32(&lkl_keep.host_up)) {
        e = lkl_ld32(&lkl_keep.state) == LKL_STATE_DEAD ? LKL_EOWNERDEAD : LKL_EBUSY;
        lkl_st32(&lkl_keep.booted, 0);
        return e;
    }
    lkl_zero(&cfg, sizeof(cfg));
    if (pa.flags & LKL_PREPARE_F_ALLOC_AUDIT)
        cfg.flags |= LKL_HOST_CFG_ALLOC_AUDIT;
    if (pa.flags & LKL_PREPARE_F_ONE_HOST_CPU)
        cfg.one_cpu_plus1 = pa.one_host_cpu + 1;
    e = lkl_host_init(lki, kab, &cfg);
    if (e) {
        lkl_st32(&lkl_keep.booted, 0);
        return e;
    }
    lkl_st32(&lkl_keep.host_up, 1);
    lkl_st32(&lkl_keep.prepared, 1);
    lkl_st32(&lkl_keep.booted, 0);                  /* the claim is BOOT's: a PREPAREd core is still BOOTING and unbooted */
    return 0;
}

/* ------------------------------------------------------------------ *
 * HALT of a running core (K1); the K0 no-LKL path stays in ctl.c.
 * ------------------------------------------------------------------ */
/* The Linux half of HALT: unmount what BOOT mounted (ring events), then lkl_sys_halt().  With PID 1 up, lkl_syscall() from
 * a controller thread has no Linux task bound and returns -EPERM (external mode), so this runs under the launcher binding. */
static int halt_linux(void *do_halt)
{
    long r;

    /* release exactly what BOOT mounted (extras in reverse, then the root), as ring events, before LKL halts */
    if (rootfs_active) {
        (void)lkl_core_shutdown_cleanup(&rootfs_cfg);
        rootfs_active = 0;
    }
#if LKL_CORE_TEST
    if (do_halt != (void *)0 && !lkl_ld32(&lkl_keep.proc_up)) {
        /* Bare K1 mounted disks through TEST_VFS, not rootfs_cfg. */
        r = lkl_test_k1_shutdown_mounts();
        if (r < 0)
            return linux_errno_to_bsd(r);
    }
#endif
    if (do_halt == (void *)0)
        return 0;                       /* endpoints are alive: see lkl_core_halt */
    r = lkl_sys_halt();
    return r < 0 ? linux_errno_to_bsd(r) : 0;
}

static int halt_body(void *do_halt)
{
    int e;

    if (lkl_ld32(&lkl_keep.proc_up)) {
        e = lkl_proc_launcher_run(halt_linux, do_halt);
        if (e >= 0)
            return e;                   /* fn's own result (0 or a FreeBSD errno) */
        /* no launcher (PID 1 gone): fall through to the plain path, which still halts a task-less LKL */
    }
    return halt_linux(do_halt);
}

#define LKL_QUIESCE_TIMEOUT_MS 2000u

/*
 * HALT can block in native code, where DEAD cannot interrupt it. Merely
 * setting DEAD on a watchdog and joining the stuck controller does not bound
 * the syscall. Run the body on a kthread; a timed-out body pins the image and
 * the next DEAD teardown retries once that kthread really finishes.
 */
#define LKL_HALT_BODY_TIMEOUT_MS 60000u
static lkl_u32 halt_body_ms = LKL_HALT_BODY_TIMEOUT_MS;

void lkl_core_halt_body_bound(lkl_u32 ms)
{
    __atomic_store_n(&halt_body_ms, ms ? ms : LKL_HALT_BODY_TIMEOUT_MS, __ATOMIC_RELAXED);
}

static void halt_worker(void *unused)
{
    int rc;

    (void)unused;
    rc = lkl_core_guarded((void *)0, halt_body, halt_worker_arg);
    /* A detached worker can leave after notifying the caller; teardown
     * still waits for the kthread count before releasing host memory. */
    lkl_core_host_ops.thread_detach();
    __atomic_store_n(&halt_worker_rc, rc, __ATOMIC_RELAXED);
    __atomic_store_n(&halt_worker_done, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&halt_worker_done);
}

static int halt_body_bounded(void *td, void *do_halt, lkl_u32 timeout_ms)
{
    lkl_thread_t t;
    lkl_u32 ms = __atomic_load_n(&halt_body_ms, __ATOMIC_RELAXED);
    lkl_u64 start = lkl_core_host_ops.time();

    (void)td;
    if (timeout_ms && ms > timeout_ms)
        ms = timeout_ms;
    halt_worker_arg = do_halt;
    __atomic_store_n(&halt_worker_done, 0, __ATOMIC_RELEASE);
    t = lkl_host_thread_create_bounded(halt_worker, (void *)0, ms);
    if (!t) {
        __atomic_store_n(&halt_worker_done, 1, __ATOMIC_RELEASE);
        return LKL_EBUSY;
    }
    {
        lkl_u64 elapsed = (lkl_core_host_ops.time() - start) / 1000000ull;

        ms = elapsed >= ms ? 0 : ms - (lkl_u32)elapsed;
    }
    if (ms)
        (void)lkl_host_wait_ms_teardown(&halt_worker_done, 0, ms);
    if (!__atomic_load_n(&halt_worker_done, __ATOMIC_ACQUIRE)) {
        lkl_core_emit_halt_timeout_event(__atomic_load_n(&halt_body_ms, __ATOMIC_RELAXED));
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return LKL_EOWNERDEAD;
    }
    return __atomic_load_n(&halt_worker_rc, __ATOMIC_RELAXED);
}

/* Close the CPU to new Linux execution and wait for it to stop (event-driven, bounded; core/host host_dead.c).  The strict confirmation (cpu.lock) runs in a
 * guarded entry frame because a host mutex under DEAD unwinds its caller. */
struct quiesce_ctx { void *td; };

static int quiesce_confirm_fn(void *arg)
{
    *(int *)arg = lkl_cpu_quiesce_confirm();
    return 0;
}

static int quiesce_confirm(void *arg)
{
    int c = 0;

    if (lkl_core_guarded(((struct quiesce_ctx *)arg)->td, quiesce_confirm_fn, &c) != 0)
        return -LKL_EBUSY;                                          /* died while confirming */
    return c;
}

static int lkl_core_linux_quiesce(void *td, lkl_u32 timeout_ms)
{
    struct quiesce_ctx q = { td };
    int why = 0;
    int r = lkl_host_wait_linux_quiet(timeout_ms, quiesce_confirm, &q, &why);

    if (r != 0) {
        struct lkl_lease_brief lb;

        lkl_core_lease_brief(&lb);
        lkl_core_emit_quiesce_event(-LKL_EBUSY, 0, why, &lb);       /* event: negative errno, like the other core events */
    } else {
        lkl_core_emit_quiesce_event(0, 0, 0, (const struct lkl_lease_brief *)0);
    }
    return r == 0 ? 0 : LKL_EBUSY;
}

int lkl_core_halt(void *td, lkl_u32 timeout_ms)
{
    lkl_u64 start_ns = lkl_core_host_ops.time ? lkl_core_host_ops.time() : 0;
    int e, linux_halt;

    /* A loan out is refused BEFORE the state changes: the controller (gpud: retire, unmap, PUT) retries HALT afterwards.  A refusal after the CAS would leave the core
     * HALTING, which no later HALT continues. */
#if LKL_TARGET_RAM_DONATION
    if (lkl_ld32(&lkl_keep.host_up) && lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING) {
        ps5_ram_balloon_quiesce_begin();
        if (ps5_ram_balloon_lent_count() != 0) {
            TEARDOWN_BUSY("gpu-balloon", ps5_ram_balloon_lent_count(), 0);
            return LKL_EBUSY;
        }
    }
#elif LKL_CORE_TEST
    if (lkl_ld32(&lkl_keep.host_up) && lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING) {
        const lkl_u32 lent = lkl_dev_balloon_test_quiesce();

        if (lent != 0) {
            TEARDOWN_BUSY("gpu-balloon", lent, 0);
            return LKL_EBUSY;
        }
    }
#endif
    if (!lkl_state_cas(LKL_STATE_RUNNING, LKL_STATE_HALTING))
        return LKL_EBUSY;
    lkl_core_ctl_lease_arm(0);          /* the hooks point into this blob: gone before Linux is stopped */
    if (lkl_vec_fast_quiesce(timeout_ms ? timeout_ms : 10000) != 0) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return LKL_EBUSY;              /* a fast attempt owns Linux data */
    }
#if LKL_TARGET_PF
    /* Stop PF's native threads before Linux quiesces; retain their host-heap
     * banks until teardown has drained all producers. */
    if (lkl_pf_quiesce() != 0) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return LKL_EBUSY;
    }
#endif
#if LKL_CORE_TEST
    lkl_irq_lease_check_enable(0);      /* teardown legitimately runs Linux-adjacent code without the lease; the counters keep their values */
    lkl_sched_stale_check_enable(0);
#endif
    if (lkl_ld32(&lkl_keep.proc_up))
        lkl_proc_wake_waiters();      /* WAIT sleepers re-check state and leave */
    /*
     * A process-capable kernel still has endpoint and kernel threads after
     * PID 1 exits, even if the proc layer reports no live processes. Linux
     * threads_cleanup() frees their scheduling semaphores while those native
     * threads can still be waiting on them. Never call lkl_sys_halt() on
     * this path: unmount under the launcher if it is present, quiesce Linux,
     * then wake and drain the endpoints as for a DEAD core. A bare K1 boot
     * (no proc layer or endpoints) can use Linux's normal halt.
     */
    linux_halt = lkl_ld32(&lkl_keep.proc_up) == 0;
    if (start_ns && timeout_ms && !teardown_left(start_ns, timeout_ms)) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return LKL_EBUSY;
    }
    if (linux_halt && lkl_ld32(&lkl_keep.net_up)) {
        lkl_u32 net_timeout_ms = timeout_ms ? timeout_ms : 10000;

        lkl_net_stats(&net_saved);
        net_saved_valid = 1;
#if LKL_TARGET_USBIP
        while (lkl_usbip_fini() != 0) {     /* before the net layer it uses */
            if (!teardown_left(start_ns, net_timeout_ms)) {
                lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
                return LKL_EBUSY;
            }
            lki->pause_sbt("lklusb", SBT_10MS, 0, 0);
        }
#endif
        while (lkl_ld32(&lkl_keep.net_up)) {
            if (lkl_net_halt_prepare() == 0) {
                lkl_st32(&lkl_keep.net_up, 0);
                break;
            }
            if (!teardown_left(start_ns, net_timeout_ms)) {
                lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
                return LKL_EBUSY; /* Linux's HALT would free the in-flight buffers */
            }
            lki->pause_sbt("lklnet", SBT_10MS, 0, 0);
        }
    }
    e = halt_body_bounded(td, (void *)(unsigned long)linux_halt,
                          start_ns && timeout_ms ? teardown_left(start_ns, timeout_ms) : timeout_ms);
    if (e == LKL_EOWNERDEAD) {
        /* The body may be stuck in a native wait: never drain its resources
         * while it still runs. A subsequent DEAD HALT retries the drain. */
        return e;
    }
    if (e != 0) {
        /* LKL refused to halt: its state is unknown, so declare DEAD; a later HALT/RESET drains. */
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return e;
    }
    if (start_ns && timeout_ms && !teardown_left(start_ns, timeout_ms)) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return LKL_EBUSY;
    }
    if (linux_halt)
        lkl_cleanup();
    else {
        /* Linux keeps running here (it is not halted): stop it BEFORE any host thread that carries a Linux task is unwound, or a still-running
         * Linux thread walks timer/wait entries that live on the freed stacks of the unwound ones. */
        lkl_u32 left = start_ns && timeout_ms ?
            teardown_left(start_ns, timeout_ms) : LKL_QUIESCE_TIMEOUT_MS;

        if (!left) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
            return LKL_EBUSY;
        }
        e = lkl_core_linux_quiesce(td, left < LKL_QUIESCE_TIMEOUT_MS ?
                                    left : LKL_QUIESCE_TIMEOUT_MS);
        if (e) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);   /* a thread is stuck inside Linux; later DEAD HALT retries the drain */
            return e;
        }
    }
    /* Endpoint threads still asleep inside an LKL entry (PID 1 and friends) and parked kthreads would never
     * wake, and proc_fini would stay busy forever.  Wake them exactly like DEAD does (the same drain RESET uses after DEAD; the
     * proc layer keys on lkl_host_is_dead()); the core state stays HALTING -> HALTED, this is not a failure. */
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    if (start_ns && timeout_ms) {
        lkl_u64 elapsed_ms = (lkl_core_host_ops.time() - start_ns) / 1000000ull;

        if (elapsed_ms >= timeout_ms) {
            lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
            return LKL_EBUSY;
        }
        timeout_ms -= (lkl_u32)elapsed_ms;
    }
    e = lkl_core_teardown(timeout_ms);
    lkl_core_emit_halt_events(0, e, linux_halt, net_saved_valid ? &net_saved : (const struct lkl_net_stats *)0);
    net_saved_valid = 0;
    if (e) {
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
        return e;
    }
    lkl_state_cas(LKL_STATE_HALTING, LKL_STATE_HALTED);
    return 0;
}

/*
 * HALT while a BOOT is in progress (state BOOTING, claim taken, host up): a boot that never finishes (an attach deadlock, a host op that never
 * returns) used to leave halt/reset EBUSY and kldunload busy, clearable only by restarting the machine.  The boot never reached RUNNING, so there are no
 * processes to stop and nothing to quiesce: the core is declared DEAD, which wakes and unwinds every thread sleeping in Linux or in a host op, including the
 * thread that issued BOOT (it returns LKL_EOWNERDEAD and leaves the drain to us, see early_teardown); then the same DEAD drain HALT/RESET take after a fault.
 * Bounded: wakeups are event-driven and the drain waits at most timeout_ms (EBUSY = retry, as for DEAD).  Without the host (BOOT still copying/validating
 * its arguments) nothing can block: EBUSY.
 */
int lkl_core_halt_boot(lkl_u32 timeout_ms)
{
    int e;

    if (!lkl_ld32(&lkl_keep.host_up))
        return LKL_EBUSY;
    lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
    e = lkl_core_teardown(timeout_ms);
    lkl_core_emit_halt_events(0, e, 0, net_saved_valid ? &net_saved : (const struct lkl_net_stats *)0);
    net_saved_valid = 0;
    return e;
}

/* ------------------------------------------------------------------ *
 * LOG_READ
 * ------------------------------------------------------------------ */
int lkl_core_log_read(void *arg, unsigned cf)
{
    struct lkl_ctl_log_read_args a;
    char log_chunk[LOG_CHUNK];
    lkl_u64 cursor;
    lkl_u32 have, total = 0, lost_total = 0;
    int e;

    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(a))
        return LKL_EINVAL;
    e = c_in_buf(cf, &a, arg, sizeof(a));
    if (e)
        return e;
    if (a.flags & ~LKL_LOG_READ_PF)
        return LKL_EINVAL;
#if !LKL_TARGET_PF
    if (a.flags & LKL_LOG_READ_PF)
        return LKL_EINVAL;
#endif
    if (a.buf_len != 0 && a.buf_len < LOG_CHUNK)
        return LKL_EINVAL;     /* a drain chunk is one 512-byte block of whole entries */
    if (a.buf_len && !a.buf)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    cursor = a.cursor;
    while (a.buf_len - total >= LOG_CHUNK) {
        lkl_u32 lost = 0, nbytes;

#if LKL_TARGET_PF
        nbytes = a.flags & LKL_LOG_READ_PF ?
            lkl_host_pf_log_read(&cursor, log_chunk, LOG_CHUNK, &lost) :
            lkl_host_log_read(&cursor, log_chunk, LOG_CHUNK, &lost);
#else
        nbytes = lkl_host_log_read(&cursor, log_chunk, LOG_CHUNK, &lost);
#endif
        lost_total = lost > 0xffffffffu - lost_total ? 0xffffffffu : lost_total + lost;
        if (nbytes == 0)
            break;
        e = c_out_buf(cf, log_chunk, (lkl_u8 *)a.buf + total, nbytes);
        if (e)
            break;
        total += nbytes;
    }
    if (e)
        return e;
    a.cursor = cursor;
    a.out_len = total;
    a.out_lost_bytes = lost_total;
    return c_out_buf(cf, &a, arg, sizeof(a));
}

/* ------------------------------------------------------------------ *
 * K2: init (PID 1) at BOOT, SPAWN, WAIT, SNAPSHOT
 * ------------------------------------------------------------------ */
#define SNAP_TASKS_MAX  64

struct proc_ctx {
    unsigned cf;
    union {
        struct lkl_ctl_spawn_args sp;
        struct lkl_ctl_wait_args wa;
    } u;
};

static int spawn_body(void *p)
{
    struct proc_ctx *c = p;

    return lkl_proc_spawn(c->cf, &c->u.sp);
}

static int wait_body(void *p)
{
    struct proc_ctx *c = p;

    return lkl_proc_wait(c->cf, &c->u.wa);
}

static int proc_ready(void)
{
    return lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING && lkl_ld32(&lkl_keep.proc_up);
}

int lkl_core_spawn(void *td, void *arg, unsigned cf)
{
    struct proc_ctx c;
    lkl_u32 have;
    int e;

    if (!proc_ready())
        return LKL_ENXIO;
    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(c.u.sp))
        return LKL_EINVAL;
    c.cf = cf;
    e = c_in_buf(cf, &c.u.sp, arg, sizeof(c.u.sp));
    if (e)
        return e;
    e = lkl_core_guarded(td, spawn_body, &c);
    if (e)
        return e;
    return c_out_buf(cf, &c.u.sp, arg, sizeof(c.u.sp));
}

int lkl_core_wait(void *td, void *arg, unsigned cf)
{
    struct proc_ctx c;
    lkl_u32 have;
    int e;

    if (!proc_ready())
        return LKL_ENXIO;
    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(c.u.wa))
        return LKL_EINVAL;
    c.cf = cf;
    e = c_in_buf(cf, &c.u.wa, arg, sizeof(c.u.wa));
    if (e)
        return e;
    e = lkl_core_guarded(td, wait_body, &c);
    if (e)
        return e;
    return c_out_buf(cf, &c.u.wa, arg, sizeof(c.u.wa));
}

struct snap_ctx {
    struct lkl_snap_core core;
    struct {
        struct lkl_snap_tasks h;
        struct lkl_snap_task e[SNAP_TASKS_MAX];
    } tasks;
    lkl_u32 max, total;
};
static struct snap_ctx snap;                    /* .bss, serialised by snap_lock */
static volatile lkl_u32 snap_lock;

static int snap_core_body(void *p)
{
    (void)p;
    lkl_proc_snapshot_core(&snap.core);
    snap.core.guest_clock_origin_ns = lkl_guest_clock_origin_ns();
    return 0;
}

static int snap_tasks_body(void *p)
{
    (void)p;
    snap.total = lkl_proc_snapshot_tasks(snap.tasks.e, snap.max);
    return 0;
}

int lkl_core_snapshot(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_snapshot_args a;
    lkl_u32 have, n = 0, st = lkl_ld32(&lkl_keep.state);
    int e, live;

    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(a))
        return LKL_EINVAL;
    e = c_in_buf(cf, &a, arg, sizeof(a));
    if (e)
        return e;
    if (a.kind != LKL_SNAP_CORE && a.kind != LKL_SNAP_TASKS && a.kind != LKL_SNAP_NET && a.kind != LKL_SNAP_LEASE &&
        a.kind != LKL_SNAP_BUILD && a.kind != LKL_SNAP_PERF && a.kind != LKL_SNAP_CPU_ACCT && a.kind != LKL_SNAP_EXT_USER &&
        a.kind != LKL_SNAP_IRQ_TIMER && a.kind != LKL_SNAP_CENSUS && a.kind != LKL_SNAP_TRACE && a.kind != LKL_SNAP_USBIP)
        return LKL_ENOSYS;
    if (a.buf_len && !a.buf)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (a.kind == LKL_SNAP_BUILD) {
        /* The blob's own identity from its header (the packer fills build_id): no Linux call, any state. */
        struct lkl_snap_build sb;
        lkl_u32 i;

        lkl_zero(&sb, sizeof(sb));
        sb.size = sizeof(sb);
        sb.version = LKL_SNAP_BUILD_VERSION;
        sb.state = st;
        for (i = 0; i < 4; i++)
            sb.build_id[i] = lkl_blob_header.build_id[i];
        sb.blob_flags = lkl_blob_header.flags;
        sb.core_abi_version = lkl_blob_header.version;
        sb.kimports_version = lkl_blob_header.kimports_version;
        sb.kabi_version = lkl_blob_header.kabi_version;
        n = a.buf_len < sizeof(sb) ? a.buf_len : (lkl_u32)sizeof(sb);
        e = c_out_buf(cf, &sb, a.buf, n);
        a.out_len = sizeof(sb);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (a.kind == LKL_SNAP_USBIP) {
        /* Counters only (no Linux call): readable in any state, zeros while USB/IP is not built or not started. */
        struct lkl_snap_usbip su;

        lkl_zero(&su, sizeof(su));
#if LKL_TARGET_USBIP
        lkl_usbip_snapshot(&su);
#endif
        su.size = sizeof(su);
        su.version = LKL_SNAP_USBIP_VERSION;
        su.state = st;
        n = a.buf_len < sizeof(su) ? a.buf_len : (lkl_u32)sizeof(su);
        e = c_out_buf(cf, &su, a.buf, n);
        a.out_len = sizeof(su);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (a.kind == LKL_SNAP_NET) {
        /* Counters only (no Linux call): readable in any state, zeros while the net layer is down. */
        struct lkl_snap_net sn;
        struct lkl_net_stats ns;

        lkl_zero(&sn, sizeof(sn));
        lkl_zero(&ns, sizeof(ns));
        if (lkl_ld32(&lkl_keep.net_up))
            lkl_net_stats(&ns);
        sn.size = sizeof(sn);
        sn.version = 1;
        sn.state = st;
        sn.created = ns.created; sn.accepted = ns.accepted; sn.closed = ns.closed;
        sn.sent_bytes = ns.sent_bytes; sn.received_bytes = ns.received_bytes;
        sn.calls = ns.calls; sn.errors = ns.errors; sn.readiness_wakeups = ns.irq_raises;
        sn.sockets_live = ns.sockets_live; sn.upcalls_armed = ns.upcalls_armed;
        n = a.buf_len < sizeof(sn) ? a.buf_len : (lkl_u32)sizeof(sn);
        e = c_out_buf(cf, &sn, a.buf, n);
        a.out_len = sizeof(sn);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (!lkl_cas32(&snap_lock, 0, 1))
        return LKL_EBUSY;
    if (a.kind == LKL_SNAP_TRACE) {
        /* Header + events with seq >= reserved[0] (0 = oldest kept) that fit in the buffer; reserved[0] out = next seq, reserved[1] out =
         * events lost before the first returned.  Counters/ring only: any state, empty when BOOT had no LKL_BOOT_F_TRACE. */
        static struct lkl_trace_event tchunk[64];
        struct lkl_snap_trace th;
        lkl_u64 cursor = a.reserved[0], lost = 0, chunk_lost = 0;
        lkl_u32 max = a.buf_len > sizeof(th) ? (a.buf_len - (lkl_u32)sizeof(th)) / (lkl_u32)sizeof(struct lkl_trace_event) : 0, cnt = 0;

        lkl_zero(&th, sizeof(th));
        e = 0;
        lkl_zero(tchunk, sizeof(tchunk));
        if (a.buf_len < sizeof(th))
            e = LKL_EINVAL;
        {   /* header fields of the ring as it is now (cursor/lost are recomputed by the real reads below) */
            lkl_u64 c0 = cursor, l0 = 0;

            (void)lkl_vec_trace_read(cursor, tchunk, 0, &c0, &l0, &th);
        }
        while (!e && cnt < max) {
            lkl_u32 want = max - cnt < 64 ? max - cnt : 64, got;

            got = lkl_vec_trace_read(cursor, tchunk, want, &cursor, &chunk_lost, &th);
            lost += chunk_lost;
            if (got)
                e = c_out_buf(cf, tchunk, (char *)a.buf + sizeof(th) + (lkl_u64)cnt * sizeof(struct lkl_trace_event),
                              got * (lkl_u32)sizeof(struct lkl_trace_event));
            cnt += got;
            if (got < want)
                break;
        }
        if (!e) {
            th.size = sizeof(th);
            th.version = LKL_SNAP_TRACE_VERSION;
            th.state = lkl_ld32(&lkl_keep.state);
            th.count = cnt;
            e = c_out_buf(cf, &th, a.buf, (lkl_u32)sizeof(th));
            a.out_len = (lkl_u32)sizeof(th) + cnt * (lkl_u32)sizeof(struct lkl_trace_event);
            a.reserved[0] = cursor;
            a.reserved[1] = lost;
        }
        lkl_st32(&snap_lock, 0);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (a.kind == LKL_SNAP_PERF) {
        /* Counters only (TSC phase sums/histograms of the vec entries): readable in any state, zeros while BOOT had no PERF flag. */
        static struct lkl_snap_perf sp;

        lkl_zero(&sp, sizeof(sp));
        lkl_vec_perf_get(&sp);
        sp.size = sizeof(sp);
        sp.version = LKL_SNAP_PERF_VERSION;
        sp.state = lkl_ld32(&lkl_keep.state);
        n = a.buf_len < sizeof(sp) ? a.buf_len : (lkl_u32)sizeof(sp);
        e = c_out_buf(cf, &sp, a.buf, n);
        a.out_len = sizeof(sp);
        lkl_st32(&snap_lock, 0);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (a.kind == LKL_SNAP_CPU_ACCT || a.kind == LKL_SNAP_EXT_USER || a.kind == LKL_SNAP_IRQ_TIMER) {
        /* Kernel counters: lock-free guarded reads only while RUNNING; return
         * zeros in every other state without entering a stopped kernel. */
        static union {
            struct lkl_snap_cpu_acct acct;
            struct lkl_snap_ext_user ext;
            struct lkl_snap_irq_timer irqs;
        } so;
        const lkl_u32 len = a.kind == LKL_SNAP_CPU_ACCT ? (lkl_u32)sizeof(so.acct) :
                            a.kind == LKL_SNAP_EXT_USER ? (lkl_u32)sizeof(so.ext) : (lkl_u32)sizeof(so.irqs);
        int (*fill)(void *) = a.kind == LKL_SNAP_CPU_ACCT ? lkl_core_snap_cpu_acct_fill :
                              a.kind == LKL_SNAP_EXT_USER ? lkl_core_snap_ext_user_fill : lkl_core_snap_irq_timer_fill;

        lkl_zero(&so, sizeof(so));
        e = 0;
        if (st == LKL_STATE_RUNNING)
            e = lkl_core_guarded(td, fill, &so);
        if (!e) {
            /* size/version/state share the leading words of all three structs */
            so.acct.size = len;
            so.acct.version = a.kind == LKL_SNAP_CPU_ACCT ? LKL_SNAP_CPU_ACCT_VERSION :
                              a.kind == LKL_SNAP_EXT_USER ? LKL_SNAP_EXT_USER_VERSION : LKL_SNAP_IRQ_TIMER_VERSION;
            so.acct.state = lkl_ld32(&lkl_keep.state);
            n = a.buf_len < len ? a.buf_len : len;
            e = c_out_buf(cf, &so, a.buf, n);
            a.out_len = len;
        }
        lkl_st32(&snap_lock, 0);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (a.kind == LKL_SNAP_CENSUS) {
        /* The kernel's guest-task census.  out_len is the full size; what fits is copied (the controller re-calls with a larger
         * buffer).  Zero tasks unless RUNNING or BOOTING.  LKL_EBUSY: the lease is busy, retry. */
        struct lkl_snap_census h;
        const struct lkl_snap_census_task *tasks = (const void *)0;
        lkl_u32 count = 0, fit;
        lkl_u64 scanned = 0, overflow = 0, base = 0;
        lkl_u32 valid = 0;

        /* During BOOTING, the census is useful for a stuck guest, but PREPARE
         * has only initialized the host: no kernel helper is safe before lkl_init. */
        if (st == LKL_STATE_RUNNING || (st == LKL_STATE_BOOTING && lkl_ld32(&lkl_keep.guest_init_ready) && lkl_ld32(&lkl_keep.host_up))) {
            e = lkl_core_snap_census_run(td);
            if (!e)
                tasks = lkl_core_snap_census_tasks(&count, &scanned, &overflow, &base, &valid);
        }
        if (!e && a.buf_len < sizeof(h))
            e = LKL_EINVAL;
        if (!e) {
            fit = (a.buf_len - (lkl_u32)sizeof(h)) / (lkl_u32)sizeof(struct lkl_snap_census_task);
            lkl_zero(&h, sizeof(h));
            h.size = sizeof(h);
            h.version = LKL_SNAP_CENSUS_VERSION;
            h.state = lkl_ld32(&lkl_keep.state);
            h.entry_size = sizeof(struct lkl_snap_census_task);
            h.scanned = scanned; h.overflow = overflow; h.sleep_base = base; h.valid = valid;
            h.count = count < fit ? count : fit;
            e = c_out_buf(cf, &h, a.buf, sizeof(h));
            if (!e && h.count)
                e = c_out_buf(cf, tasks, (char *)a.buf + sizeof(h), h.count * (lkl_u32)sizeof(struct lkl_snap_census_task));
            a.out_len = (lkl_u32)sizeof(h) + count * (lkl_u32)sizeof(struct lkl_snap_census_task);
        }
        lkl_st32(&snap_lock, 0);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    if (a.kind == LKL_SNAP_LEASE) {
        /* Hold histogram + live holder come from the LKL kernel (lock-free reads, in a guarded entry, only while it runs);
         * the knob/sampler counters are the core's own and readable in any state. */
#if LKL_SMP
        static struct lkl_snap_lease_with_bind sl_full;
        struct lkl_snap_lease *sl = &sl_full.lease;

        lkl_zero(&sl_full, sizeof(sl_full));
#else
        static struct lkl_snap_lease sl_up;
        struct lkl_snap_lease *sl = &sl_up;

        lkl_zero(sl, sizeof(*sl));
#endif
        if (a.reserved[0] & LKL_SNAPF_LEASE_CPUS) {
#if LKL_SMP
            sl->size = (a.reserved[0] & LKL_SNAPF_LEASE_EXT_CPUS) ?
                sizeof(sl_full) : __builtin_offsetof(struct lkl_snap_lease_with_bind, cpus_ext);
#else
            sl->size = __builtin_offsetof(struct lkl_snap_lease, cpu_acct);
#endif
            sl->version = LKL_SNAP_LEASE_VERSION;
        } else {
            sl->size = __builtin_offsetof(struct lkl_snap_lease, ncpus);
            sl->version = 2;
        }
        e = 0;
        /* A stuck BOOT still exposes the live holder after lkl_init; PREPARE
         * alone has host_up but no lkl_ops or kernel accounting state. */
        if (st == LKL_STATE_RUNNING || (st == LKL_STATE_BOOTING && lkl_ld32(&lkl_keep.guest_init_ready) && lkl_ld32(&lkl_keep.host_up)))
            e = lkl_core_guarded(td, lkl_core_lease_fill, sl);
        if (!e) {
            sl->state = lkl_ld32(&lkl_keep.state);
            lkl_core_lease_counters(sl);
            n = a.buf_len < sl->size ? a.buf_len : sl->size;
#if LKL_SMP
            e = c_out_buf(cf, &sl_full, a.buf, n);
#else
            e = c_out_buf(cf, sl, a.buf, n);
#endif
            a.out_len = sl->size;
        }
        lkl_st32(&snap_lock, 0);
        if (e)
            return e;
        return c_out_buf(cf, &a, arg, sizeof(a));
    }
    /* Query the Linux side only while it runs; DEAD/HALTED/BOOTING report zeros (never call into a dead LKL). */
    live = st == LKL_STATE_RUNNING && lkl_ld32(&lkl_keep.proc_up);
    if (a.kind == LKL_SNAP_CORE) {
        lkl_zero(&snap.core, sizeof(snap.core));
        if (live)
            e = lkl_core_guarded(td, snap_core_body, (void *)0);
        if (!e && lkl_ld32(&lkl_keep.host_up)) {
            /* Host-layer counters do not need the Linux side: a bare BOOT (no proc layer) reports them too. */
            struct lkl_host_ram_stats rs;

            lkl_host_ram_stats(&rs);
            snap.core.ram_alloc_ns = rs.alloc_ns; snap.core.ram_alloc_max_ns = rs.max_ns;
            snap.core.ram_alloc_calls = rs.calls; snap.core.ram_alloc_slow = rs.slow;
            {
                struct lkl_host_stats hs;

                lkl_host_stats(&hs);
                snap.core.host_nkthread = hs.nkthread; snap.core.host_nparked = hs.nparked; snap.core.host_nwaiters = hs.nwaiters;
                snap.core.host_entries_open = lkl_host_entries_open();
                if ((a.reserved[0] & LKL_SNAPF_THREADS) ||
                    (st != LKL_STATE_RUNNING && (hs.nparked != 0 || hs.nkthread > 1 || snap.core.host_entries_open != 0))) {
                    static const char hdr[] = "thr-dump begin\n";

                    lkl_host_log_write(hdr, (int)sizeof(hdr) - 1);
                    lkl_host_threads_dump(lkl_blob_header.relocated_base);      /* asked for, or a stuck teardown: name every thread in the ring */
                    lkl_net_dump();                                             /* the socket bridge's stall counters (self-guards when the net layer is down) */
                }
            }
        }
        if (!e) {
            snap.core.boot_flags = bargs.flags;                    /* readback: which flags this BOOT was accepted with */
            snap.core.host_one_cpu_plus1 = (bargs.flags & LKL_BOOT_F_ONE_HOST_CPU) ? (lkl_u64)bargs.one_host_cpu + 1 : 0;
            snap.core.fast_enabled = (lkl_u64)lkl_vec_fast_enabled();
            snap.core.fast_ident_enabled = (lkl_u64)lkl_vec_fastident_enabled();
            snap.core.size = sizeof(snap.core);
            snap.core.version = 1;
            snap.core.state = lkl_ld32(&lkl_keep.state);
            n = a.buf_len < sizeof(snap.core) ? a.buf_len : (lkl_u32)sizeof(snap.core);
            e = c_out_buf(cf, &snap.core, a.buf, n);
            a.out_len = sizeof(snap.core);
        }
    } else {
        lkl_u32 cap = a.buf_len >= sizeof(snap.tasks.h)
            ? (a.buf_len - (lkl_u32)sizeof(snap.tasks.h)) / (lkl_u32)sizeof(struct lkl_snap_task) : 0;

        lkl_zero(&snap.tasks.h, sizeof(snap.tasks.h));
        snap.max = cap < SNAP_TASKS_MAX ? cap : SNAP_TASKS_MAX;
        snap.total = 0;
        if (live)
            e = lkl_core_guarded(td, snap_tasks_body, (void *)0);
        if (!e && a.buf_len < sizeof(snap.tasks.h))
            e = LKL_EINVAL;
        if (!e) {
            lkl_u32 count = snap.total < snap.max ? snap.total : snap.max;

            snap.tasks.h.size = sizeof(snap.tasks.h);
            snap.tasks.h.version = 2;
            snap.tasks.h.count = count;
            snap.tasks.h.total = snap.total;
            snap.tasks.h.entry_size = sizeof(struct lkl_snap_task);
            n = (lkl_u32)sizeof(snap.tasks.h) + count * (lkl_u32)sizeof(struct lkl_snap_task);
            e = c_out_buf(cf, &snap.tasks, a.buf, n);
            a.out_len = n;
        }
    }
    lkl_st32(&snap_lock, 0);
    if (e)
        return e;
    return c_out_buf(cf, &a, arg, sizeof(a));
}

/* ------------------------------------------------------------------ *
 * CONSOLE (stdio relay, core/console) and FRAME_READ (scanout, core/frame)
 * ------------------------------------------------------------------ */
int lkl_core_console(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_console_args a;
    lkl_u32 have;
    int e, oe;

    (void)td;
    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(a))
        return LKL_EINVAL;
    e = c_in_buf(cf, &a, arg, sizeof(a));
    if (e)
        return e;
    e = lkl_console_op(cf, &a);          /* ENXIO when the rings are not up; the rings outlive HALT until teardown */
    oe = c_out_buf(cf, &a, arg, sizeof(a));
    return e ? e : oe;
}

int lkl_core_bridge(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_bridge_args a;
    lkl_u32 have;
    int e, oe;

    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(a))
        return LKL_EINVAL;
    e = c_in_buf(cf, &a, arg, sizeof(a));
    if (e)
        return e;
    if (a.action == LKL_BRIDGE_A_DISPLAY) {
        e = lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING ? lkl_dev_gpu_display(a.display_connected != 0, a.display_w, a.display_h) : LKL_ENXIO;
    } else if (a.action == LKL_BRIDGE_A_INPUT) {
        struct lkl_input_event ev[LKL_INPUT_BATCH_MAX + 1];
        lkl_u32 k;

        if (a.input_n == 0 || a.input_n > LKL_INPUT_BATCH_MAX || lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING) {
            e = a.input_n == 0 || a.input_n > LKL_INPUT_BATCH_MAX ? LKL_EINVAL : LKL_ENXIO;
        } else {
            for (k = 0; k < a.input_n; k++)
                ev[k] = a.input[k];
            ev[k].type = 0;             /* EV_SYN */
            ev[k].code = 0;             /* SYN_REPORT */
            ev[k].value = 0;
            e = lkl_dev_input_post(a.input_kind, ev, a.input_n + 1);
        }
    } else if (a.action == LKL_BRIDGE_A_PAD_PRESENT) {
        if (a.input_n > 1)
            e = LKL_EINVAL;
        else
            e = lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING ? lkl_dev_pad_present(a.input_kind, a.input_n, a.pad_name) : LKL_ENXIO;
    } else if (a.action == LKL_BRIDGE_A_PAD_RUMBLE) {
        e = lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING ? lkl_dev_pad_rumble(a.rumble) : LKL_ENXIO;
    } else if (a.action == LKL_BRIDGE_A_PAD_DS4_RUMBLE) {
        if (!lkl_input_is_gamepad(a.input_kind))
            e = LKL_EINVAL;
        else if (ps5_bthid_ds4_rumble == NULL)
            e = LKL_ENXIO;
        else
            e = ps5_bthid_ds4_rumble(a.input_kind == LKL_INPUT_GAMEPAD ? 0 : a.input_kind - LKL_INPUT_GAMEPAD_2 + 1,
                                     (lkl_u64)a.ds4.addr_hi << 32 | a.ds4.addr_lo, a.ds4.strong, a.ds4.weak);
    } else {
        e = lkl_bridge_ctl(td, &a);      /* ENXIO before BOOT is the dispatcher's; stats are filled whatever the result */
    }
    lkl_dev_gpu_stats(&a.stats.gpu);
    lkl_dev_snd_stats(&a.stats.snd);
    a.gpu_handshake_refused = lkl_dev_gpu_handshake_refused();
    oe = c_out_buf(cf, &a, arg, sizeof(a));
    return e ? e : oe;
}

struct frame_ctx {
    unsigned cf;
    struct lkl_ctl_frame_read_args a;
};

static int frame_body(void *p)
{
    struct frame_ctx *c = p;

    return lkl_frame_read(c->cf, &c->a);
}

int lkl_core_frame_read(void *td, void *arg, unsigned cf)
{
    struct frame_ctx c;
    lkl_u32 have;
    int e, oe;

    if (!proc_ready())
        return LKL_ENXIO;
    e = c_in_buf(cf, &have, arg, sizeof(have));
    if (e)
        return e;
    if (have < sizeof(c.a))
        return LKL_EINVAL;
    c.cf = cf;
    e = c_in_buf(cf, &c.a, arg, sizeof(c.a));
    if (e)
        return e;
    e = lkl_core_guarded(td, frame_body, &c);   /* issues Linux syscalls as the bound launcher */
    oe = c_out_buf(cf, &c.a, arg, sizeof(c.a));  /* out fields are valid for ENOSPC/EAGAIN too */
    return e ? e : oe;
}
