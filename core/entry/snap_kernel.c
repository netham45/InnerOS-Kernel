/*
 * snap_kernel.c - SNAPSHOT producers that read the LKL kernel's own accounting and census (plan 2.0: CPU_ACCT, EXT_USER,
 * CENSUS).  Each *_fill runs inside a guarded entry (boot.c lkl_core_guarded) while the core is RUNNING; they only read the
 * kernel's statics lock-free (cpu_acct, profiles) or take the lease without waiting (census).  Nothing is printed.
 *
 * The kernel structs are Linux headers the core cannot include: snap_kernel_internal.h shares the core's existing
 * mirrors and size assertions with the native layout tests.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_snap_kernel.h"
#include "snap_kernel_internal.h"

extern int lkl_ext_user_cpu_acct_snapshot(struct k_cpu_acct *out);
extern int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *out);
extern int lkl_ext_user_uaccess_profile_snapshot(lkl_u64 *bytes, lkl_u64 *pages);
extern int lkl_ext_user_lockless_profile_snapshot(lkl_u64 *maps, lkl_u64 *violations);
extern int lkl_ext_user_fault_log_snapshot(lkl_u64 *recorded, lkl_u64 *drops, lkl_u64 *suppressed);
extern int lkl_ext_user_ldt_snapshot(lkl_u64 *out);
extern int lkl_ext_user_wine_patch_snapshot(lkl_u64 *out);
extern int lkl_ext_user_entry_diag_snapshot(lkl_u64 *out14);
extern int lkl_ext_user_mm_profile_snapshot(lkl_u64 *notifiers_live, lkl_u64 *init_failures);
extern lkl_u64 lkl_ext_user_uaccess_guard_rejections(void);
extern int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *out);
extern int lkl_ext_user_native_ready_snapshot(struct k_native_ready *out);
extern int lkl_ext_user_inval_profile_snapshot(struct k_inval_profile *out);
extern int lkl_external_guest_census_snapshot(struct k_guest_census *out);

int
lkl_core_snap_cpu_acct_fill(void *arg)
{
    struct lkl_snap_cpu_acct *o = arg;
    static struct k_cpu_acct k;     /* too big for a short frame; the caller serialises (snap_lock) */
    lkl_u32 i;

    lkl_zero(&k, sizeof(k));
    if (lkl_ext_user_cpu_acct_snapshot(&k) != 0)
        return LKL_EINVAL;
    o->gets = k.gets; o->waits = k.waits; o->wait_tsc = k.wait_tsc; o->max_waiters = k.max_waiters;
    for (i = 0; i < LKL_SNAP_ACCT_HOLD_KINDS; i++) {
        o->holds[i] = k.holds[i];
        o->held_tsc[i] = k.held_tsc[i];
    }
    for (i = 0; i < LKL_SNAP_ACCT_WAIT_BUCKETS; i++)
        o->waiters_hist[i] = k.waiters_hist[i];
    o->exec_replace_count = k.exec_replace_count; o->exec_replace_tsc = k.exec_replace_tsc;
    o->exec_image_count = k.exec_image_count; o->exec_image_tsc = k.exec_image_tsc;
    o->exit_count = k.exit_count; o->exit_tsc = k.exit_tsc;
    o->mm_teardown_count = k.mm_teardown_count; o->mm_teardown_tsc = k.mm_teardown_tsc;
    return 0;
}

int
lkl_core_snap_irq_timer_fill(void *arg)
{
    struct lkl_snap_irq_timer *o = arg;
    static struct k_irq_timer k;     /* caller serialises with snap_lock */
    lkl_u32 i;

    lkl_zero(&k, sizeof(k));
    if (lkl_cpu_acct_irqs_snapshot(&k) != 0 || k.version != 1)
        return LKL_EINVAL;
    for (i = 0; i < LKL_SNAP_SIRQS; i++) {
        o->sirq_count[i] = k.sirq_count[i];
        o->sirq_tsc[i] = k.sirq_tsc[i];
        o->sirq_max[i] = k.sirq_max[i];
    }
    for (i = 0; i < LKL_SNAP_IRQS; i++) {
        o->irq_count[i] = k.irq_count[i];
        o->irq_tsc[i] = k.irq_tsc[i];
        o->irq_max[i] = k.irq_max[i];
    }
    o->irq_exit_count = k.irq_exit_count; o->irq_exit_tsc = k.irq_exit_tsc; o->irq_exit_max = k.irq_exit_max;
    o->defer_count = k.defer_count; o->defer_tsc = k.defer_tsc; o->defer_max = k.defer_max;
    lkl_host_timer_counts(&o->timer_set, &o->timer_callout, &o->timer_run);
    return 0;
}

