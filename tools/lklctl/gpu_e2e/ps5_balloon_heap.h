/* SPDX-License-Identifier: MIT */
#ifndef PS5_BALLOON_HEAP_H
#define PS5_BALLOON_HEAP_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define PS5_BALLOON_GROUP_BYTES UINT64_C(16384)
/* The caller's BO may end between groups; the SDK map covers whole groups. */
static inline uint64_t
ps5_balloon_group_count(uint64_t bytes)
{
    return bytes ? (bytes - 1) / PS5_BALLOON_GROUP_BYTES + 1 : 0;
}
/* Mirrored from the core's versioned LP64 control ABI: gpud and RADV do not
 * include the kernel tree.  The compositor dispatches this through its bound
 * ps5wl_core_ctl channel. */
#define PS5_BALLOON_CTL_OP 20u
#define PS5_BALLOON_TARGET 1u
#define PS5_BALLOON_GET 2u
#define PS5_BALLOON_PUT 3u
#define PS5_BALLOON_QUERY 4u
/* Runs (core: LKL_BALLOON_GET_RUN / PUT_RUN / RUNS): `target_pages` consecutive 16 KiB groups lent as one unit, contiguous in physical memory and in the SDK's
 * offsets, so one SDK mapping is one direct-memory range the core can register for the guest (an exportable Venus blob).  Counts are in groups. */
#define PS5_BALLOON_GET_RUN 5u
#define PS5_BALLOON_PUT_RUN 6u
#define PS5_BALLOON_RUNS 7u
/* TARGET flag (core: LKL_BALLOON_F_STARVED): the GPU's allocations are failing for want of this memory; the core lets the GPU win over the guest's protections for a minute. */
#define PS5_BALLOON_F_STARVED 1u
struct ps5_balloon_ctl {
    uint32_t size, cmd, flags, pad;
    uint64_t target_pages, guest_off, sdk_offset, pa, epoch, room_pages, actual_pages;
};
_Static_assert(sizeof(struct ps5_balloon_ctl) == 72, "balloon ctl ABI");

/* A group is owned by the guest before TAKE and after PUT.  SDK offsets come
 * only from the core's authenticated retained-donor registry, never from PA. */
struct ps5_balloon_group {
    uint64_t guest_off, epoch, sdk_offset, pa;
    void *va;
    bool taken, mapped;
    uint32_t run_groups;    /* 0: one group (GET / PUT); n >= 1: a run of n consecutive groups taken by GET_RUN, returned by PUT_RUN, mapped as one range */
};

static inline uint64_t
ps5_balloon_extent_bytes(const struct ps5_balloon_group *group)
{
    return (group->run_groups ? (uint64_t)group->run_groups : UINT64_C(1)) * PS5_BALLOON_GROUP_BYTES;
}

/* map / unmap cover `bytes` (a whole number of groups): runs of groups whose SDK offsets are consecutive are one SDK call. */
struct ps5_balloon_ops {
    int (*take)(void *, struct ps5_balloon_group *);
    int (*map)(void *, void *va, uint64_t bytes, uint64_t sdk_offset);
    int (*unmap)(void *, void *va, uint64_t bytes);
    int (*put)(void *, uint64_t, uint64_t);
    void *opaque;
    int (*take_run)(void *, struct ps5_balloon_group *, uint32_t groups);   /* optional: only a caller that takes runs */
    int (*put_run)(void *, uint64_t guest_off, uint32_t groups, uint64_t epoch);
};

/* TAKE `count` groups for one buffer at base + i * group (stops at the first refusal; the groups taken so far stay taken and must be retired).  A buffer is
 * a chain of 16 KiB groups of the guest's RAM at one contiguous GPU address: the GPU translates per page, so the pieces need no physical adjacency. */
