/*
 * ps5wl_donate.c - see ps5wl_donate.h.  Plain C (libc string only); every platform call through the ops table.
 */
#include <errno.h>
#include <string.h>

#include "lkl_core_abi.h"
#include "ps5wl_donate.h"

#define MIB (1ull << 20)

static void drop_views(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d)
{
    unsigned i, failures = 0;
    int first = 0;

    for (i = 0; i < d->n; i++)
        if (d->mapped & (1u << i)) {
            int rc = ops->unmap(d->ext[i].va, d->ext[i].len);
            if (rc != 0) {
                if (failures == 0)
                    first = rc;
                failures++;
            }
            d->mapped &= ~(1u << i);
        }
    if (failures)
        ops->log("ps5wl_donate: %u unmap failures (first rc=0x%x)",
                 failures, (unsigned)first);
}

int ps5wl_donation_release(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d)
{
    unsigned i, released_extents = 0;
    uint64_t released_bytes = 0;
    int first = 0;

    if (d->windowed) {
        if (d->donated)
            return -EBUSY; /* never release physical runs while the core owns them */
        if (d->window_owned) {
            int r = ops->unmap(d->window_va, d->window_len);
            if (r != 0)
                ops->log("ps5wl_donate: final window unmap rc=0x%x", (unsigned)r);
            d->window_owned = 0;
        }
        for (i = 0; i < d->n; i++) {
            int r = ops->release(d->ext[i].phys, d->ext[i].len);
            if (r != 0 && first == 0)
                first = -EIO;
            if (r == 0) {
                released_extents++;
                released_bytes += d->ext[i].len;
            }
        }
        ops->log("ps5wl_donate: released %u extent(s), %llu bytes of this windowed donation%s",
                 released_extents, (unsigned long long)released_bytes,
                 first ? " (release failed)" : "");
        memset(d, 0, sizeof(*d));
        return first;
    }
    drop_views(ops, d);
    for (i = 0; i < d->n; i++)
        if (d->allocated & (1u << i)) {
            const int r = ops->release(d->ext[i].phys, d->ext[i].len);

            if (r != 0 && first == 0)
                first = -EIO;
            if (r == 0) {
                released_bytes += d->ext[i].len;
                released_extents++;
            }
            d->allocated &= ~(1u << i);
        }
    ops->log("ps5wl_donate: released %u extent(s), %llu bytes of this donation%s",
             released_extents, (unsigned long long)released_bytes,
             first ? " (release failed)" : "");
    d->n = 0;
    d->total = 0;
    d->donated = 0;
    return first;
}

int ps5wl_donation_alloc(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d, unsigned mib, unsigned extent_mib)
{
    unsigned i, count;
    uint64_t left;

    memset(d, 0, sizeof(*d));
    if (mib < 32 || mib > 16384 || extent_mib < 2 || extent_mib > 1024 ||       /* 16 GiB: the 12 GiB desktop step with the page-table reserve (the windowed donation keeps its 4 GiB cap) */
        (extent_mib == 1024 && (mib & 1u) != 0))                               /* the DMAP donation is whole 2 MiB */
        return -EINVAL;
    count = (mib + extent_mib - 1) / extent_mib;
    if (count > PS5WL_DONATE_MAX_EXTENTS)
        return -EINVAL;
    left = (uint64_t)mib * MIB;
    for (i = 0; i < count; i++) {
        const size_t len = (size_t)(left < (uint64_t)extent_mib * MIB ? left : (uint64_t)extent_mib * MIB);
        const size_t align = len >= PS5WL_DMEM_ALIGN ? PS5WL_DMEM_ALIGN : 0x10000;
        int64_t phys = -1;
        void *va = NULL;
        int r = ops->alloc(len, align, &phys);

        if (r != 0) {
            ops->log("ps5wl_donate: AllocateDirectMemory(%zu MiB, extent %u/%u) failed: 0x%x", len >> 20, i + 1, count, (unsigned)r);
            d->n = i;
            (void)ps5wl_donation_release(ops, d);
            return -ENOMEM;
        }
        d->ext[i].phys = phys;
        d->ext[i].len = len;
        d->ext[i].va = NULL;
        d->n = i + 1;
        d->allocated |= 1u << i;
        if (extent_mib == 1024) {
            /* GiB extents are the DMAP donation: the core switches the DMAP over it to write-back in 2 MiB units (Sony's pmap_change_attr) and needs ONE 2 MiB-aligned, physically contiguous run.
             * Check before anything is mapped or donated. */
            const int64_t expect = i == 0 ? phys : d->ext[i - 1].phys + (int64_t)d->ext[i - 1].len;

            if (((uint64_t)phys & (PS5WL_DMEM_ALIGN - 1)) != 0 || phys != expect) {
                ops->log("ps5wl_donate: extent %u phys=0x%llx is not 2 MiB aligned / not contiguous with the previous one (expected 0x%llx): releasing the donation before DONATE",
                         i + 1, (unsigned long long)(uint64_t)phys, (unsigned long long)(uint64_t)expect);
                (void)ps5wl_donation_release(ops, d);
                return -ENOMEM;
            }
        }
        r = ops->map(&va, len, phys, len >= PS5WL_DMEM_ALIGN ? PS5WL_DMEM_ALIGN : 0x10000);
        if (r != 0 || va == NULL) {
            ops->log("ps5wl_donate: MapDirectMemory(%zu MiB, extent %u/%u) failed: 0x%x", len >> 20, i + 1, count, (unsigned)r);
            (void)ps5wl_donation_release(ops, d);
            return -ENOMEM;
        }
        d->ext[i].va = va;
        ops->log("ps5wl_donate: extent %u phys=0x%llx len=0x%zx va=%p",
                 i + 1, (unsigned long long)(uint64_t)phys, len, va);
        d->mapped |= 1u << i;
        d->total += len;
        left -= len;
    }
    ops->log("ps5wl_donate: %u extent(s), %llu MiB of direct memory allocated and mapped", d->n, (unsigned long long)(d->total >> 20));
    return 0;
}

