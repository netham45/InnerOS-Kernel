/*
 * Stagnation logic of the virtqueue in-flight / lost-kick detector (dev_virtio.c dev_virtio_vq_watch).  Pure: no locks, no I/O, so a host test includes it alone.
 *
 * A split ring has three cursors (all u16, wrapping): avail (the driver's), last_avail (the next head the device takes) and used (the device's).
 *   unproc = avail - last_avail : posted by the driver, not yet taken by the device (a kick that never arrived, or a device whose queue stalled)
 *   owned  = last_avail - used  : taken by the device, not yet completed (a slow or lost completion)
 * "kick stuck": unproc != 0 and neither avail nor last_avail moved since the previous sample.
 * "done stuck": owned != 0 and used did not move since the previous sample.
 * The sample values may be torn (dev_virtio_queue_peek is lock-free); a torn read only resets or delays a stagnation, the next sample corrects it.
 */
#ifndef DEV_VQ_WATCH_H
#define DEV_VQ_WATCH_H

#define DEV_VQ_WATCH_FIRST_MS 2000ull           /* first report of a stagnation */
#define DEV_VQ_WATCH_SLOTS    64u

struct dev_vq_watch_st {
    const void *dev;                            /* 0 = free slot */
    unsigned int q;
    unsigned short avail, last_avail, used;
    int seen;                                   /* a previous sample exists */
    unsigned long long kick_since, done_since;  /* ns of the sample at which the stagnation began (0 = none) */
    unsigned int kick_rep, done_rep;            /* report steps already printed for the current stagnation */
};

/* Report ladder of a stagnation of `ms`: 0 below 2 s, then 1 at 2 s, 2 at 10 s, 3 at 60 s and one more step per further minute. */
static inline unsigned int dev_vq_watch_step(unsigned long long ms)
{
    return ms < DEV_VQ_WATCH_FIRST_MS ? 0u : ms < 10000ull ? 1u : ms < 60000ull ? 2u : 3u + (unsigned int)((ms - 60000ull) / 60000ull);
}

/* Feed one sample.  Returns a bit mask: 1 = kick stuck and a new report step was reached, 2 = done stuck and a new report step was reached.  *kick_ms / *done_ms get the
 * stagnation age in ms (0 when none). */
static inline unsigned int dev_vq_watch_sample(struct dev_vq_watch_st *s, unsigned short avail, unsigned short last_avail, unsigned short used,
                                               unsigned long long now_ns, unsigned long long *kick_ms, unsigned long long *done_ms)
{
    unsigned int rc = 0, step;
    int unproc = (unsigned short)(avail - last_avail) != 0, owned = (unsigned short)(last_avail - used) != 0;

    *kick_ms = *done_ms = 0;
    if (!s->seen || last_avail != s->last_avail || !unproc) {       /* the device took something (or nothing is posted): no stagnation; more posts do not hide a stalled device */
        s->kick_since = 0;
        s->kick_rep = 0;
    }
    if (!s->seen || used != s->used || !owned) {
        s->done_since = 0;
        s->done_rep = 0;
    }
    if (unproc && s->kick_since == 0)
        s->kick_since = now_ns;
    if (owned && s->done_since == 0)
        s->done_since = now_ns;
    s->seen = 1;
    s->avail = avail;
    s->last_avail = last_avail;
    s->used = used;
    if (s->kick_since != 0 && now_ns > s->kick_since) {
        *kick_ms = (now_ns - s->kick_since) / 1000000ull;
        step = dev_vq_watch_step(*kick_ms);
        if (step > s->kick_rep) {
            s->kick_rep = step;
            rc |= 1u;
        }
    }
    if (s->done_since != 0 && now_ns > s->done_since) {
        *done_ms = (now_ns - s->done_since) / 1000000ull;
        step = dev_vq_watch_step(*done_ms);
        if (step > s->done_rep) {
            s->done_rep = step;
            rc |= 2u;
        }
    }
    return rc;
}

#endif