static inline int
ps5_balloon_take_many(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t count, void *base, uint32_t *taken)
{
    *taken = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct ps5_balloon_group *group = &groups[i];
        const int rc = ops->take(ops->opaque, group);
        if (rc) return rc;
        group->taken = true;
        group->va = (uint8_t *)base + (uint64_t)i * PS5_BALLOON_GROUP_BYTES;
        ++*taken;
        if (!group->epoch || group->guest_off % PS5_BALLOON_GROUP_BYTES ||
            group->sdk_offset % PS5_BALLOON_GROUP_BYTES || group->pa % PS5_BALLOON_GROUP_BYTES)
            return -EINVAL;
    }
    return 0;
}

/* TAKE one run of `groups` consecutive groups, to be mapped at `base`.  The run is one entry: map and retire treat it as one extent. */
static inline int
ps5_balloon_take_run(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *group, uint32_t groups, void *base)
{
    if (!ops->take_run || !ops->put_run || !groups) return -EINVAL;
    group->run_groups = groups;
    const int rc = ops->take_run(ops->opaque, group, groups);
    if (rc) { group->run_groups = 0; return rc; }
    group->taken = true;
    group->va = base;
    if (!group->epoch || group->guest_off % PS5_BALLOON_GROUP_BYTES ||
        group->sdk_offset % PS5_BALLOON_GROUP_BYTES || group->pa % PS5_BALLOON_GROUP_BYTES)
        return -EINVAL;
    return 0;
}

/* A buffer's groups taken 2 MiB at a time: each full block is one run entry (one GET_RUN, one SDK mapping, one kernel record), the rest and every block the balloon has no
 * run for are single groups.  `groups` has room for `need` entries; *entries and *taken (groups) count what was taken, also on failure (it must be retired). */
#define PS5_BALLOON_BLOCK_GROUPS 128u
static inline int
ps5_balloon_take_blocks(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t need, void *base, uint32_t *entries, uint32_t *taken)
{
    bool runs = ops->take_run && ops->put_run;
    *entries = 0;
    *taken = 0;
    while (*taken < need) {
        struct ps5_balloon_group *group = &groups[*entries];
        uint8_t *at = (uint8_t *)base + (uint64_t)*taken * PS5_BALLOON_GROUP_BYTES;
        if (runs && need - *taken >= PS5_BALLOON_BLOCK_GROUPS) {
            const int rc = ps5_balloon_take_run(ops, group, PS5_BALLOON_BLOCK_GROUPS, at);
            if (group->taken) {
                ++*entries;
                *taken += PS5_BALLOON_BLOCK_GROUPS;
                if (rc) return rc;
            } else {
                runs = false;
            }
            continue;
        }
        uint32_t one = 0;
        const int rc = ps5_balloon_take_many(ops, group, 1, at, &one);
        *entries += one;
        *taken += one;
        if (rc) return rc;
    }
    return 0;
}

/* Map every taken group; a run whose SDK offsets are consecutive is mapped with one call.  No GPU work can be submitted until the entire buffer is mapped.  A
 * failed map leaves the groups before it mapped and every group's ownership token, so the rollback can retry a failed unmap/PUT. */
static inline int
ps5_balloon_map_many(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t count)
{
    for (uint32_t i = 0; i < count;) {
        uint32_t j = i + 1;
        uint64_t bytes = ps5_balloon_extent_bytes(&groups[i]);
        while (j < count && groups[j].sdk_offset == groups[j - 1].sdk_offset + ps5_balloon_extent_bytes(&groups[j - 1])) {
            bytes += ps5_balloon_extent_bytes(&groups[j]);
            j++;
        }
        const int rc = ops->map(ops->opaque, groups[i].va, bytes, groups[i].sdk_offset);
        if (rc) return rc;
        for (uint32_t k = i; k < j; k++) groups[k].mapped = true;
        i = j;
    }
    return 0;
}

/* Caller proves the marker passed every submission using the buffer, normally by the RADV deferred-free queue.  False is an absolute ban on unmap and PUT.
 * Unmaps each run of mapped groups with one call, then PUTs every taken group whose view is gone.  Idempotent: a refused unmap or PUT leaves exactly the
 * groups it names, and the first error is returned. */