int
lkl_core_snap_ext_user_fill(void *arg)
{
    struct lkl_snap_ext_user *o = arg;
    static struct k_fault_profile_ext f;
    int fr;
    static struct k_inval_profile inv;
    struct k_native_ready nr;
    lkl_u32 i, j;

    int r;

    lkl_zero(&f, sizeof(f));
    lkl_zero(&inv, sizeof(inv));
    lkl_zero(&nr, sizeof(nr));
    o->valid = 0;
    /* -EOPNOTSUPP: the kernel build does not count that group (not an error: it reads as zeros, `valid` bit clear). */
    r = lkl_ext_user_uaccess_profile_snapshot(&o->uaccess_bytes, &o->uaccess_pages);
    if (r == 0) o->valid |= LKL_SNAP_EXT_USER_V_UACCESS; else if (r != -95) return LKL_EINVAL;
    r = lkl_ext_user_lockless_profile_snapshot(&o->lockless_maps, &o->lockless_switch_violations);
    if (r == 0) o->valid |= LKL_SNAP_EXT_USER_V_LOCKLESS; else if (r != -95) return LKL_EINVAL;
    r = lkl_ext_user_fault_log_snapshot(&o->fault_log_recorded, &o->fault_log_drops, &o->fault_log_suppressed);
    if (r == 0) o->valid |= LKL_SNAP_EXT_USER_V_FAULTLOG; else if (r != -95) return LKL_EINVAL;
    {
        lkl_u64 l[6];

        r = lkl_ext_user_ldt_snapshot(l);
        if (r == 0) {
            o->ldt_entries = l[0]; o->ldt_tls_capacity = l[1]; o->ldt_tls_exhausted = l[2];
            o->ldt_tls_exhausted_tgid = l[3]; o->ldt_tls_exhausted_live = l[4]; o->ldt_sync_errors = l[5];
            o->valid |= LKL_SNAP_EXT_USER_V_LDT;
        } else if (r != -95) {
            return LKL_EINVAL;
        }
    }
    {
        lkl_u64 w[6];

        r = lkl_ext_user_wine_patch_snapshot(w);
        if (r == 0) {
            o->wine_patch_enabled = w[0]; o->wine_patch_fs = w[1]; o->wine_patch_cs = w[2];
            o->wine_patch_declined = w[3]; o->wine_patch_failed = w[4]; o->wine_tls_reserved = w[5];
            o->valid |= LKL_SNAP_EXT_USER_V_WINEPATCH;
        } else if (r != -95) {
            return LKL_EINVAL;
        }
    }
    {
        lkl_u64 d[14];

        r = lkl_ext_user_entry_diag_snapshot(d);
        if (r == 0) {
            for (j = 0; j < 4; j++) {
                o->entry_diag_count[j] = d[j]; o->entry_diag_last_syscall[j] = d[4 + j]; o->entry_diag_last_result[j] = d[8 + j];
            }
            o->entry_diag_drops = d[12]; o->entry_diag_suppressed = d[13];
            o->valid |= LKL_SNAP_EXT_USER_V_ENTRYDIAG;
        } else if (r != -95) return LKL_EINVAL;
    }
    lkl_host_dead_unwind_counts(&o->dead_unwinds, &o->dead_unwind_blocked);
    (void)lkl_ext_user_mm_profile_snapshot(&o->mm_notifiers_live, &o->mm_init_failures);
    o->raw_pointer_rejections = lkl_ext_user_uaccess_guard_rejections();
    fr = lkl_ext_user_fault_profile_snapshot(&f);
    if (fr == 0) o->valid |= LKL_SNAP_EXT_USER_V_FAULT; else if (fr != -95) return LKL_EINVAL;
    r = lkl_ext_user_native_ready_snapshot(&nr);
    if (r == 0) o->valid |= LKL_SNAP_EXT_USER_V_NATIVE_READY; else if (r != -95) return LKL_EINVAL;
    r = lkl_ext_user_inval_profile_snapshot(&inv);
    if (r == 0) o->valid |= LKL_SNAP_EXT_USER_V_INVAL; else if (r != -95) return LKL_EINVAL;
    o->native_ready_hits = nr.hits; o->native_ready_misses = nr.misses;
    o->fault_calls = f.base.calls; o->fault_wait_cycles = f.base.wait_cycles; o->fault_lease_cycles = f.base.lease_cycles;
    o->fault_mm_fault_cycles = f.base.mm_fault_cycles; o->fault_major_calls = f.base.major_calls; o->fault_major_cycles = f.base.major_cycles;
    o->fault_file_calls = f.base.file_calls; o->fault_write_calls = f.base.write_calls; o->fault_retries = f.base.retries;
    o->fault_project_calls = f.base.project_calls; o->fault_project_cycles = f.base.project_cycles;
    o->fault_max_lease_cycles = f.base.max_lease_cycles;
    if (fr == 0) {
        o->fault_queue_cycles = f.queue_cycles; o->fault_bind_cycles = f.bind_cycles; o->fault_release_cycles = f.release_cycles;
        o->fault_contended_calls = f.contended_calls; o->fault_handoff_calls = f.handoff_calls; o->fault_handoff_cycles = f.handoff_cycles;
        o->fault_tail_cycles = f.tail_cycles; o->fault_total_cycles = f.total_cycles;
        for (i = 0; i < 24; i++) o->fault_queue_hist[i] = f.queue_hist[i];
        o->valid |= LKL_SNAP_EXT_USER_V_FAULTSPLIT;
    }
    lkl_vec_fault_perf_get(&o->fault_native_calls, &o->fault_native_pre_cycles, &o->fault_native_ext_cycles, &o->fault_native_post_cycles);
    o->valid |= LKL_SNAP_EXT_USER_V_FAULTNATIVE;
    for (i = 0; i < 8; i++) {
        o->fault_class_calls[i] = f.base.class_calls[i];
        o->fault_class_blocks[i] = f.base.class_blocks[i];
        o->fault_class_cycles[i] = f.base.class_cycles[i];
    }
    for (i = 0; i < 9; i++)
        for (j = 0; j < 8; j++)
            o->inval_count[i][j] = inv.count[i][j];
    return 0;
}

