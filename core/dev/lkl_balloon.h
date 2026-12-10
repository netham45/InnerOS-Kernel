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
};

/* Add before guest start with an authenticated donated-RAM owner. PS5
 * registers the device on donated-RAM boots; only GPU GET remains gated
 * until native SDK GPU mapping and revocation are proven. */
int lkl_dev_balloon_add(const struct lkl_balloon_owner *owner,
                        lkl_u64 ram_frames, int *id_out);
int lkl_dev_balloon_ctl(void *td, struct lkl_ctl_balloon_args *args);
/* Most recent guest-reported stats-vq entry (virtio tag), or ENXIO if absent. */
int lkl_dev_balloon_stat(lkl_u16 tag, lkl_u64 *value);
/* Cumulative rejected guest inflate requests; reset at device teardown. */
lkl_u32 lkl_dev_balloon_inflate_refused(void);
#endif
