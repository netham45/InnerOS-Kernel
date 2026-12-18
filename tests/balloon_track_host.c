/* Host test of core/dev/balloon_track.h: queue order, epochs, and the deflate-floor property against a model of the Linux driver's LIFO balloon list.
 *
 * The model is virtio_balloon.c as built here: fill_balloon allocates up to 256 pages, pushes them on a local list, pops them (reversing the batch) and enqueues
 * each at the head of the balloon list; leak_balloon takes pages from the head, at most 256 at a time.  So the balloon is a stack and a deflate of n pages pops
 * the n most recently inflated ones.  The property: a shrink that stops at bt_floor() never pops a page of a lent group.  The test also runs the same random
 * schedules with no floor and requires violations: the property is not vacuous.  (The 256-page slack in bt_floor() is margin for a driver that pops deeper than
 * the model, for example by skipping a page it cannot lock; in this model pos alone already suffices.) */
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

        CHECK(e3 == 1 && t.lent == 1 && t.ready_count == 2 && g[3].pos == 4);
        CHECK(bt_floor(&t) == 12);                                /* min(4 + 256, 12) */
        CHECK(bt_page_check(&t, 12, 0) == BT_E_BUSY);             /* a lent page cannot be deflated */
        CHECK(bt_page(&t, 12, 0, 1) == BT_E_BUSY);
        CHECK(bt_pick(&t, ~0ull, &at) == 0 && at == 1);
        CHECK(bt_put(&t, 3, e3 + 1) == BT_E_INVAL);               /* stale epoch */
        CHECK(bt_put(&t, 2, e3) == BT_E_INVAL);                   /* not lent */
        CHECK(bt_reclaim_off(&t) == 3 * 16384);
        CHECK(bt_put(&t, 3, e3) == 0 && bt_put(&t, 3, e3) == BT_E_INVAL);
        CHECK(t.lent == 0 && bt_floor(&t) == 0 && t.lent_hi == 0 && bt_reclaim_off(&t) == ~0ull);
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

/* One random schedule.  Returns the number of times a floor-respecting shrink popped a lent page. */
static unsigned schedule(int use_floor, unsigned slack_pages)
{
    struct bt t;
    static struct bt_group g[GROUPS];
    static unsigned stack[GROUPS * 4];
    unsigned depth = 0, next_frame = 0, bad = 0;

    fresh(&t, g);
    for (int step = 0; step < 400; step++) {
        switch (rnd(4)) {
        case 0: {                                                   /* the driver inflates a batch */
            unsigned n = 1 + rnd(256), batch[256];

            if (next_frame + n > GROUPS * 4)
                break;
            for (unsigned i = 0; i < n; i++)
                batch[i] = next_frame + i;
            /* fill_balloon pushes then pops a local list (the batch reverses), then enqueues each at the head: stack order = reversed batch */
            for (unsigned i = n; i-- > 0;) {
                CHECK(bt_page(&t, batch[i], 1, 1) == 0);
                stack[depth++] = batch[i];
            }
            next_frame += n;
            break;
        }
        case 1: {                                                   /* gpud lends the oldest groups */
            bt_u64 at;
            unsigned n = 1 + rnd(8);

            while (n-- && bt_pick(&t, ~0ull, &at) == 0)
                bt_lend(&t, at);
            break;
        }
        case 2: {                                                   /* gpud returns one loan */
            if (t.loan_head != 0 && rnd(2)) {
                const bt_u32 i = t.loan_head - 1;

                CHECK(bt_put(&t, i, g[i].epoch) == 0);
            }
            break;
        }
        default: {                                                  /* the host shrinks as far as its floor allows, the driver pops that many */
            const bt_u64 fl = !use_floor || t.lent == 0 ? 0 : (t.lent_hi + slack_pages < t.inflated_pages ? t.lent_hi + slack_pages : t.inflated_pages);
            unsigned want = depth > fl ? rnd(depth - (unsigned)fl + 1) : 0;

            while (want--) {
                const unsigned f = stack[--depth];

                if (g[f / 4].lent)
                    bad++;
                else
                    CHECK(bt_page(&t, f, 0, 1) == 0);
                if (g[f / 4].lent)
                    break;
            }
            break;
        }
        }
    }
    return bad;
}

int main(void)
{
    unsigned violations = 0, no_slack = 0;

    basic();
    for (int i = 0; i < 300; i++)
        violations += schedule(1, BT_BATCH_PAGES);
    CHECK(violations == 0);                                         /* the floor protects every lent page */
    for (int i = 0; i < 300; i++)
        no_slack += schedule(0, 0);
    CHECK(no_slack > 0);                                            /* a host that shrinks without the floor does let the guest reach lent pages: the test is sensitive */
    printf("balloon_track host test: %d checks, %d failed (floor violations %u, without the floor %u)\n", checks, failures, violations, no_slack);
    return failures != 0;
}
