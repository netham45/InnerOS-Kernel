/*
 * test_k1.c - K1 test-only ops (LKL_CORE_TEST=1; default builds do not contain
 * this file's code and answer the range with EINVAL).
 *
 *   LKL_CTL_TEST_VFS    mount vda (ext4, ro) at /root and vdb (ext4, rw) at
 *                       /scratch through LKL syscalls issued by the calling
 *                       thread on a private big stack, then stat+read or
 *                       write+fsync+readback.  Real LKL, real devices.
 *   LKL_CTL_TEST_FAULT  fail inside LKL's entry context: lkl_bug, a NULL store,
 *                       a non-canonical load (#GP).  The fault pad / panic op
 *                       must land the core in DEAD and unwind us.
 *   LKL_CTL_TEST_STACK  stack watermarks (LKL kthreads; the private stack the
 *                       syscalls ran on).
 *   LKL_CTL_TEST_HOSTOPS host-layer self test (HostOps).
 */
#include "lkl_keep.h"
#if LKL_CORE_TEST
#include "lkl_core_test_abi.h"
#include "lkl_host.h"
#include "lkl_lease.h"
#include "ext_task_if.h"
#include "lkl_proc.h"
#include "lkl_host_selftest.h"
#include "lkl_net_selftest.h"
#include "lkl_mm_selftest.h"
#include "lkl_mm.h"
#include "lkl_prof.h"

/* asm-generic syscall numbers (LKL x86_64 uses them; stable ABI). */
#define NR_mknodat   33
#define NR_mkdirat   34
#define NR_mount     40
#define NR_openat    56
#define NR_close     57
#define NR_lseek     62
#define NR_read      63
#define NR_write     64
#define NR_fsync     82
#define NR_fstat     80
#define NR_umount2   39
#define NR_sync      81
#define AT_FDCWD_    (-100L)
#define MS_RDONLY_   1L
#define O_RDONLY_    0L
#define O_RDWR_      2L
#define O_CREAT_     0x40L
#define O_TRUNC_     0x200L
#define S_IFBLK_     0060000L

extern long lkl_syscall(long no, long *params);
extern void lkl_bug(const char *fmt, ...);

static long sys(long no, long a, long b, long c, long d, long e, long f)
{
    long p[6] = { a, b, c, d, e, f };

    return lkl_syscall(no, p);
}
#define S1(no, a)                 sys(no, (long)(a), 0, 0, 0, 0, 0)
#define S2(no, a, b)              sys(no, (long)(a), (long)(b), 0, 0, 0, 0)
#define S3(no, a, b, c)           sys(no, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define S4(no, a, b, c, d)        sys(no, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define S5(no, a, b, c, d, e)     sys(no, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)

static char zero_page[4096];
static int root_mounted, scratch_mounted, sysfs_mounted;

static long mkdir_(const char *p)
{
    long r = S3(NR_mkdirat, AT_FDCWD_, p, 0700);

    return r == -17 ? 0 : r;        /* EEXIST */
}

/* "/sysfs/devices/virtio-mmio-cmdline/virtio-mmio.N/virtioN/block/vd?/dev" -> dev number. */
static long disk_devnum(int id, unsigned *dev)
{
    char path[128], buf[16];
    const char *pre = "/sysfs/devices/virtio-mmio-cmdline/virtio-mmio.";
    int n = 0, i;
    long fd, r;
    unsigned major = 0, minor = 0;

    for (i = 0; pre[i]; i++) path[n++] = pre[i];
    path[n++] = (char)('0' + id);
    {
        const char *mid = "/virtio";
        for (i = 0; mid[i]; i++) path[n++] = mid[i];
    }
    path[n++] = (char)('0' + id);
    {
        const char *mid = "/block/vd";
        for (i = 0; mid[i]; i++) path[n++] = mid[i];
    }
    path[n++] = (char)('a' + id);
    {
        const char *tail = "/dev";
        for (i = 0; tail[i]; i++) path[n++] = tail[i];
    }
    path[n] = 0;
    fd = S3(NR_openat, AT_FDCWD_, path, O_RDONLY_);
    if (fd < 0)
        return fd;
    lkl_zero(buf, sizeof(buf));
    r = S3(NR_read, fd, buf, sizeof(buf) - 1);
    S1(NR_close, fd);
    if (r <= 0)
        return r < 0 ? r : -22;
    for (i = 0; buf[i] >= '0' && buf[i] <= '9'; i++) major = major * 10 + (unsigned)(buf[i] - '0');
    if (buf[i] != ':')
        return -22;
    for (i++; buf[i] >= '0' && buf[i] <= '9'; i++) minor = minor * 10 + (unsigned)(buf[i] - '0');
    /* new_encode_dev(): userspace dev_t */
    *dev = (minor & 0xff) | (major << 8) | ((minor & ~0xffu) << 12);
    return 0;
}

