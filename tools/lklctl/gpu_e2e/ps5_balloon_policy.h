/* SPDX-License-Identifier: MIT */
/*
 * ps5_balloon_policy.h - gpud's half of the guest balloon (docs/PS5_GPU_BALLOON.md): what size the balloon should be, from the host's GPU-memory pressure.
 *
 * Two threads own two jobs (user ruling 2026-12-07).  This policy, in gpud's thread, RAISES the balloon's target and holds a STANDING RESERVE of inflated
 * groups the buffer allocator can lend at once; a RADV allocation does not depend on this thread being fast: it waits for the guest to inflate only a bounded
 * time (Mesa 0128: 600 ms until the core's kept target shows a refusal, 3 s at most), and the first buffer that found nothing ready used to be the one that killed the
 * Venus ring (BL4's first frame).  The core's balloon worker LOWERS the target under guest pressure and clamps every request (cap, floor under
 * lent groups, hold after pressure); this policy only reads what the core did and backs off.
 *
 * The reserve is sized by how little the direct pool has left: a title that has taken its budget leaves nothing for the driver's own small buffers
 * (descriptor pools, uploads, command chunks) and those come out of the reserve.  Pure functions of their inputs, so the host test runs every transition.
 */
#ifndef PS5_BALLOON_POLICY_H
#define PS5_BALLOON_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PS5_BALLOON_MIB UINT64_C(1048576)
#define PS5_BALLOON_PAGE_BYTES UINT64_C(4096)

/* Reserve (held, not lent) by how much direct memory is free. */
#define PS5_BALLOON_RESERVE_BASE   (256 * PS5_BALLOON_MIB)    /* the standing floor: plenty of direct memory, a live Venus context or none.  A game's first allocations come within milliseconds of its context, long before a guest can inflate */
#define PS5_BALLOON_RESERVE_IDLE   PS5_BALLOON_RESERVE_BASE
#define PS5_BALLOON_RESERVE_LOW    (384 * PS5_BALLOON_MIB)    /* below PS5_BALLOON_FREE_LOW */
#define PS5_BALLOON_RESERVE_TIGHT  (512 * PS5_BALLOON_MIB)    /* below PS5_BALLOON_FREE_TIGHT */
#define PS5_BALLOON_RESERVE_DRY    (1024 * PS5_BALLOON_MIB)   /* below PS5_BALLOON_FREE_DRY */
#define PS5_BALLOON_RESERVE_MAX    (2048 * PS5_BALLOON_MIB)   /* after starvation, or a pool draining fast: device-local overflow of large buffers goes to the balloon (the core caps it at a quarter of the guest's RAM) */
#define PS5_BALLOON_FREE_LOW       (2048 * PS5_BALLOON_MIB)
#define PS5_BALLOON_FREE_TIGHT     (1024 * PS5_BALLOON_MIB)
#define PS5_BALLOON_FREE_DRY       (256 * PS5_BALLOON_MIB)
/* Partly inflated groups are unusable: ask for a sixteenth more than the reserve. */
#define PS5_BALLOON_DUST_NUM 17u
#define PS5_BALLOON_DUST_DEN 16u
#define PS5_BALLOON_IDLE_MS        30000u   /* no live context for this long: give the reserve back */
#define PS5_BALLOON_CALM_MS        10000u   /* free memory above PS5_BALLOON_FREE_LOW for this long before the reserve shrinks */
#define PS5_BALLOON_LOWER_STEP     (64 * PS5_BALLOON_MIB)
#define PS5_BALLOON_LOWER_EVERY_MS 2000u
#define PS5_BALLOON_BOOST_MS       60000u   /* a starved allocation keeps the reserve up this long */
#define PS5_BALLOON_CLAMP_RETRY_MS 10000u   /* the core refused a raise (guest pressure hold): ask again after this */
#define PS5_BALLOON_HORIZON_MS     30000u   /* hold what the pool's measured drain would take in this long (Borderlands 4: ~2 GiB in 90 s = 23 MiB/s -> 700 MiB) */
#define PS5_BALLOON_STARVED_MS     60000u   /* allocations the balloon could not serve: the TARGETs of this long are flagged STARVED (the core lets the GPU win over its guest protections, LKL_BALLOON_F_STARVED) */
#define PS5_BALLOON_REASSERT_MS    5000u    /* while starved and the guest has not inflated to the target yet, the same TARGET is sent again this often: the core's own starved window is short */

