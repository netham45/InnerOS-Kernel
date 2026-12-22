/* Host test of core/dev/balloon_track.h: queue order, epochs, and the deflate property against a model of the Linux driver's balloon list.
 *
 * The model is virtio_balloon.c as built here with F_LKL_KEEP: inflated pages are enqueued at the head of the list, a deflate takes from the head, and a page the
 * host reports as lent goes back to the tail while the next one is taken.  The property: a shrink to any size from bt_floor() up is reached, whatever groups are
 * on loan and however old the loans are, and no lent page is ever released. */
#include "balloon_track.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define GROUPS 2048u

static void fresh(struct bt *t, struct bt_group *g)
{
    for (unsigned i = 0; i < GROUPS; i++)
        bt_group_clear(&g[i]);
    memset(t, 0, sizeof(*t));
    bt_start(t, g, GROUPS);
}

static void basic(void)
{
    struct bt t;
    static struct bt_group g[GROUPS];
    bt_u64 at, group;

    fresh(&t, g);
    CHECK(bt_page_check(&t, 0, 2) == BT_E_INVAL);
    CHECK(bt_page_check(&t, (bt_u64)GROUPS * 4, 1) == BT_E_INVAL);
    CHECK(bt_page_check(&t, 0, 0) == BT_E_INVAL);                 /* never inflated */
    /* groups 3, 1, 2 complete in that order: oldest first, not by index */
    for (bt_u64 gi = 3, n = 0; n < 3; n++, gi = n == 1 ? 1 : 2)
        for (unsigned k = 0; k < 4; k++)
            CHECK(bt_page(&t, gi * 4 + k, 1, 1) == 0);
    CHECK(t.ready_count == 3 && t.inflated_pages == 12);
    CHECK(bt_page(&t, 4, 1, 1) == BT_E_EXIST);
    CHECK(bt_pick(&t, ~0ull, &at) == 0 && at == 3);
    CHECK(bt_pick(&t, 2, &at) == 0 && at == 2);                   /* a named group, not the head */
    CHECK(bt_pick(&t, 7, &at) == BT_E_BUSY);                      /* not ready */
    CHECK(bt_floor(&t) == 0);
    {
        const bt_u32 e3 = bt_lend(&t, 3);

        CHECK(e3 == 1 && t.lent == 1 && t.ready_count == 2);
        CHECK(bt_floor(&t) == 4);                                 /* the pages on loan, however deep they were inflated */
        CHECK(bt_page_check(&t, 12, 0) == BT_E_BUSY);             /* a lent page cannot be deflated */
        CHECK(bt_page(&t, 12, 0, 1) == BT_E_BUSY);
        CHECK(bt_pick(&t, ~0ull, &at) == 0 && at == 1);
        CHECK(bt_put(&t, 3, e3 + 1) == BT_E_INVAL);               /* stale epoch */
        CHECK(bt_put(&t, 2, e3) == BT_E_INVAL);                   /* not lent */
        CHECK(bt_put(&t, 3, e3) == 0 && bt_put(&t, 3, e3) == BT_E_INVAL);
        CHECK(t.lent == 0 && bt_floor(&t) == 0);
        CHECK(bt_pick(&t, ~0ull, &at) == 0 && at == 3);           /* a returned group is the oldest again */
    }
    /* deflating one page of a ready group removes it from the queue; completing it again requeues at the tail */
    CHECK(bt_page(&t, 5, 0, 1) == 0 && !g[1].ready && t.ready_count == 2);
    CHECK(bt_page(&t, 5, 1, 1) == 0 && g[1].ready && t.ready_tail == 2);
    /* lendable == 0 (a group on a non-SDK run) is counted but never queued */
    for (unsigned k = 0; k < 4; k++)
        CHECK(bt_page(&t, 40 * 4 + k, 1, 0) == 0);
    CHECK(!g[40].ready && g[40].inflated == 15 && bt_pick(&t, 40, &group) == BT_E_BUSY);
    /* epochs are never recycled, and exhaustion refuses instead of wrapping */
    t.epoch = 0xfffffffeu;
    CHECK(bt_pick(&t, ~0ull, &at) == 0);
    CHECK(bt_lend(&t, at) == 0xffffffffu);
    CHECK(bt_pick(&t, ~0ull, &group) == BT_E_BUSY);
    t.draining = 1;
    t.epoch = 0;
    CHECK(bt_pick(&t, ~0ull, &group) == BT_E_BUSY);               /* HALT: no new loans */
    bt_stop(&t);
    CHECK(bt_page_check(&t, 0, 1) == BT_E_NOTSUP && bt_pick(&t, ~0ull, &group) == BT_E_NOTSUP && bt_floor(&t) == 0);
}

static unsigned long long rng = 88172645463325252ull;
static unsigned rnd(unsigned n)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (unsigned)(rng % n);
}