static long mount_disk(int id, const char *devnode, const char *dir, long flags)
{
    unsigned dev;
    long r;

    if (!sysfs_mounted) {
        r = mkdir_("/sysfs");
        if (r < 0) return r;
        r = S5(NR_mount, "none", "/sysfs", "sysfs", 0, zero_page);
        if (r < 0 && r != -16) return r;
        sysfs_mounted = 1;
    }
    r = disk_devnum(id, &dev);
    if (r < 0) return r;
    r = mkdir_("/dev");
    if (r < 0) return r;
    r = S4(NR_mknodat, AT_FDCWD_, devnode, S_IFBLK_ | 0600, dev);
    if (r < 0 && r != -17) return r;
    r = mkdir_(dir);
    if (r < 0) return r;
    return S5(NR_mount, devnode, dir, "ext4", flags, zero_page);
}

struct vfs_ctx {
    struct lkl_ctl_test_vfs_args *a;
    int rc;
};

static void fail(struct lkl_ctl_test_vfs_args *a, unsigned step, long r)
{
    a->out_step = step;
    a->out_linux_errno = (lkl_s32)(r < 0 ? -r : 22);
}

static int vfs_body(void *p)
{
    struct vfs_ctx *c = p;
    struct lkl_ctl_test_vfs_args *a = c->a;
    unsigned char st[160];
    long r, fd;
    lkl_u32 got = 0;

    a->out_step = 0;
    a->out_linux_errno = 0;
    a->out_bytes = 0;
    a->path[sizeof(a->path) - 1] = 0;
    if (a->mode == LKL_TEST_VFS_STAT_READ) {
        /* A live BOOT (--mount-root) has already mounted and entered the root (the launcher's namespace: BOOT's mounts are
         * /mnt/..., not /root/mnt/...): just open the path and report its real error (a missing file is ENOENT, not the EROFS of
         * a pointless mkdir on the read-only root).  Mount the disk ourselves only in the bare K1 flow (no processes). */
        fd = S3(NR_openat, AT_FDCWD_, a->path, O_RDONLY_);
        if (fd < 0 && !root_mounted && !lkl_ld32(&lkl_keep.proc_up)) {
            r = mount_disk(0, "/dev/vda", "/root", MS_RDONLY_);
            if (r < 0) { fail(a, 1, r); return 0; }
            root_mounted = 1;
            fd = S3(NR_openat, AT_FDCWD_, a->path, O_RDONLY_);
        }
        if (fd < 0) { fail(a, 2, fd); return 0; }
        lkl_zero(st, sizeof(st));
        r = S2(NR_fstat, fd, st);
        if (r < 0) { S1(NR_close, fd); fail(a, 3, r); return 0; }
        a->out_mode = *(lkl_u32 *)(st + 24);
        a->out_size = *(lkl_u64 *)(st + 48);
        while (got < sizeof(a->buffer)) {
            r = S3(NR_read, fd, a->buffer + got, sizeof(a->buffer) - got);
            if (r < 0) { S1(NR_close, fd); fail(a, 4, r); return 0; }
            if (r == 0) break;
            got += (lkl_u32)r;
        }
        a->out_bytes = got;
        r = S1(NR_close, fd);
        if (r < 0) { fail(a, 5, r); return 0; }
        return 0;
    }
    if (a->mode == LKL_TEST_VFS_SCRATCH_WRITE_FSYNC) {
        lkl_u32 want = a->in_len, done = 0;
        unsigned char back[4096];

        if (want > sizeof(a->buffer)) { fail(a, 1, -22); return 0; }
        if (!scratch_mounted) {
            r = mount_disk(1, "/dev/vdb", "/scratch", 0);
            if (r < 0) { fail(a, 1, r); return 0; }
            scratch_mounted = 1;
        }
        fd = S4(NR_openat, AT_FDCWD_, a->path, O_RDWR_ | O_CREAT_ | O_TRUNC_, 0600);
        if (fd < 0) { fail(a, 2, fd); return 0; }
        while (done < want) {
            r = S3(NR_write, fd, a->buffer + done, want - done);
            if (r <= 0) { S1(NR_close, fd); fail(a, 3, r < 0 ? r : -5); return 0; }
            done += (lkl_u32)r;
        }
        r = S1(NR_fsync, fd);
        if (r < 0) { S1(NR_close, fd); fail(a, 4, r); return 0; }
        r = S3(NR_lseek, fd, 0, 0);
        if (r < 0) { S1(NR_close, fd); fail(a, 5, r); return 0; }
        while (got < want) {
            r = S3(NR_read, fd, back + got, want - got);
            if (r < 0) { S1(NR_close, fd); fail(a, 6, r); return 0; }
            if (r == 0) break;
            got += (lkl_u32)r;
        }
        S1(NR_close, fd);
        if (got != want || !lkl_equal(back, a->buffer, want)) { fail(a, 6, -5); return 0; }
        lkl_copy(a->buffer, back, got);
        a->out_bytes = got;
        return 0;
    }
    fail(a, 1, -22);
    return 0;
}