struct ps5_balloon_policy_in {
    uint64_t now_ms;
    uint64_t direct_free_bytes;     /* free direct memory of the pool (ps5wl_radv_direct_free_total) */
    bool free_exact;                /* false: the walk gave up (more than its 64 pieces) and the bytes are only a lower bound: a pool that fragmented is a tight one */
    uint64_t lent_bytes;            /* groups on loan to buffers right now (ps5wl_radv_balloon_lent_bytes) */
    uint64_t target_pages;          /* the core's QUERY: current target and what the guest holds, in 4 KiB pages */
    uint64_t actual_pages;
    uint64_t starved_bytes;         /* bytes buffer allocations asked of the balloon and did not get since the last step */
    unsigned contexts;              /* live Venus contexts */
};

struct ps5_balloon_policy {
    uint64_t reserve_bytes;         /* the reserve the last decision asked for */
    uint64_t boost_bytes, boost_until_ms;
    uint64_t calm_since_ms;         /* 0 = free memory is not calm */
    uint64_t idle_since_ms;         /* 0 = a context is live */
    uint64_t retry_ms;              /* no raise before this time */
    uint64_t lowered_ms;            /* time of the last step down */
    uint64_t asked_pages;           /* what the last TARGET asked for */
    uint64_t starved_until_ms, starved_sent_ms;   /* the GPU is starved until / the last TARGET that was sent while it was */
    bool raise_pending;             /* the last TARGET was a raise whose outcome the next tick reads */
    unsigned clamp_streak;          /* consecutive raises the core clamped (the guest is under pressure): the retry window doubles, up to 8x */
    uint64_t last_free, last_ms;    /* the previous exact sample of the free pool */
    uint64_t drain_bps;             /* smoothed rate at which the free pool shrinks, bytes per second */
    bool have_asked;
};

static inline uint64_t
ps5_balloon_policy_reserve(uint64_t direct_free_bytes)
{
    if (direct_free_bytes < PS5_BALLOON_FREE_DRY)
        return PS5_BALLOON_RESERVE_DRY;
    if (direct_free_bytes < PS5_BALLOON_FREE_TIGHT)
        return PS5_BALLOON_RESERVE_TIGHT;
    if (direct_free_bytes < PS5_BALLOON_FREE_LOW)
        return PS5_BALLOON_RESERVE_LOW;
    return PS5_BALLOON_RESERVE_BASE;
}

static inline uint64_t
ps5_balloon_policy_pages(uint64_t lent_bytes, uint64_t reserve_bytes)
{
    const uint64_t held = (reserve_bytes * PS5_BALLOON_DUST_NUM + PS5_BALLOON_DUST_DEN - 1) / PS5_BALLOON_DUST_DEN;
    return (lent_bytes + held + PS5_BALLOON_PAGE_BYTES - 1) / PS5_BALLOON_PAGE_BYTES;
}