int ps5wl_donation_alloc_window(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d,
                               unsigned mib, unsigned extent_mib)
{
    uint64_t left;
    unsigned count;

    memset(d, 0, sizeof(*d));
    if (!ops->reserve || !ops->map_fixed || mib < 32 || mib > 4096 ||
        extent_mib < 2 || extent_mib > 256)
        return -EINVAL;
    count = (mib + extent_mib - 1) / extent_mib;
    if (count > PS5WL_DONATE_MAX_RUNS)
        return -EINVAL;
    d->windowed = 1;
    left = (uint64_t)mib * MIB;
    for (unsigned i = 0; i < count; i++) {
        size_t len = (size_t)(left < (uint64_t)extent_mib * MIB ?
                              left : (uint64_t)extent_mib * MIB);
        size_t align = len >= PS5WL_DMEM_ALIGN ? PS5WL_DMEM_ALIGN : 0x10000;
        int64_t phys = -1;
        int r = ops->alloc(len, align, &phys);
        if (r != 0) {
            ops->log("ps5wl_donate: AllocateDirectMemory(%zu MiB, extent %u/%u) failed: 0x%x",
                     len >> 20, i + 1, count, (unsigned)r);
            (void)ps5wl_donation_release(ops, d);
            return -ENOMEM;
        }
        d->ext[i].phys = phys;
        d->ext[i].len = len;
        d->n++;
        d->total += len;
        left -= len;
    }
    ops->log("ps5wl_donate: %u extent(s), %llu MiB allocated unmapped for one-extent VA window",
             d->n, (unsigned long long)(d->total >> 20));
    return 0;
}

int ps5wl_donation_arena_step(const struct ps5wl_dmem_ops *ops, unsigned step)
{
    struct lkl_ctl_ram_args a;
    int e;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_ARENA;
    a.count = step;
    e = ops->ctl(LKL_CTL_RAM, &a);
    ops->log("ps5wl_donate: ARENA step %u rc=%d taken=%llx", step, e, (unsigned long long)a.taken);
    return e;
}

static void window_drop(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d)
{
    if (d->window_owned) {
        int r = ops->unmap(d->window_va, d->window_len);
        if (r != 0)
            ops->log("ps5wl_donate: window unmap rc=0x%x; VA will not be reused",
                     (unsigned)r);
    }
    d->window_owned = 0;
    d->window_va = NULL;
    d->window_len = 0;
}

static int window_rollback(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d,
                           int error)
{
    window_drop(ops, d);
    if (d->donated && ps5wl_donation_return(ops, d) != 0) {
        ops->log("ps5wl_donate: partial-window RETURN failed; keeping physical runs for process-exit cleanup");
        return -EBUSY;
    }
    (void)ps5wl_donation_release(ops, d);
    return error;
}

