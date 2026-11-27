/*
 * Native layout cases for the private core/host and core/vec objects.  The types are the production
 * definitions: host_log_layout.h, host_obj_layout.h and vec_perf_layout.h are included by host_log.c,
 * host_obj.c and vec_dispatch.c as well; nothing is mirrored here.
 */
#include "iface_internal.h"
#include <sys/errno.h>
#include <sys/systm.h>

#include "../../core/host/host_timer_layout.h"

typedef lkl_u8  u8;
typedef lkl_u16 u16;
typedef lkl_u32 u32;
typedef lkl_u64 u64;

#include "../../core/host/host_log_layout.h"
#include "../../core/host/host_obj_layout.h"
#include "../../core/vec/vec_perf_layout.h"

/* host_log.c: the 128-byte ring entry and the 128-byte-headed ring of entries. */
static int
hostvec_log_entry(struct iface_context *ctx)
{
    struct lkl_log_entry e;
    char *base = (char *)&e;

    bzero(&e, sizeof(e));
    e.seq = 0x0102030405060708ULL;
    e.len = 0x0a0b;
    e.data[0] = 'a';
    e.data[LKL_LOG_PAYLOAD - 1] = 'z';
    iface_check(ctx, sizeof(struct lkl_log_entry) == 128, "log entry is 128 bytes");
    iface_check(ctx, __offsetof(struct lkl_log_entry, seq) == 0 &&
        __offsetof(struct lkl_log_entry, len) == 8 &&
        __offsetof(struct lkl_log_entry, data) == 10, "log entry field offsets");
    iface_check(ctx, __offsetof(struct lkl_log_entry, data) + sizeof(e.data) ==
        sizeof(struct lkl_log_entry), "log entry payload ends at the entry end");
    iface_check(ctx, sizeof(e.data) == LKL_LOG_PAYLOAD && LKL_LOG_PAYLOAD == 118u,
        "log payload is 118 bytes");
    iface_check(ctx, *(u64 *)(void *)base == 0x0102030405060708ULL &&
        *(u16 *)(void *)(base + 8) == 0x0a0b && base[10] == 'a' && base[127] == 'z',
        "log entry fields land at their byte offsets");
    iface_check(ctx, LKL_LOG_ENTRIES == 2048u &&
        __offsetof(struct lkl_log_ring, head) == 0 &&
        __offsetof(struct lkl_log_ring, e) == 128 &&
        sizeof(struct lkl_log_ring) == 128 + 128 * LKL_LOG_ENTRIES &&
        sizeof(((struct lkl_log_ring *)0)->e) == sizeof(struct lkl_log_entry) * LKL_LOG_ENTRIES,
        "log ring is a 128-byte header then 2048 entries");
    return (0);
}

/* host_obj.c: the 32-byte registry header that keeps payloads 16-byte aligned. */
static int
hostvec_host_obj(struct iface_context *ctx)
{
    struct host_obj objs[2] __aligned(16);
    struct host_obj *head = &objs[0], *o = &objs[1];

    bzero(objs, sizeof(objs));
    iface_check(ctx, sizeof(struct host_obj) == 32, "header keeps 16-byte payload alignment");
    iface_check(ctx, __offsetof(struct host_obj, next) == 0 &&
        __offsetof(struct host_obj, prev) == 8 &&
        __offsetof(struct host_obj, kind) == 16 &&
        __offsetof(struct host_obj, pad) == 20 &&
        __offsetof(struct host_obj, pad2) == 24, "host_obj field offsets");
    /* the registry link/unlink of host_obj_alloc_at/host_obj_free on a real typed pair */
    head->next = head->prev = head;
    o->kind = 3;
    o->next = head->next;
    o->prev = head;
    head->next->prev = o;
    head->next = o;
    iface_check(ctx, head->next == o && head->prev == o && o->next == head && o->prev == head,
        "host_obj registry link");
    iface_check(ctx, (char *)(o + 1) == (char *)o + 32 &&
        ((uintptr_t)(void *)(o + 1) & 15) == 0 && (struct host_obj *)(void *)(o + 1) - 1 == o,
        "host_obj payload follows the 32-byte header, 16-byte aligned");
    o->prev->next = o->next;
    o->next->prev = o->prev;
    iface_check(ctx, head->next == head && head->prev == head, "host_obj registry unlink");
    return (0);
}