/* One policy tick.  Returns true when the balloon's target should be set to *want_pages. */
static inline bool
ps5_balloon_policy_step(struct ps5_balloon_policy *p, const struct ps5_balloon_policy_in *in, uint64_t *want_pages)
{
    uint64_t reserve = ps5_balloon_policy_reserve(in->direct_free_bytes);

    if (!in->free_exact && reserve < PS5_BALLOON_RESERVE_TIGHT)
        reserve = PS5_BALLOON_RESERVE_TIGHT;

    /* The core clamped the last request (cap, guest pressure hold): the target it keeps is below what was asked. */
    if (p->raise_pending && in->target_pages < p->asked_pages) {
        const unsigned shift = p->clamp_streak < 3 ? p->clamp_streak : 3;

        p->retry_ms = in->now_ms + ((uint64_t)PS5_BALLOON_CLAMP_RETRY_MS << shift);
        p->clamp_streak++;
        p->asked_pages = in->target_pages;
    } else if (p->raise_pending) {
        p->clamp_streak = 0;
    }
    p->raise_pending = false;
    /* How fast is the pool draining?  Two exact samples; a rise or a quiet pool decays the rate. */
    if (in->free_exact) {
        if (p->last_ms != 0 && in->now_ms > p->last_ms) {
            const uint64_t dt = in->now_ms - p->last_ms;
            const uint64_t drop = in->direct_free_bytes < p->last_free ? p->last_free - in->direct_free_bytes : 0;
            const uint64_t instant = drop / dt * 1000u;
            p->drain_bps = (3 * p->drain_bps + instant) / 4;
        }
        p->last_free = in->direct_free_bytes;
        p->last_ms = in->now_ms;
    } else {
        p->last_ms = 0;
    }
    if (in->contexts != 0 && p->drain_bps * (PS5_BALLOON_HORIZON_MS / 1000u) > reserve)
        reserve = p->drain_bps * (PS5_BALLOON_HORIZON_MS / 1000u) > PS5_BALLOON_RESERVE_MAX ? PS5_BALLOON_RESERVE_MAX
                                                                                           : p->drain_bps * (PS5_BALLOON_HORIZON_MS / 1000u);
    if (in->contexts != 0)
        p->idle_since_ms = 0;
    else if (p->idle_since_ms == 0)
        p->idle_since_ms = in->now_ms ? in->now_ms : 1;
    if (in->starved_bytes != 0) {
        /* A buffer that could not be served is waiting NOW: the backoff after earlier clamps (the guest under pressure before the GPU needed anything) does not apply to a starved TARGET, which the
         * core takes past its protections.  Without this a streak of clamps made a starved raise wait up to 80 s. */
        p->retry_ms = 0;
        p->clamp_streak = 0;
        uint64_t boost = p->reserve_bytes + (2 * in->starved_bytes > 64 * PS5_BALLOON_MIB ? 2 * in->starved_bytes : 64 * PS5_BALLOON_MIB);

        p->boost_bytes = boost > PS5_BALLOON_RESERVE_MAX ? PS5_BALLOON_RESERVE_MAX : boost;
        p->boost_until_ms = in->now_ms + PS5_BALLOON_BOOST_MS;
    }
    if (in->now_ms < p->boost_until_ms && p->boost_bytes > reserve)
        reserve = p->boost_bytes;
    if (in->free_exact && in->direct_free_bytes >= PS5_BALLOON_FREE_LOW) {
        if (p->calm_since_ms == 0)
            p->calm_since_ms = in->now_ms ? in->now_ms : 1;
    } else {
        p->calm_since_ms = 0;
    }
    if (in->contexts == 0) {
        /* Nothing is allocating: keep what is held, then give all of it back. */
        const bool idle = p->idle_since_ms != 0 && in->now_ms - p->idle_since_ms >= PS5_BALLOON_IDLE_MS;

        reserve = idle ? 0 : (p->reserve_bytes < reserve ? p->reserve_bytes : reserve);
        /* Never below a standing floor: the first allocations of a game that starts find groups ready.  The RADV allocator never waits for the guest, and the
         * balloon's observed life (BL4, SotTR) was a reserve raised a tick after the context, inflating while the first big buffers already failed. */
        if (reserve < PS5_BALLOON_RESERVE_IDLE)
            reserve = PS5_BALLOON_RESERVE_IDLE;
    }
    {
        const uint64_t floor_pages = ps5_balloon_policy_pages(in->lent_bytes, 0);
        uint64_t pages = ps5_balloon_policy_pages(in->lent_bytes, reserve);

        if (pages > in->target_pages) {                    /* raise: at once, unless the core just refused one */
            if (in->now_ms < p->retry_ms)
                return false;
            p->reserve_bytes = reserve;
            p->asked_pages = *want_pages = pages;
            p->have_asked = true;
            p->raise_pending = true;
            return true;
        }
        /* Lower: only when memory has been calm (or nothing is running), a step at a time, never below what is lent. */
        if (pages < in->target_pages &&
            ((in->contexts == 0 && reserve <= PS5_BALLOON_RESERVE_IDLE && p->idle_since_ms != 0 && in->now_ms - p->idle_since_ms >= PS5_BALLOON_IDLE_MS) ||
             (p->calm_since_ms != 0 && in->now_ms - p->calm_since_ms >= PS5_BALLOON_CALM_MS)) &&
            in->now_ms - p->lowered_ms >= PS5_BALLOON_LOWER_EVERY_MS) {
            const uint64_t step = PS5_BALLOON_LOWER_STEP / PS5_BALLOON_PAGE_BYTES;
            uint64_t next = in->target_pages > pages + step ? in->target_pages - step : pages;

            if (next < floor_pages)
                next = floor_pages;
            p->reserve_bytes = reserve;
            p->lowered_ms = in->now_ms;
            p->asked_pages = *want_pages = next;
            p->have_asked = true;
            return next != in->target_pages;
        }
        p->reserve_bytes = reserve;
    }
    return false;
}