/* One random schedule.  Returns the number of pages a shrink to the floor or above failed to release (the property: none). */
static unsigned schedule(void)
{
    struct bt t;
    static struct bt_group g[GROUPS];
    static unsigned list[GROUPS * 4];                               /* the balloon list as a ring: head = newest */
    static unsigned long lent_list[GROUPS];
    unsigned head = 0, depth = 0, next_frame = 0, short_by = 0, loans = 0;
#define AT(i) list[(head + (i)) % (GROUPS * 4)]

    fresh(&t, g);
    for (int step = 0; step < 400; step++) {
        switch (rnd(4)) {
        case 0: {                                                   /* the driver inflates a batch */
            unsigned n = 1 + rnd(256), batch[256];

            if (next_frame + n > GROUPS * 4)
                break;
            for (unsigned i = 0; i < n; i++)
                batch[i] = next_frame + i;
            /* fill_balloon pushes then pops a local list (the batch reverses), then enqueues each at the head */
            for (unsigned i = n; i-- > 0;) {
                CHECK(bt_page(&t, batch[i], 1, 1) == 0);
                head = (head + GROUPS * 4 - 1) % (GROUPS * 4);
                list[head] = batch[i];
                depth++;
            }
            next_frame += n;
            break;
        }
        case 1: {                                                   /* gpud lends the oldest groups */
            bt_u64 at;
            unsigned n = 1 + rnd(8);

            while (n-- && bt_pick(&t, ~0ull, &at) == 0) {
                bt_lend(&t, at);
                lent_list[loans++] = at;
            }
            break;
        }
        case 2: {                                                   /* gpud returns one loan, any one */
            if (loans != 0 && rnd(2)) {
                const unsigned k = rnd(loans);
                const bt_u64 i = lent_list[k];

                CHECK(bt_put(&t, i, g[i].epoch) == 0);
                lent_list[k] = lent_list[--loans];
            }
            break;
        }
        default: {                                                  /* the host shrinks to a size from the floor up */
            const unsigned floor = (unsigned)bt_floor(&t);
            const unsigned want = floor + rnd(depth - floor + 1);
            unsigned tries = 2 * depth;

            while (depth > want && tries--) {
                const unsigned f = AT(0);
                const int e = bt_page(&t, f, 0, 1);

                head = (head + 1) % (GROUPS * 4);
                if (e == BT_E_BUSY)
                    AT(depth - 1) = f;                              /* lent: back at the tail */
                else {
                    CHECK(e == 0);
                    depth--;
                }
            }
            short_by += depth - want;
            for (unsigned k = 0; k < loans; k++)
                CHECK(g[lent_list[k]].inflated == 15 && g[lent_list[k]].lent);
            break;
        }
        }
    }
#undef AT
    return short_by;
}

/* Runs: consecutive groups lent as one unit under one epoch; a pin (a registered export) blocks every way back. */
static void runs(void)
{
    struct bt t;
    static struct bt_group g[GROUPS];
    bt_u64 first = 0;
    bt_u32 longest, ready, epoch;

    fresh(&t, g);
    for (bt_u64 gi = 20; gi-- > 0;)                               /* groups 19..0 complete in descending order, as a 2 MiB block does */
        for (unsigned k = 0; k < 4; k++)
            CHECK(bt_page(&t, gi * 4 + k, 1, 1) == 0);
    for (bt_u64 gi = 24; gi < 30; gi++)                           /* a second stretch, 24..29 */
        for (unsigned k = 0; k < 4; k++)
            CHECK(bt_page(&t, gi * 4 + k, 1, 1) == 0);
    bt_runs(&t, &longest, &ready);
    CHECK(longest == 20 && ready == 26);
    CHECK(bt_find_run(&t, 21, 0, 0, &first) == BT_E_BUSY);        /* no stretch that long */
    CHECK(bt_find_run(&t, 6, 0, 0, &first) == 0 && (first == 0 || first == 24));
    CHECK(bt_find_run(&t, 20, 0, 0, &first) == 0 && first == 0);
    epoch = bt_lend_run(&t, 0, 20);
    CHECK(epoch != 0 && t.lent == 20 && t.ready_count == 6);
    for (bt_u32 j = 0; j < 20; j++)
        CHECK(g[j].lent && g[j].epoch == epoch);
    CHECK(bt_floor(&t) == 80);
    bt_runs(&t, &longest, &ready);
    CHECK(longest == 6 && ready == 6);
    CHECK(bt_run_check(&t, 0, 20, epoch + 1) == BT_E_INVAL && bt_run_check(&t, 1, 20, epoch) == BT_E_INVAL);   /* stale epoch; group 20 is not lent */
    CHECK(bt_pin_range(&t, 0, 20) == 0 && bt_pin_range(&t, 5, 2) == BT_E_BUSY);   /* one pin per range */
    CHECK(bt_pin_range(&t, 20, 1) == BT_E_BUSY);                  /* an unlent group cannot be pinned */
    CHECK(bt_put_run(&t, 0, 20, epoch) == BT_E_BUSY && bt_put(&t, 7, epoch) == BT_E_BUSY);
    CHECK(t.lent == 20);
    bt_unpin_range(&t, 0, 20);
    CHECK(bt_put_run(&t, 0, 19, epoch) == 0 && t.lent == 1 && g[19].lent);    /* a partial return is allowed: the groups are lent under one epoch */
    CHECK(bt_put_run(&t, 19, 1, epoch) == 0 && t.lent == 0);
    bt_runs(&t, &longest, &ready);
    CHECK(longest == 20 && ready == 26);                          /* back, in order, as one stretch */
    CHECK(bt_find_run(&t, 20, 0, 0, &first) == 0 && first == 0);
}

int main(void)
{
    unsigned short_by = 0;

    basic();
    runs();
    for (int i = 0; i < 300; i++)
        short_by += schedule();
    CHECK(short_by == 0);                                           /* one old loan no longer pins what was inflated after it */
    printf("balloon_track host test: %d checks, %d failed (pages a shrink could not release %u)\n", checks, failures, short_by);
    return failures != 0;
}