/* Bare K1 mounts these filesystems itself, outside BOOT's rootfs_cfg.  A
 * reboot without unmounting may leave committed journal transactions awaiting
 * replay; e2fsck -fn deliberately skips replay and must see a clean image. */
long lkl_test_k1_shutdown_mounts(void)
{
    long r;

    if (!scratch_mounted && !root_mounted && !sysfs_mounted)
        return 0;
    r = S1(NR_sync, 0);
    if (r < 0)
        return r;
    if (scratch_mounted) {
        r = S2(NR_umount2, "/scratch", 0);
        if (r < 0)
            return r;
        scratch_mounted = 0;
    }
    if (root_mounted) {
        r = S2(NR_umount2, "/root", 0);
        if (r < 0)
            return r;
        root_mounted = 0;
    }
    if (sysfs_mounted) {
        r = S2(NR_umount2, "/sysfs", 0);
        if (r < 0)
            return r;
        sysfs_mounted = 0;
    }
    return 0;
}
/* With PID 1 up (proc_up), lkl_syscall() from a controller thread has no Linux task bound and returns -EPERM (external mode):
 * run the body under the launcher's binding, as HALT does.  No launcher (PID 1 gone) falls back to the plain path. */
static int vfs_entry(void *p)
{
    if (lkl_ld32(&lkl_keep.proc_up)) {
        int e = lkl_proc_launcher_run(vfs_body, p);
        if (e >= 0)
            return e;
    }
    return vfs_body(p);
}