/* The census buffer is the kernel's own struct (49 KiB, .bss); the caller serialises (snap_lock). */
static struct k_guest_census census;
static int census_rc;

static int
census_body(void *arg)
{
    (void)arg;
    census_rc = lkl_external_guest_census_snapshot(&census);
    return 0;
}

/* Returns 0 with the census in lkl_core_snap_census(): LKL_EBUSY when the lease is busy (-EAGAIN), an empty census (valid 0) while the kernel is too early (-ENXIO), LKL_EINVAL otherwise. */
int
lkl_core_snap_census_run(void *td)
{
    lkl_zero(&census, sizeof(census));
    census_rc = 0;
    if (lkl_core_guarded(td, census_body, (void *)0) != 0)
        return LKL_EBUSY;
    if (census_rc == -11 /* EAGAIN */)
        return LKL_EBUSY;
    if (census_rc == -6 /* ENXIO */)
        return 0;       /* the kernel has not got far enough (no lease / no scheduler yet): an empty census, valid = 0 */
    return census_rc != 0 ? LKL_EINVAL : 0;
}

const struct lkl_snap_census_task *
lkl_core_snap_census_tasks(lkl_u32 *count, lkl_u64 *scanned, lkl_u64 *overflow, lkl_u64 *sleep_base, lkl_u32 *valid)
{
    *count = (lkl_u32)(census.count < LKL_SNAP_CENSUS_MAX ? census.count : LKL_SNAP_CENSUS_MAX);
    *scanned = census.scanned;
    *overflow = census.overflow;
    *sleep_base = census.sleep_base;
    *valid = (lkl_u32)census.valid;
    return census.tasks;
}
