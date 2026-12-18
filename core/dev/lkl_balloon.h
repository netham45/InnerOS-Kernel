/* Internal virtio-balloon to donated-RAM ownership contract. */
#ifndef LKL_BALLOON_H
#define LKL_BALLOON_H
#include "lkl_dev.h"

struct lkl_balloon_owner {
    void *ctx;
    int (*check)(void *ctx, lkl_u64 frame_index, int inflate);
    int (*page)(void *ctx, lkl_u64 frame_index, int inflate);
    int (*get)(void *ctx, lkl_u64 requested_off, lkl_u64 *guest_off,
               lkl_u64 *epoch, lkl_u64 *sdk_offset, lkl_u64 *pa);
    int (*put)(void *ctx, lkl_u64 guest_off, lkl_u64 epoch);
    int (*bound)(void *ctx, void *td);
    /* Smallest balloon size (4 KiB pages) a shrink may ask the guest for without it reaching a lent page; NULL = 0 (core/dev/balloon_track.h). */
    lkl_u64 (*floor)(void *ctx, lkl_u32 batch);   /* batch: the most pages the guest driver pops per request (256; 512 with the runs feature) */
    /* Runs (optional; NULL = EINVAL): consecutive groups lent as one unit (LKL_BALLOON_GET_RUN / PUT_RUN / RUNS, counts in 16 KiB groups). */
    int (*get_run)(void *ctx, lkl_u64 groups, lkl_u64 *guest_off, lkl_u64 *epoch, lkl_u64 *sdk_offset, lkl_u64 *pa);
    int (*put_run)(void *ctx, lkl_u64 guest_off, lkl_u64 groups, lkl_u64 epoch);
    void (*runs)(void *ctx, lkl_u64 *longest, lkl_u64 *ready);
};

/* Add before guest start with an authenticated donated-RAM owner (PS5: donated-RAM boots; test blobs: lkl_dev_balloon_add_test). */
int lkl_dev_balloon_add(const struct lkl_balloon_owner *owner,
                        lkl_u64 ram_frames, int *id_out);
int lkl_dev_balloon_ctl(void *td, struct lkl_ctl_balloon_args *args);
/* Most recent guest-reported stats-vq entry (virtio tag), or ENXIO if absent. */
int lkl_dev_balloon_stat(lkl_u16 tag, lkl_u64 *value);
/* Cumulative rejected guest inflate requests; reset at device teardown. */
lkl_u32 lkl_dev_balloon_inflate_refused(void);
/* Target shrinks the guest-pressure policy made (the worker thread; see dev_balloon.c). */
lkl_u32 lkl_dev_balloon_pressure_events(void);
/* Of those, the hard ones (OOM kill, swap-in, direct-reclaim stalls, MemAvailable under half its floor), and inflations stopped by the guard. */
lkl_u32 lkl_dev_balloon_hard_events(void);
lkl_u32 lkl_dev_balloon_guard_stops(void);
/* Inflations the worker gave up on (no progress), and the ceiling a raise may reach (AIMD: halved by pressure, regrown 64 MiB per quiet 30 s). */
lkl_u32 lkl_dev_balloon_stuck_gives_up(void);
lkl_u32 lkl_dev_balloon_ceiling(void);
#if LKL_CORE_TEST
/* Test blobs: the same device over plain guest RAM, with pattern-checked pages (core/dev/dev_balloon.c test owner). */
int lkl_dev_balloon_add_test(lkl_u64 ram_frames, int no_floor, int *id_out);
lkl_u32 lkl_dev_balloon_test_corrupt(void);
lkl_u32 lkl_dev_balloon_test_verified(void);
lkl_u32 lkl_dev_balloon_test_quiesce(void);
int lkl_dev_balloon_test_pin(lkl_u64 off, lkl_u32 groups, int pin);
#endif
#endif
