/*
 * host_mw.c - the missed-wake counter table (lkl_mw.h, docs/PS5_MISSED_WAKE.md).
 *
 * One static table of LKL_MW_SITES slots, all-zero at load (.bss: RESET zeroes it together with every cached site id, which are initialised data).  A slot is
 * claimed once by a CAS of its name pointer and never freed; the hooks are plain atomic adds, so any thread context may call them (callout, DEAD unwind, fault pad).
 * Slot LKL_MW_SITES-1 is the shared overflow bucket.
 *
 * Write order of the hooks (and so the read order of the snapshot, reversed): waits, wait_ns, timeouts | missed, missed_ns, missed_max_ns | missed_sig, sig_ns, sig_max_ns.  A reader
 * that loads the groups' counters in the opposite order can therefore never see a counter ahead of the one it implies.
 */
#include "lkl_mw.h"

#define MW_LAST (LKL_MW_SITES - 1u)

struct mw_slot {
    const char *name;                   /* claimed once; static string */
    lkl_u64 waits, timeouts, missed, wait_ns, missed_ns, missed_max_ns;
    lkl_u64 missed_sig, sig_ns, sig_max_ns;
    lkl_u64 pend_ns;                    /* oldest event still waiting for its service (latency sites), 0 = none */
    lkl_u64 pad[4];
} __attribute__((aligned(64)));

typedef char mw_slot_is_two_cache_lines[sizeof(struct mw_slot) == 128 ? 1 : -1];     /* two cache lines per site */

static struct mw_slot mw_tab[LKL_MW_SITES];

static int
mw_streq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

unsigned
lkl_mw_site(const char *name)
{
    unsigned i;

    if (!LKL_TARGET_PROF_MW)
        return LKL_MW_SITES - 1u;
    if (name == 0)
        return MW_LAST;
    for (i = 0; i < MW_LAST; i++) {
        const char *cur = __atomic_load_n(&mw_tab[i].name, __ATOMIC_ACQUIRE);

        if (cur == 0 && __atomic_compare_exchange_n(&mw_tab[i].name, &cur, name, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return i;
        if (cur == name || mw_streq(cur, name))       /* the failed CAS left the winner's name in cur */
            return i;
    }
    return MW_LAST;
}

static inline struct mw_slot *
mw_slot(unsigned site)
{
    return &mw_tab[site < LKL_MW_SITES ? site : MW_LAST];
}

void
lkl_mw_wait_done(unsigned site, lkl_u64 waited_ns, int timed_out)
{
    if (!LKL_TARGET_PROF_MW)
        return;
    struct mw_slot *s = mw_slot(site);

    __atomic_add_fetch(&s->waits, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&s->wait_ns, waited_ns, __ATOMIC_ACQ_REL);
    if (timed_out)
        __atomic_add_fetch(&s->timeouts, 1, __ATOMIC_ACQ_REL);
}

void
lkl_mw_missed(unsigned site, lkl_u64 delay_ns)
{
    if (!LKL_TARGET_PROF_MW)
        return;
    struct mw_slot *s = mw_slot(site);
    lkl_u64 cur;

    __atomic_add_fetch(&s->missed, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&s->missed_ns, delay_ns, __ATOMIC_ACQ_REL);
    cur = __atomic_load_n(&s->missed_max_ns, __ATOMIC_ACQUIRE);
    while (delay_ns > cur &&
           !__atomic_compare_exchange_n(&s->missed_max_ns, &cur, delay_ns, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        ;
}

void
lkl_mw_missed_sig(unsigned site, lkl_u64 delay_ns)
{
    if (!LKL_TARGET_PROF_MW)
        return;
    struct mw_slot *s = mw_slot(site);
    lkl_u64 cur;

    __atomic_add_fetch(&s->missed_sig, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&s->sig_ns, delay_ns, __ATOMIC_ACQ_REL);
    cur = __atomic_load_n(&s->sig_max_ns, __ATOMIC_ACQUIRE);
    while (delay_ns > cur &&
           !__atomic_compare_exchange_n(&s->sig_max_ns, &cur, delay_ns, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        ;
}

void
lkl_mw_latency(unsigned site, lkl_u64 delay_ns)
{
    if (!LKL_TARGET_PROF_MW)
        return;
    lkl_mw_wait_done(site, delay_ns, delay_ns >= LKL_MW_LATE_NS);
    if (delay_ns >= LKL_MW_LOST_NS)
        lkl_mw_missed(site, delay_ns);
}

void
lkl_mw_pend_set(unsigned site, lkl_u64 since_ns)
{
    if (!LKL_TARGET_PROF_MW)
        return;
    lkl_u64 none = 0;

    if (since_ns == 0)                  /* no clock (lkl_mw_now() before the host layer): no age to show */
        return;
    (void)__atomic_compare_exchange_n(&mw_slot(site)->pend_ns, &none, since_ns, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void
lkl_mw_pend_clear(unsigned site)
{
    if (!LKL_TARGET_PROF_MW)
        return;
    __atomic_store_n(&mw_slot(site)->pend_ns, 0, __ATOMIC_RELEASE);
}

static void
mw_read(const struct mw_slot *s, struct lkl_mw_stat *o)
{
    o->pending_since_ns = __atomic_load_n(&s->pend_ns, __ATOMIC_ACQUIRE);
    o->sig_max_ns = __atomic_load_n(&s->sig_max_ns, __ATOMIC_ACQUIRE);
    o->sig_ns = __atomic_load_n(&s->sig_ns, __ATOMIC_ACQUIRE);
    o->missed_sig = __atomic_load_n(&s->missed_sig, __ATOMIC_ACQUIRE);
    o->missed_max_ns = __atomic_load_n(&s->missed_max_ns, __ATOMIC_ACQUIRE);
    o->missed_ns = __atomic_load_n(&s->missed_ns, __ATOMIC_ACQUIRE);
    o->missed = __atomic_load_n(&s->missed, __ATOMIC_ACQUIRE);
    o->timeouts = __atomic_load_n(&s->timeouts, __ATOMIC_ACQUIRE);
    o->wait_ns = __atomic_load_n(&s->wait_ns, __ATOMIC_ACQUIRE);
    o->waits = __atomic_load_n(&s->waits, __ATOMIC_ACQUIRE);
}

unsigned
lkl_mw_snapshot(struct lkl_mw_stat *out, unsigned max)
{
    unsigned i, n = 0;

    for (i = 0; i < MW_LAST && n < max; i++) {
        const char *name = __atomic_load_n(&mw_tab[i].name, __ATOMIC_ACQUIRE);

        if (name == 0)
            break;                      /* slots are claimed in order: the first empty one ends the used part */
        mw_read(&mw_tab[i], &out[n]);
        out[n].name = name;
        n++;
    }
    if (n < max) {                      /* the overflow bucket is listed once it counted something */
        mw_read(&mw_tab[MW_LAST], &out[n]);
        if ((out[n].waits | out[n].timeouts | out[n].missed | out[n].missed_sig | out[n].pending_since_ns) != 0) {
            out[n].name = "mw.overflow";
            n++;
        }
    }
    return n;
}