/* One poll of the policy thread, over the things it reads and sets, so the retry behaviour is host-tested: the core's QUERY fails until the guest has booted (no
 * balloon device yet, or no BIND yet) and the poll just returns; it never gives up, the next tick asks again.  `*last_rc` is the last QUERY result the caller
 * reported; `note` is called with the QUERY result when it changes and with each TARGET it sets. */
struct ps5_balloon_io {
    void *ctx;
    int (*query)(void *ctx, uint64_t *target_pages, uint64_t *actual_pages);               /* the core's QUERY: 0 or an error */
    int (*set_target)(void *ctx, uint64_t want_pages, uint64_t *kept_pages);               /* the core's TARGET */
    uint64_t (*free_bytes)(void *ctx, bool *exact);                                        /* the direct pool's free bytes; exact=false: a lower bound */
    uint64_t (*lent_bytes)(void *ctx);
    uint64_t (*starved_bytes)(void *ctx);                                                  /* read and cleared */
    unsigned (*contexts)(void *ctx);
    uint64_t (*now_ms)(void *ctx);
    void (*note)(void *ctx, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in);
    void (*starved)(void *ctx, bool starved);                                              /* optional: whether the next TARGET carries the STARVED flag (set before every set_target) */
};

static inline void
ps5_balloon_policy_poll(struct ps5_balloon_policy *p, const struct ps5_balloon_io *io, int *last_rc)
{
    struct ps5_balloon_policy_in in = {0};
    bool exact = false;
    in.direct_free_bytes = io->free_bytes(io->ctx, &exact);
    in.free_exact = exact;
    const int qrc = io->query(io->ctx, &in.target_pages, &in.actual_pages);
    if (qrc != *last_rc) {
        io->note(io->ctx, "query", qrc, in.target_pages, in.actual_pages, &in);
        *last_rc = qrc;
    }
    if (qrc != 0)
        return;                          /* no balloon yet: ask again next tick */
    in.now_ms = io->now_ms(io->ctx);
    in.lent_bytes = io->lent_bytes(io->ctx);
    in.starved_bytes = io->starved_bytes(io->ctx);
    in.contexts = io->contexts(io->ctx);
    if (in.starved_bytes != 0)
        p->starved_until_ms = in.now_ms + PS5_BALLOON_STARVED_MS;
    const bool starved = in.now_ms < p->starved_until_ms;
    if (io->starved)
        io->starved(io->ctx, starved);
    uint64_t want = 0, kept = 0;
    bool send = ps5_balloon_policy_step(p, &in, &want);
    if (!send && starved && p->have_asked && in.actual_pages < p->asked_pages && in.now_ms - p->starved_sent_ms >= PS5_BALLOON_REASSERT_MS) {
        want = p->asked_pages;           /* nothing new to ask, but the guest is still inflating a target the core has to keep honouring while the GPU is short */
        send = true;
    }
    if (send) {
        const int rc = io->set_target(io->ctx, want, &kept);
        if (starved)
            p->starved_sent_ms = in.now_ms;
        io->note(io->ctx, "target", rc, want, kept, &in);
    }
}

#endif