static int op_vfs(void *td, void *arg, unsigned cf)
{
    static struct lkl_ctl_test_vfs_args a;         /* .bss: too big for the stack */
    struct vfs_ctx c;
    lkl_u32 have;
    int e;

    if (!lkl_ld32(&lkl_keep.host_up) || lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return LKL_ENXIO;
    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    c.a = &a; c.rc = 0;
    e = lkl_core_guarded(td, vfs_entry, &c);
    if (e) return e;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

/* ---- FAULT ---------------------------------------------------------------- */
static int fault_body(void *p)
{
    lkl_u32 kind = *(lkl_u32 *)p;
    static volatile unsigned long null_page = 16;

    /* K1 limitation: lkl_cpu_get is not an exported lkl.o entry point, so the fault is raised
     * on the calling thread inside its entry frame without holding the CPU lease. */
    switch (kind) {
    case LKL_TEST_FAULT_BUG:
        lkl_bug("core test: lkl_bug");
        break;
    case LKL_TEST_FAULT_NULL:
        *(volatile unsigned long *)null_page = 1;
        break;
    case LKL_TEST_FAULT_GP:
        __asm__ volatile("movabsq $0x8000000000000000, %%rax\n\tmovq (%%rax), %%rax" ::: "rax", "memory");
        break;
    }
    return 0;
}

static int op_fault(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_test_fault_args a;
    lkl_u32 have, kind;
    int e;

    if (!lkl_ld32(&lkl_keep.host_up) || lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return LKL_ENXIO;
    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    if (a.kind < LKL_TEST_FAULT_BUG || a.kind > LKL_TEST_FAULT_GP || a.flags)
        return LKL_EINVAL;
    kind = a.kind;
    e = lkl_core_guarded(td, fault_body, &kind);
    if (e != LKL_EOWNERDEAD)
        return e ? e : LKL_EINVAL;                  /* the fault did not kill LKL: containment failed */
    a.out_dead_reason = lkl_ld32(&lkl_keep.dead_reason);
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

/* ---- STACK ---------------------------------------------------------------- */
static int op_stack(void *arg, unsigned cf)
{
    struct lkl_ctl_test_stack_args a;
    lkl_u32 have;
    unsigned long bytes = 0, hw;
    int e;

    if (!lkl_ld32(&lkl_keep.host_up))
        return LKL_ENXIO;
    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    hw = lkl_host_stack_high_water(&bytes);
    if (hw == 0)
        return LKL_ENOSYS;                          /* not painting / nothing ran */
    a.high_water_bytes = hw;
    a.stack_bytes = bytes;
    {
        unsigned long gb = 0;

        a.entry_high_water_bytes = lkl_core_guard_stack_high_water(&gb);   /* private syscall stack: use, then size */
        a.entry_stack_bytes = gb;
    }
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

/* ---- LEASE ----------------------------------------------------------------- */
struct lease_hold { lkl_u32 ms; lkl_u32 word; lkl_u32 kind; };

extern unsigned long arch_local_save_flags(void);
extern void arch_local_irq_restore(unsigned long flags);

/* Spin WITH the lease for ms (the DEAD-vs-spinner matrix).  Ends by itself at the limit; a DEAD unwind ends it earlier by longjmp (the guarded
 * call then returns LKL_HOST_ENTRY_DEAD and this function never returns). */
static void lease_spin(struct lease_hold *h)
{
    lkl_u64 end = lkl_core_host_ops.time() + (lkl_u64)h->ms * 1000000ull;
    unsigned n = 0;

    if (h->kind == LKL_TEST_SPIN_INHIBIT)
        lkl_host_unwind_inhibit(1);
    if (h->kind == LKL_TEST_SPIN_CRITICAL)
        lkl_host_test_critical(1);
    for (;;) {
        if ((++n & 1023) == 0 && lkl_core_host_ops.time() >= end)
            break;
        if (h->kind != LKL_TEST_SPIN_PLAIN) {
            unsigned long f = arch_local_save_flags();

            arch_local_irq_restore(f);
        } else {
            __atomic_signal_fence(__ATOMIC_SEQ_CST);   /* compiler barrier (no inline assembly: the BSD interface inventory catalogs every asm) */
        }
    }
    if (h->kind == LKL_TEST_SPIN_CRITICAL)
        lkl_host_test_critical(0);
    if (h->kind == LKL_TEST_SPIN_INHIBIT)
        lkl_host_unwind_inhibit(-1);
}

static int lease_hold_body(void *p)
{
    struct lease_hold *h = p;

    if (lkl_cpu_get() < 0)
        return LKL_EBUSY;
    if (h->kind != LKL_TEST_SPIN_NONE)
        lease_spin(h);
    else
        (void)lkl_host_wait_ms_teardown(&h->word, 0, h->ms);     /* asleep WITH the lease: the wedge (nothing posts the word) */
    lkl_cpu_put();
    return 0;
}

static int op_lease(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_test_lease_args a;
    struct lease_hold h;
    lkl_u32 have;
    int e;

    if (!lkl_ld32(&lkl_keep.host_up) || lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return LKL_ENXIO;
    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    if (a.budget_ms)
        lkl_core_ctl_budget_set(a.budget_ms);
    if (a.spin_kind >= 256 && !a.hold_ms) {          /* test-lease 0 0 256+n: the next n native MAPs find the host out of pages (core/mm shortage path) */
        lkl_mm_test_shortage(a.spin_kind - 256);
        return 0;
    }
    if (!a.hold_ms)
        return 0;
    h.ms = a.hold_ms;
    h.word = 0;
    h.kind = a.spin_kind;
    return lkl_core_guarded(td, lease_hold_body, &h);
}

/* ---- PROCFAIL: forced native thread / process creation failures (core/proc proc_inject_hit) -------------------------------------------------- */
static int op_procfail(void *arg, unsigned cf)
{
    struct lkl_ctl_test_procfail_args a;
    lkl_u32 have, left = 0;
    int e;

    if (!lkl_ld32(&lkl_keep.host_up) || lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return LKL_ENXIO;
    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    if (a.step >= LKL_TEST_PROCFAIL_STEPS)
        return LKL_EINVAL;
    e = lkl_proc_test_procfail(a.step, a.count, &left, a.out_hits, LKL_TEST_PROCFAIL_STEPS);
    if (e) return e;
    a.out_left = left;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

/* ---- PROF: the lkl_prof event ring ------------------------------------------------------------------------------------------------------------ */
static int op_prof(void *arg, unsigned cf)
{
    static struct lkl_ctl_test_prof_args a;        /* .bss: too big for the stack */
    lkl_u32 have, i, n;
    unsigned long long total;
    int e;

    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    switch (a.cmd) {
    case LKL_TEST_PROF_START:
        __atomic_store_n(&lkl_prof_ring.on, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&lkl_prof_ring.idx, 0, __ATOMIC_SEQ_CST);
        for (i = 0; i < LKL_PROF_N; i++)
            lkl_prof_ring.rec[i].ev = 0;
        __atomic_store_n(&lkl_prof_ring.on, 1, __ATOMIC_SEQ_CST);
        break;
    case LKL_TEST_PROF_STOP:
        __atomic_store_n(&lkl_prof_ring.on, 0, __ATOMIC_SEQ_CST);
        break;
    case LKL_TEST_PROF_READ:
        if (a.count > LKL_TEST_PROF_MAXREC)
            return LKL_EINVAL;
        total = __atomic_load_n(&lkl_prof_ring.idx, __ATOMIC_ACQUIRE);
        n = 0;
        for (i = a.first; n < a.count && i < LKL_PROF_N && i < total; i++, n++) {
            a.rec[n].tsc = lkl_prof_ring.rec[i].tsc;
            a.rec[n].who = lkl_prof_ring.rec[i].who;
            a.rec[n].arg = lkl_prof_ring.rec[i].arg;
            a.rec[n].cpu = lkl_prof_ring.rec[i].cpu;
            a.rec[n].ev = lkl_prof_ring.rec[i].ev;
            a.rec[n].pad = 0;
        }
        a.out_n = n;
        break;
    default:
        return LKL_EINVAL;
    }
    a.out_total = __atomic_load_n(&lkl_prof_ring.idx, __ATOMIC_ACQUIRE);
    a.out_ring = LKL_PROF_N;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

/* ---- UNPROJECT ------------------------------------------------------------ */
static int unproject_body(void *p)
{
    lkl_u32 *a = p;                                 /* in: tgid, out: detached */

#ifndef LKL_SMP
    if (lkl_cpu_get() < 0)
        return LKL_EBUSY;
#endif
    *a = (lkl_u32)lkl_proc_test_unproject((lkl_s32)*a);
#ifndef LKL_SMP
    lkl_cpu_put();
#endif
    return 0;
}

static int op_unproject(void *td, void *arg, unsigned cf)
{
    struct lkl_ctl_test_unproject_args a;
    lkl_u32 have, v;
    int e;

    if (!lkl_ld32(&lkl_keep.host_up) || lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return LKL_ENXIO;
    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    v = a.linux_tgid;
    e = lkl_core_guarded(td, unproject_body, &v);
    if (e) return e;
    a.out_detached = v;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

/* ---- HOSTOPS --------------------------------------------------------------- */
static int op_hostops(void *arg, unsigned cf)
{
    static struct lkl_ctl_test_hostops_args a;
    lkl_u32 have;
    int e;

    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    e = lkl_host_selftest(&a);
    if (e) return e;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

static int op_net(void *arg, unsigned cf)
{
    static struct lkl_ctl_test_net_args a;
    lkl_u32 have;
    int e;

    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    e = lkl_net_selftest(&a);
    if (e) return e;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

static int op_mm(void *td, void *arg, unsigned cf)
{
    static struct lkl_ctl_test_mm_args a;
    lkl_u32 have;
    int e;

    e = lkl_caller_in(cf, &have, arg, sizeof(have));
    if (e) return e;
    if (have < sizeof(a)) return LKL_EINVAL;
    e = lkl_caller_in(cf, &a, arg, sizeof(a));
    if (e) return e;
    e = lkl_mm_selftest(td, &a);
    if (e) return e;
    return lkl_caller_out(cf, &a, arg, sizeof(a));
}

int lkl_k1_test_op(void *td, unsigned op, void *arg, unsigned cf)
{
    switch (op) {
    case LKL_CTL_TEST_MM:      return op_mm(td, arg, cf);
    case LKL_CTL_TEST_NET:     return op_net(arg, cf);
    case LKL_CTL_TEST_HOSTOPS: return op_hostops(arg, cf);
    case LKL_CTL_TEST_VFS:     return op_vfs(td, arg, cf);
    case LKL_CTL_TEST_FAULT:   return op_fault(td, arg, cf);
    case LKL_CTL_TEST_STACK:   return op_stack(arg, cf);
    case LKL_CTL_TEST_LEASE:   return op_lease(td, arg, cf);
    case LKL_CTL_TEST_UNPROJECT: return op_unproject(td, arg, cf);
    case LKL_CTL_TEST_PROCFAIL: return op_procfail(arg, cf);
    case LKL_CTL_TEST_PROF:    return op_prof(arg, cf);
    }
    return LKL_EINVAL;
}
#endif /* LKL_CORE_TEST */