static inline int
ps5_balloon_retire_many(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t count, bool retired)
{
    int first = 0;
    if (!retired) return -EBUSY;
    for (uint32_t i = 0; i < count;) {
        if (!groups[i].mapped) { i++; continue; }
        uint32_t j = i + 1;
        uint64_t bytes = ps5_balloon_extent_bytes(&groups[i]);
        while (j < count && groups[j].mapped) { bytes += ps5_balloon_extent_bytes(&groups[j]); j++; }
        const int rc = ops->unmap(ops->opaque, groups[i].va, bytes);
        if (rc) { if (!first) first = rc; }
        else for (uint32_t k = i; k < j; k++) groups[k].mapped = false;
        i = j;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!groups[i].taken || groups[i].mapped) continue;
        const int rc = groups[i].run_groups ? ops->put_run(ops->opaque, groups[i].guest_off, groups[i].run_groups, groups[i].epoch)
                                            : ops->put(ops->opaque, groups[i].guest_off, groups[i].epoch);
        if (rc) { if (!first) first = rc; }
        else groups[i].taken = false;
    }
    return first;
}

/* The GPU queue detaches completed loans under its short deferred mutex,
 * then visits this list after releasing both deferred and submit locks.
 * Refused SDK unmaps/core PUTs remain on the separate retry list; they do
 * not count toward the ordinary deferred-free cap or block later BO frees. */
struct ps5_balloon_retry_node {
    struct ps5_balloon_retry_node *next;
};

static inline struct ps5_balloon_retry_node *
ps5_balloon_retry_visit(struct ps5_balloon_retry_node *list,
                        bool (*retire)(struct ps5_balloon_retry_node *, void *), void *opaque)
{
    struct ps5_balloon_retry_node *failed = NULL;
    while (list) {
        struct ps5_balloon_retry_node *node = list;
        list = node->next;
        if (!retire(node, opaque)) {
            node->next = failed;
            failed = node;
        }
    }
    return failed;
}

/* Visit the SDK ranges that back bytes [off, off + len) of a balloon buffer, in order: `visit(data, offset_in_range, bytes, sdk_offset)` with offset_in_range counted from `off`.  The buffer is its
 * groups end to end (a group is 16 KiB, a run is one entry of run_groups groups); the 16 KiB pieces are not adjacent in the SDK's direct memory except where the core lent consecutive ones, so a
 * second mapping of the same pages (the PRT aperture of a sparse bind) is one call per maximal piece-adjacent range, never one physical address.  False when a visit refuses, the range
 * leaves the buffer, or a group in it is not taken.  Pure: no SDK call here (host-testable). */
static inline bool
ps5_balloon_visit_range(const struct ps5_balloon_group *groups, uint32_t count, uint64_t off, uint64_t len,
                        bool (*visit)(void *, uint64_t, uint64_t, uint64_t), void *data)
{
    uint64_t pos = 0, done = 0, run_off = 0, run_len = 0, run_sdk = 0;
    if (!groups || !len) return false;
    for (uint32_t i = 0; i < count && done < len; i++) {
        const uint64_t extent = ps5_balloon_extent_bytes(&groups[i]);
        const uint64_t from = off + done > pos ? off + done : pos;
        if (from >= pos + extent) { pos += extent; continue; }
        if (!groups[i].taken) return false;
        uint64_t bytes = pos + extent - from;
        if (bytes > len - done) bytes = len - done;
        const uint64_t sdk = groups[i].sdk_offset + (from - pos);
        if (run_len && sdk == run_sdk + run_len) {
            run_len += bytes;
        } else {
            if (run_len && !visit(data, run_off, run_len, run_sdk)) return false;
            run_off = done;
            run_len = bytes;
            run_sdk = sdk;
        }
        done += bytes;
        pos += extent;
    }
    if (done != len) return false;
    return visit(data, run_off, run_len, run_sdk);
}

#endif