/* vec_dispatch.c: the perf counter object is word-for-word the lkl_snap_perf counter block. */
static int
hostvec_vec_perf(struct iface_context *ctx)
{
    struct vec_perf_counters perf;
    struct lkl_snap_perf out;
    u64 *p = (u64 *)(void *)&perf;
    u64 *dst = (u64 *)(void *)&out.entries;
    unsigned i;

    bzero(&perf, sizeof(perf));
    bzero(&out, sizeof(out));
    iface_check(ctx, sizeof(perf) == sizeof(((struct lkl_snap_perf *)0)->entries) +
        sizeof(((struct lkl_snap_perf *)0)->phase_sum) +
        sizeof(((struct lkl_snap_perf *)0)->phase_max) +
        sizeof(((struct lkl_snap_perf *)0)->phase_hist), "perf layout");
    iface_check(ctx, sizeof(perf) % sizeof(u64) == 0 &&
        __offsetof(struct vec_perf_counters, entries) == 0 &&
        __offsetof(struct vec_perf_counters, sum) == sizeof(perf.entries) &&
        __offsetof(struct vec_perf_counters, max) == sizeof(perf.entries) + sizeof(perf.sum) &&
        __offsetof(struct vec_perf_counters, hist) ==
        sizeof(perf.entries) + sizeof(perf.sum) + sizeof(perf.max),
        "perf counter block is entries, sum, max, hist without padding");
    iface_check(ctx, __offsetof(struct lkl_snap_perf, phase_sum) ==
        __offsetof(struct lkl_snap_perf, entries) + __offsetof(struct vec_perf_counters, sum) &&
        __offsetof(struct lkl_snap_perf, phase_max) ==
        __offsetof(struct lkl_snap_perf, entries) + __offsetof(struct vec_perf_counters, max) &&
        __offsetof(struct lkl_snap_perf, phase_hist) ==
        __offsetof(struct lkl_snap_perf, entries) + __offsetof(struct vec_perf_counters, hist),
        "perf counters sit at the matching lkl_snap_perf offsets");
    for (i = 0; i < sizeof(perf) / sizeof(u64); i++)
        p[i] = i + 1;
    for (i = 0; i < sizeof(perf) / sizeof(u64); i++)
        dst[i] = p[i];      /* the lkl_vec_perf_get copy, over the typed instance */
    iface_check(ctx, out.entries[2] == perf.entries[2] &&
        out.phase_sum[LKL_PERF_PHASES - 1] == perf.sum[LKL_PERF_PHASES - 1] &&
        out.phase_max[0] == perf.max[0] &&
        out.phase_hist[0][0] == perf.hist[0][0] &&
        out.phase_hist[LKL_PERF_PHASES - 1][LKL_PERF_HIST - 1] ==
        perf.hist[LKL_PERF_PHASES - 1][LKL_PERF_HIST - 1] &&
        out.reserved[0] == 0, "perf words map one-to-one onto lkl_snap_perf");
    return (0);
}

int
iface_run_hostvec_layouts(const char *id, struct iface_context *ctx)
{
    if (strcmp(id, "inline.core.host.host_log_layout.h.layout_assert.7072fc0b5c71") == 0)
        return (hostvec_log_entry(ctx));
    if (strcmp(id, "inline.core.host.host_obj_layout.h.layout_assert.4abcc3508f6e") == 0)
        return (hostvec_host_obj(ctx));
    if (strcmp(id, "inline.core.vec.vec_dispatch.c.layout_assert.fbc9882dddf6") == 0)
        return (hostvec_vec_perf(ctx));
    if (strcmp(id, "inline.core.host.host_timer.c.layout_assert.699749df16f7") == 0) {
        iface_check(ctx, HOST_MAX_TIMERS == 32u,
            "timer registry and diagnostic shadow arrays require 32 slots");
        return (0);
    }
    return (ENOENT);
}