static int donate_windows(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d,
                          unsigned flags)
{
    uint64_t cumulative = 0;
    unsigned previous_runs = 0;

    if (d->n == 0 || d->donated || !ops->reserve || !ops->map_fixed)
        return -EINVAL;
    for (unsigned i = 0; i < d->n; i++) {
        struct lkl_ctl_ram_args a;
        size_t len = d->ext[i].len;
        size_t align = len >= PS5WL_DMEM_ALIGN ? PS5WL_DMEM_ALIGN : 0x10000;
        void *at = NULL;
        int rc;

        if (d->window_owned && d->window_len != len)
            window_drop(ops, d); /* last extent may be shorter than the reusable window */
        if (d->window_owned) {
            at = d->window_va; /* reserve succeeded at this exact VA on the prior batch */
            rc = ops->map_fixed(&at, len, d->ext[i].phys, align);
            if (rc != 0 || at != d->window_va) {
                ops->log("ps5wl_donate: fixed map window %u/%u refused rc=0x%x",
                         i + 1, d->n, (unsigned)rc);
                return window_rollback(ops, d, -ENOMEM);
            }
        } else {
            rc = ops->map(&at, len, d->ext[i].phys, align);
            if (rc != 0 || at == NULL) {
                ops->log("ps5wl_donate: fresh map window %u/%u refused rc=0x%x",
                         i + 1, d->n, (unsigned)rc);
                return window_rollback(ops, d, -ENOMEM);
            }
            d->window_va = at;
            d->window_len = len;
            d->window_owned = 1;
        }
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAM_DONATE;
        a.flags = flags;
        a.count = 1;
        a.ext[0].va = (uint64_t)(uintptr_t)d->window_va;
        a.ext[0].len = len;
        a.ext[0].sdk_offset = (uint64_t)d->ext[i].phys;
        a.ext[0].sdk_valid = 1;
        rc = ops->ctl(LKL_CTL_RAM, &a);
        ops->log("ps5wl_donate: window %u/%u DONATE rc=%d donated=%llx nruns=%u why=%u",
                 i + 1, d->n, rc, (unsigned long long)a.donated, a.nruns, a.why);
        if (rc != 0)
            return window_rollback(ops, d, rc);
        d->donated = 1;
        cumulative += len;
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAM_QUERY;
        rc = ops->ctl(LKL_CTL_RAM, &a);
        if (rc != 0 || a.donated != cumulative || a.taken != 0 ||
            a.nruns <= previous_runs || a.nruns > PS5WL_DONATE_MAX_RUNS) {
            ops->log("ps5wl_donate: window QUERY mismatch rc=%d expected=%llu live=%llu runs=%u prev=%u",
                     rc, (unsigned long long)cumulative, (unsigned long long)a.donated,
                     a.nruns, previous_runs);
            return window_rollback(ops, d, rc != 0 ? rc : -EIO);
        }
        previous_runs = a.nruns;
        if (i + 1 < d->n && d->ext[i + 1].len == len) {
            at = d->window_va;
            rc = ops->reserve(&at, len, 0x4000);
            if (rc == 0 && at == d->window_va)
                continue; /* reservation belongs to us; next fixed map cannot clobber another VMA */
            ops->log("ps5wl_donate: window re-reserve refused rc=0x%x; using fresh VA next",
                     (unsigned)rc);
        }
        window_drop(ops, d);
    }
    ops->log("ps5wl_donate: windowed %u extent(s), %llu MiB in %u physical runs",
             d->n, (unsigned long long)(cumulative >> 20), previous_runs);
    return 0;
}

int ps5wl_donation_donate(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d)
{
    return ps5wl_donation_donate_ex(ops, d, 0);
}

int ps5wl_donation_donate_ex(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d, unsigned flags)
{
    struct lkl_ctl_ram_args a;
    unsigned i;
    int e;

    if (d->windowed)
        return donate_windows(ops, d, flags);
    if (d->n == 0 || d->donated)
        return -EINVAL;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = d->n;
    a.flags = flags;
    for (i = 0; i < d->n; i++) {
        a.ext[i].va = (uint64_t)(uintptr_t)d->ext[i].va;
        a.ext[i].len = d->ext[i].len;
        a.ext[i].sdk_offset = (uint64_t)d->ext[i].phys;
        a.ext[i].sdk_valid = 1;
    }
    e = ops->ctl(LKL_CTL_RAM, &a);
    ops->log("ps5wl_donate: LKL_CTL_RAM DONATE rc=%d donated=%llx nruns=%u why=%u at %llx", e, (unsigned long long)a.donated, a.nruns, a.why, (unsigned long long)a.why_va);
    if (e != 0) {
        (void)ps5wl_donation_release(ops, d);
        return e;
    }
    d->donated = 1;
    /* the core has recorded the physical runs: this process keeps no second cacheable view of memory the guest is about to own */
    drop_views(ops, d);
    return 0;
}

int ps5wl_donation_return(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d)
{
    struct lkl_ctl_ram_args a;
    int e;

    if (!d->donated)
        return 0;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_RETURN;
    e = ops->ctl(LKL_CTL_RAM, &a);
    ops->log("ps5wl_donate: LKL_CTL_RAM RETURN rc=%d donated=%llx taken=%llx nruns=%u", e, (unsigned long long)a.donated, (unsigned long long)a.taken, a.nruns);
    if (e != 0)
        return e;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_QUERY;
    e = ops->ctl(LKL_CTL_RAM, &a);
    if (e != 0 || a.donated != 0 || a.nruns != 0 || a.taken != 0) {
        ops->log("ps5wl_donate: QUERY after RETURN: rc=%d donated=%llx taken=%llx nruns=%u (not empty)", e, (unsigned long long)a.donated, (unsigned long long)a.taken, a.nruns);
        return e != 0 ? e : -EBUSY;
    }
    d->donated = 0;
    return 0;
}
