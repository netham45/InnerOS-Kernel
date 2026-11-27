/* Native checks of the exact private types consumed by the entry producers.
 * Large fixtures are immutable: no kernel-stack census, allocation, locking,
 * lease entry, or mutable shared test state is needed to exercise their layout.
 */
#include <sys/errno.h>
#include "iface_internal.h"
#include "../../core/entry/lease_internal.h"
#include "../../core/entry/snap_kernel_internal.h"

#define ENTRY_OFFSET(type, member, offset) \
    iface_check(ctx, __offsetof(struct type, member) == (offset), \
        #type "." #member " offset differs")

/* memcpy reads the wire position without alignment or aliasing assumptions. */
static lkl_u64
entry_u64_at(const void *object, size_t offset)
{
    lkl_u64 value;

    memcpy(&value, (const char *)object + offset, sizeof(value));
    return (value);
}

static lkl_u32
entry_u32_at(const void *object, size_t offset)
{
    lkl_u32 value;

    memcpy(&value, (const char *)object + offset, sizeof(value));
    return (value);
}

static void
entry_holdhist(struct iface_context *ctx)
{
    static const struct k_holdhist hist = {
        .version = 1,
        .count = { [0][0] = 11, [1][0] = 12, [5][47] = 13 },
        .tsc = { [0][0] = 21, [1][0] = 22, [5][47] = 23 },
        .max_tsc = 31, .max_kind = 4, .max_key = 33,
        .max_switches = 34, .switches = 35,
    };

    iface_check(ctx, sizeof(struct k_holdhist) ==
        8 + 2 * 8 * HIST_KINDS * HIST_BUCKETS + 5 * 8,
        "k_holdhist size differs from production assertion");
    iface_check(ctx, HIST_KINDS == 6 && HIST_BUCKETS == 48,
        "hold histogram dimensions differ");
    ENTRY_OFFSET(k_holdhist, version, 0);
    ENTRY_OFFSET(k_holdhist, count, 8);
    ENTRY_OFFSET(k_holdhist, tsc, 2312);
    ENTRY_OFFSET(k_holdhist, max_tsc, 4616);
    ENTRY_OFFSET(k_holdhist, max_kind, 4624);
    ENTRY_OFFSET(k_holdhist, max_key, 4632);
    ENTRY_OFFSET(k_holdhist, max_switches, 4640);
    ENTRY_OFFSET(k_holdhist, switches, 4648);
    iface_check(ctx, entry_u64_at(&hist, 0) == hist.version &&
        entry_u64_at(&hist, 8) == hist.count[0][0] &&
        entry_u64_at(&hist, 392) == hist.count[1][0] &&
        entry_u64_at(&hist, 2304) == hist.count[5][47],
        "hold count field access or row stride differs");
    iface_check(ctx, entry_u64_at(&hist, 2312) == hist.tsc[0][0] &&
        entry_u64_at(&hist, 2696) == hist.tsc[1][0] &&
        entry_u64_at(&hist, 4608) == hist.tsc[5][47],
        "hold TSC field access or row stride differs");
    iface_check(ctx, entry_u64_at(&hist, 4616) == hist.max_tsc &&
        entry_u64_at(&hist, 4624) == hist.max_kind &&
        entry_u64_at(&hist, 4632) == hist.max_key &&
        entry_u64_at(&hist, 4640) == hist.max_switches &&
        entry_u64_at(&hist, 4648) == hist.switches,
        "hold maximum and switch field access differs");
}

static void
entry_peek(struct iface_context *ctx)
{
    struct k_peek peek = {
        .version = 1, .owner = 2, .count = 3, .sleepers = 4,
        .reserved = 5, .handoffs = 6, .held_ms = 7, .hold_hint = 8,
        .pc = 9, .caller_pc = 10, .switches = 11, .cur_pid = -42,
        .cur_state = 12, .cur_key = 13, .irq_flags = 0xa1b2c3d4u,
        .cur_comm = "lease", .hostop_ph = 14, .hostop_ip = 15,
        .hostop_a = 16, .hostop_b = 17, .hostop_ms = 18,
    };

    iface_check(ctx, sizeof(struct k_peek) == 160,
        "k_peek size differs from production assertion");
    ENTRY_OFFSET(k_peek, version, 0);
    ENTRY_OFFSET(k_peek, owner, 8);
    ENTRY_OFFSET(k_peek, count, 16);
    ENTRY_OFFSET(k_peek, sleepers, 24);
    ENTRY_OFFSET(k_peek, reserved, 32);
    ENTRY_OFFSET(k_peek, handoffs, 40);
    ENTRY_OFFSET(k_peek, held_ms, 48);
    ENTRY_OFFSET(k_peek, hold_hint, 56);
    ENTRY_OFFSET(k_peek, pc, 64);
    ENTRY_OFFSET(k_peek, caller_pc, 72);
    ENTRY_OFFSET(k_peek, switches, 80);
    ENTRY_OFFSET(k_peek, cur_pid, 88);
    ENTRY_OFFSET(k_peek, cur_state, 92);
    ENTRY_OFFSET(k_peek, cur_key, 96);
    ENTRY_OFFSET(k_peek, irq_flags, 100);
    ENTRY_OFFSET(k_peek, cur_comm, 104);
    ENTRY_OFFSET(k_peek, hostop_ph, 120);
    ENTRY_OFFSET(k_peek, hostop_ip, 128);
    ENTRY_OFFSET(k_peek, hostop_a, 136);
    ENTRY_OFFSET(k_peek, hostop_b, 144);
    ENTRY_OFFSET(k_peek, hostop_ms, 152);
    iface_check(ctx, entry_u32_at(&peek, 88) == (lkl_u32)peek.cur_pid &&
        entry_u32_at(&peek, 92) == peek.cur_state &&
        entry_u32_at(&peek, 96) == peek.cur_key &&
        entry_u32_at(&peek, 100) == peek.irq_flags &&
        memcmp((const char *)&peek + 104, "lease", 6) == 0,
        "peek task, IRQ flags or command field access differs");
    /* A byte-position write must update only irq_flags, not its neighbours. */
    {
        lkl_u32 flags = 0x10203040u;

        memcpy((char *)&peek + 100, &flags, sizeof(flags));
        iface_check(ctx, peek.irq_flags == flags && peek.cur_key == 13 &&
            strcmp(peek.cur_comm, "lease") == 0,
            "peek IRQ flags byte write corrupts adjacent fields");
    }
    iface_check(ctx, entry_u64_at(&peek, 120) == peek.hostop_ph &&
        entry_u64_at(&peek, 128) == peek.hostop_ip &&
        entry_u64_at(&peek, 136) == peek.hostop_a &&
        entry_u64_at(&peek, 144) == peek.hostop_b &&
        entry_u64_at(&peek, 152) == peek.hostop_ms,
        "peek host-operation field access differs");
}

static void
entry_cpu_acct(struct iface_context *ctx)
{
    struct k_cpu_acct acct = {
        .version = 1, .gets = 2, .waits = 3, .wait_tsc = 4,
        .max_waiters = 5, .holds = { [0] = 6, [5] = 7 },
        .held_tsc = { [0] = 8, [5] = 9 },
        .waiters_hist = { [0] = 10, [7] = 11 },
        .exec_replace_count = 12, .exec_replace_tsc = 13,
        .exec_image_count = 14, .exec_image_tsc = 15,
        .exit_count = 16, .exit_tsc = 17,
        .mm_teardown_count = 18, .mm_teardown_tsc = 19,
    };

    iface_check(ctx, sizeof(struct k_cpu_acct) == 33 * 8,
        "k_cpu_acct size differs from production assertion");
    iface_check(ctx, LKL_SNAP_ACCT_HOLD_KINDS == 6 &&
        LKL_SNAP_ACCT_WAIT_BUCKETS == 8, "CPU accounting dimensions differ");
    ENTRY_OFFSET(k_cpu_acct, version, 0);
    ENTRY_OFFSET(k_cpu_acct, gets, 8);
    ENTRY_OFFSET(k_cpu_acct, waits, 16);
    ENTRY_OFFSET(k_cpu_acct, wait_tsc, 24);
    ENTRY_OFFSET(k_cpu_acct, max_waiters, 32);
    ENTRY_OFFSET(k_cpu_acct, holds, 40);
    ENTRY_OFFSET(k_cpu_acct, held_tsc, 88);
    ENTRY_OFFSET(k_cpu_acct, waiters_hist, 136);
    ENTRY_OFFSET(k_cpu_acct, exec_replace_count, 200);
    ENTRY_OFFSET(k_cpu_acct, exec_replace_tsc, 208);
    ENTRY_OFFSET(k_cpu_acct, exec_image_count, 216);
    ENTRY_OFFSET(k_cpu_acct, exec_image_tsc, 224);
    ENTRY_OFFSET(k_cpu_acct, exit_count, 232);
    ENTRY_OFFSET(k_cpu_acct, exit_tsc, 240);
    ENTRY_OFFSET(k_cpu_acct, mm_teardown_count, 248);
    ENTRY_OFFSET(k_cpu_acct, mm_teardown_tsc, 256);
    iface_check(ctx, entry_u64_at(&acct, 40) == acct.holds[0] &&
        entry_u64_at(&acct, 80) == acct.holds[5] &&
        entry_u64_at(&acct, 88) == acct.held_tsc[0] &&
        entry_u64_at(&acct, 128) == acct.held_tsc[5] &&
        entry_u64_at(&acct, 136) == acct.waiters_hist[0] &&
        entry_u64_at(&acct, 192) == acct.waiters_hist[7],
        "CPU accounting histogram field access differs");
    iface_check(ctx, entry_u64_at(&acct, 200) == acct.exec_replace_count &&
        entry_u64_at(&acct, 208) == acct.exec_replace_tsc &&
        entry_u64_at(&acct, 216) == acct.exec_image_count &&
        entry_u64_at(&acct, 224) == acct.exec_image_tsc &&
        entry_u64_at(&acct, 232) == acct.exit_count &&
        entry_u64_at(&acct, 240) == acct.exit_tsc &&
        entry_u64_at(&acct, 248) == acct.mm_teardown_count &&
        entry_u64_at(&acct, 256) == acct.mm_teardown_tsc,
        "CPU accounting lifecycle field access differs");
}

static void
entry_irq_timer(struct iface_context *ctx)
{
    struct k_irq_timer timer;
    struct timespec before, after;
    lkl_u64 observed, after_ns;

    bzero(&timer, sizeof(timer));
    ctx->imports->nanouptime(&before);
    observed = (lkl_u64)before.tv_sec * 1000000000ULL + before.tv_nsec;
    timer.version = LKL_SNAP_IRQ_TIMER_VERSION;
    timer.sirq_count[0] = 11;
    timer.sirq_tsc[LKL_SNAP_SIRQS - 1] = 12;
    timer.irq_count[0] = 21;
    timer.irq_max[LKL_SNAP_IRQS - 1] = 22;
    timer.irq_exit_tsc = observed;
    timer.defer_max = 33;
    ctx->imports->nanouptime(&after);
    after_ns = (lkl_u64)after.tv_sec * 1000000000ULL + after.tv_nsec;
    iface_check(ctx, observed > 0 && after_ns >= observed &&
        after_ns - observed < 1000000000ULL,
        "live native monotonic IRQ-timer witness is invalid");
    iface_check(ctx, LKL_SNAP_SIRQS == 10 && LKL_SNAP_IRQS == 64 &&
        sizeof(timer) == 1832,
        "production IRQ-timer snapshot dimensions changed");
    ENTRY_OFFSET(k_irq_timer, version, 0);
    ENTRY_OFFSET(k_irq_timer, sirq_count, 8);
    ENTRY_OFFSET(k_irq_timer, sirq_tsc, 88);
    ENTRY_OFFSET(k_irq_timer, sirq_max, 168);
    ENTRY_OFFSET(k_irq_timer, irq_count, 248);
    ENTRY_OFFSET(k_irq_timer, irq_tsc, 760);
    ENTRY_OFFSET(k_irq_timer, irq_max, 1272);
    ENTRY_OFFSET(k_irq_timer, irq_exit_count, 1784);
    ENTRY_OFFSET(k_irq_timer, irq_exit_tsc, 1792);
    ENTRY_OFFSET(k_irq_timer, defer_count, 1808);
    ENTRY_OFFSET(k_irq_timer, defer_max, 1824);
    iface_check(ctx, entry_u64_at(&timer, 0) == LKL_SNAP_IRQ_TIMER_VERSION &&
        entry_u64_at(&timer, 8) == timer.sirq_count[0] &&
        entry_u64_at(&timer, 160) == timer.sirq_tsc[9] &&
        entry_u64_at(&timer, 248) == timer.irq_count[0] &&
        entry_u64_at(&timer, 1776) == timer.irq_max[63] &&
        entry_u64_at(&timer, 1792) == observed &&
        entry_u64_at(&timer, 1824) == timer.defer_max,
        "live IRQ-timer witness did not round trip at native wire offsets");
}


static void
entry_fault_profile(struct iface_context *ctx)
{
    struct k_fault_profile profile = {
        .calls = 1, .wait_cycles = 2, .lease_cycles = 3,
        .mm_fault_cycles = 4, .major_calls = 5, .major_cycles = 6,
        .file_calls = 7, .write_calls = 8, .retries = 9,
        .project_calls = 10, .project_cycles = 11, .max_lease_cycles = 12,
        .class_calls = { [0] = 13, [7] = 14 },
        .class_blocks = { [0] = 15, [7] = 16 },
        .class_cycles = { [0] = 17, [7] = 18 },
    };

    iface_check(ctx, sizeof(struct k_fault_profile) == 36 * 8,
        "k_fault_profile size differs from production assertion");
    ENTRY_OFFSET(k_fault_profile, calls, 0);
    ENTRY_OFFSET(k_fault_profile, wait_cycles, 8);
    ENTRY_OFFSET(k_fault_profile, lease_cycles, 16);
    ENTRY_OFFSET(k_fault_profile, mm_fault_cycles, 24);
    ENTRY_OFFSET(k_fault_profile, major_calls, 32);
    ENTRY_OFFSET(k_fault_profile, major_cycles, 40);
    ENTRY_OFFSET(k_fault_profile, file_calls, 48);
    ENTRY_OFFSET(k_fault_profile, write_calls, 56);
    ENTRY_OFFSET(k_fault_profile, retries, 64);
    ENTRY_OFFSET(k_fault_profile, project_calls, 72);
    ENTRY_OFFSET(k_fault_profile, project_cycles, 80);
    ENTRY_OFFSET(k_fault_profile, max_lease_cycles, 88);
    ENTRY_OFFSET(k_fault_profile, class_calls, 96);
    ENTRY_OFFSET(k_fault_profile, class_blocks, 160);
    ENTRY_OFFSET(k_fault_profile, class_cycles, 224);
    iface_check(ctx, entry_u64_at(&profile, 88) == profile.max_lease_cycles &&
        entry_u64_at(&profile, 96) == profile.class_calls[0] &&
        entry_u64_at(&profile, 152) == profile.class_calls[7] &&
        entry_u64_at(&profile, 160) == profile.class_blocks[0] &&
        entry_u64_at(&profile, 216) == profile.class_blocks[7] &&
        entry_u64_at(&profile, 224) == profile.class_cycles[0] &&
        entry_u64_at(&profile, 280) == profile.class_cycles[7],
        "fault profile class field access or stride differs");
}

/* struct k_fault_profile_ext: the 36-word sealed prefix plus the appended split counters (struct lkl_ext_user_fault_profile, 68 words): the native compiler's layout against the
 * wire offsets the kernel side writes (bytes 288..551: 8 split counters, then the 24-bucket queue histogram), reached through raw 64-bit offsets, not field names. */
static void
entry_fault_profile_ext(struct iface_context *ctx)
{
    struct k_fault_profile_ext profile;
    int i;

    bzero(&profile, sizeof(profile));
    iface_check(ctx, sizeof(struct k_fault_profile_ext) == 68 * 8 && sizeof(struct k_fault_profile) == 36 * 8,
        "k_fault_profile_ext is not the 68-word record on top of the sealed 36-word prefix");
    ENTRY_OFFSET(k_fault_profile_ext, base, 0);
    ENTRY_OFFSET(k_fault_profile_ext, queue_cycles, 288);
    ENTRY_OFFSET(k_fault_profile_ext, bind_cycles, 296);
    ENTRY_OFFSET(k_fault_profile_ext, release_cycles, 304);
    ENTRY_OFFSET(k_fault_profile_ext, contended_calls, 312);
    ENTRY_OFFSET(k_fault_profile_ext, handoff_calls, 320);
    ENTRY_OFFSET(k_fault_profile_ext, handoff_cycles, 328);
    ENTRY_OFFSET(k_fault_profile_ext, tail_cycles, 336);
    ENTRY_OFFSET(k_fault_profile_ext, total_cycles, 344);
    ENTRY_OFFSET(k_fault_profile_ext, queue_hist, 352);
    profile.base.calls = 1;
    profile.base.class_cycles[7] = 2;
    profile.queue_cycles = 3;
    profile.total_cycles = 4;
    for (i = 0; i < 24; i++)
        profile.queue_hist[i] = 100 + i;
    iface_check(ctx, entry_u64_at(&profile, 0) == 1 && entry_u64_at(&profile, 280) == 2 && entry_u64_at(&profile, 288) == 3 &&
        entry_u64_at(&profile, 344) == 4 && entry_u64_at(&profile, 352) == 100 && entry_u64_at(&profile, 352 + 23 * 8) == 123,
        "fault profile ext field access, the appended counters or the histogram stride differ from the wire offsets");
}

static void
entry_guest_census(struct iface_context *ctx)
{
    static const struct k_guest_census census = {
        .version = LKL_SNAP_CENSUS_VERSION, .scanned = 1025,
        .count = LKL_SNAP_CENSUS_MAX, .overflow = 1,
        .sleep_base = 0x12345678,
        .valid = LKL_SNAP_CENSUS_V_BLOCKED | LKL_SNAP_CENSUS_V_FRAMES12 |
            LKL_SNAP_CENSUS_V_LOCKINFO,
        .tasks = {
            [0] = { .pid = -42, .pending_signals = 0x1234,
                .blocked_since_ms = 17, .lock_waiters = 3,
                .lock_owner_pid = -23, .lock_owner_state = 5, .mm_id = 0xabcd,
                .sleep_pc = { [0] = -7, [11] = 99 }, .comm = "first" },
            [LKL_SNAP_CENSUS_MAX - 1] = { .pid = 1023,
                .shared_signals = 0x5678, .sleep_pc = { [11] = -99 },
                .comm = "last" },
        },
    };
    const size_t last = 48 + 1023 * 192;

    iface_check(ctx, sizeof(struct k_guest_census) ==
        6 * 8 + 192 * LKL_SNAP_CENSUS_MAX,
        "k_guest_census size differs from production assertion");
    iface_check(ctx, LKL_SNAP_CENSUS_VERSION == 2 &&
        LKL_SNAP_CENSUS_MAX == 1024 && sizeof(census.tasks[0]) == 192,
        "census version, capacity or task size differs");
    ENTRY_OFFSET(k_guest_census, version, 0);
    ENTRY_OFFSET(k_guest_census, scanned, 8);
    ENTRY_OFFSET(k_guest_census, count, 16);
    ENTRY_OFFSET(k_guest_census, overflow, 24);
    ENTRY_OFFSET(k_guest_census, sleep_base, 32);
    ENTRY_OFFSET(k_guest_census, valid, 40);
    ENTRY_OFFSET(k_guest_census, tasks, 48);
    ENTRY_OFFSET(lkl_snap_census_task, pid, 0);
    ENTRY_OFFSET(lkl_snap_census_task, blocked_since_ms, 40);
    ENTRY_OFFSET(lkl_snap_census_task, lock_waiters, 44);
    ENTRY_OFFSET(lkl_snap_census_task, pending_signals, 48);
    ENTRY_OFFSET(lkl_snap_census_task, shared_signals, 56);
    ENTRY_OFFSET(lkl_snap_census_task, lock_owner_pid, 64);
    ENTRY_OFFSET(lkl_snap_census_task, lock_owner_state, 68);
    ENTRY_OFFSET(lkl_snap_census_task, mm_id, 72);
    ENTRY_OFFSET(lkl_snap_census_task, sleep_pc, 80);
    ENTRY_OFFSET(lkl_snap_census_task, comm, 176);
    iface_check(ctx, entry_u64_at(&census, 0) == census.version &&
        entry_u64_at(&census, 8) == census.scanned &&
        entry_u64_at(&census, 16) == census.count &&
        entry_u64_at(&census, 24) == census.overflow &&
        entry_u64_at(&census, 32) == census.sleep_base &&
        entry_u64_at(&census, 40) == census.valid,
        "census header field access differs");
    iface_check(ctx, entry_u32_at(&census, 48) ==
        (lkl_u32)census.tasks[0].pid &&
        entry_u32_at(&census, 48 + 40) == census.tasks[0].blocked_since_ms &&
        entry_u32_at(&census, 48 + 44) == census.tasks[0].lock_waiters &&
        entry_u64_at(&census, 48 + 48) == census.tasks[0].pending_signals &&
        entry_u32_at(&census, 48 + 64) == (lkl_u32)census.tasks[0].lock_owner_pid &&
        entry_u32_at(&census, 48 + 68) == census.tasks[0].lock_owner_state &&
        entry_u64_at(&census, 48 + 72) == census.tasks[0].mm_id &&
        entry_u64_at(&census, 48 + 80) == (lkl_u64)census.tasks[0].sleep_pc[0] &&
        entry_u64_at(&census, 48 + 168) == (lkl_u64)census.tasks[0].sleep_pc[11] &&
        memcmp((const char *)&census + 48 + 176, "first", 6) == 0,
        "first census task field access differs");
    iface_check(ctx, entry_u32_at(&census, last) ==
        (lkl_u32)census.tasks[LKL_SNAP_CENSUS_MAX - 1].pid &&
        entry_u64_at(&census, last + 56) ==
        census.tasks[LKL_SNAP_CENSUS_MAX - 1].shared_signals &&
        entry_u64_at(&census, last + 168) ==
        (lkl_u64)census.tasks[LKL_SNAP_CENSUS_MAX - 1].sleep_pc[11] &&
        memcmp((const char *)&census + last + 176, "last", 5) == 0,
        "last census task field access or record stride differs");
}

#undef ENTRY_OFFSET

int
iface_run_entry_layouts(const char *id, struct iface_context *ctx)
{
    if (strcmp(id, "inline.core.entry.lease_internal.h.layout_assert.ad0c7dbb6377") == 0)
        entry_holdhist(ctx);
    else if (strcmp(id, "inline.core.entry.lease_internal.h.layout_assert.ec306097d366") == 0)
        entry_peek(ctx);
    else if (strcmp(id, "inline.core.entry.snap_kernel_internal.h.layout_assert.79d986cd584c") == 0)
        entry_fault_profile(ctx);
    else if (strcmp(id, "inline.core.entry.snap_kernel_internal.h.layout_assert.b37216b8ad58") == 0)
        entry_fault_profile_ext(ctx);
    else if (strcmp(id, "inline.core.entry.snap_kernel_internal.h.layout_assert.7bc048972dea") == 0)
        entry_irq_timer(ctx);
    else if (strcmp(id, "inline.core.entry.snap_kernel_internal.h.layout_assert.aad1e72ee7df") == 0)
        entry_guest_census(ctx);
    else if (strcmp(id, "inline.core.entry.snap_kernel_internal.h.layout_assert.efa9f817252a") == 0)
        entry_cpu_acct(ctx);
    else
        return (ENOENT);
    ctx->result->observed_errno = 0;
    return (0);
}
