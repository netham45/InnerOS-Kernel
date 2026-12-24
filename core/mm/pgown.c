/*
 * pgown.c - the physical-page ownership ledger; see pgown.h.  Diagnostic only: every function records and reports, none returns a verdict the caller acts on.
 *
 * One u32 per 4 KiB page of the donated runs:  bits 0-3 class, 4-15 owner (a hash of the owning pmap, never 0 for PT pages), 16-23 the site id of the last transition (index into a table of
 * (function, line) pairs).  Transitions are CASes, so two racing claimants of one page cannot both succeed: the loser reports.  Violations go to a ring of PGO_RING slots (a writer takes an EMPTY slot with
 * a CAS and publishes FULL; a full ring drops and counts), and lkl_pgown_flush() prints them.  Position independent, no libc.
 */
#include "pgown.h"

#if LKL_PGOWN

#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...);

#define PGO_PAGE 4096ull
#define PGO_MAX_RUNS 256u
#define PGO_MAX_SITES 255u
#define PGO_RING 128u
#define PGO_LINES_PER_FLUSH 4u
#define PGO_LINES_TOTAL 256u
#define PGO_RECENT 16u

#define W_CLASS(w) ((w) & 0xfu)
#define W_OWNER(w) (((w) >> 4) & 0xfffu)
#define W_SITE(w) (((w) >> 16) & 0xffu)
#define W_MAKE(c, o, s) ((unsigned)(c) | ((unsigned)(o) << 4) | ((unsigned)(s) << 16))

struct pgo_run {
    unsigned long long pa, end;
    unsigned long long first;       /* ledger index of the run's first page */
};

struct pgo_site {
    const char *func;
    int line;
};

struct pgo_rec {
    unsigned state;                 /* 0 empty, 1 being written, 2 full */
    unsigned alias;                 /* an alias record: pa = slot a, other = slot b, bytes = overlap */
    const char *what;
    const char *func;
    int line;
    unsigned long long pa, other;
    unsigned mask;                  /* classes the caller expected (PGO_BIT), 0 for an alias */
    unsigned found;                 /* the ledger word found; PGO_CLASSES in the class bits when untracked */
    unsigned owner;                 /* the caller's owner id */
};

static struct {
    unsigned *led;                  /* NULL = disarmed */
    int led_heap;                   /* the ledger is the kernel heap's (freed at disarm), not memory of the caller's */
    unsigned long long pages;
    unsigned nruns;
    struct pgo_run run[PGO_MAX_RUNS];
    unsigned nsites;
    unsigned site_lock;
    struct pgo_site site[PGO_MAX_SITES + 1];
    struct pgo_rec ring[PGO_RING];
    unsigned wpos;
    unsigned flush_lock;
    struct lkl_pgown_stats st;
    unsigned recent_n;
    unsigned long long recent_pa[PGO_RECENT];
    const char *recent_what[PGO_RECENT];
} G;

static const char *const class_name[PGO_CLASSES + 1] = { "free", "guest", "reserve", "meta", "pt", "gpu", "untracked" };

#define ADD(f, n) __atomic_fetch_add(&G.st.f, (n), __ATOMIC_RELAXED)

unsigned
lkl_pgown_owner(const void *object)
{
    const unsigned long long v = (unsigned long long)(unsigned long)object * 0x9e3779b97f4a7c15ull;
    unsigned id = (unsigned)(v >> 52) & 0xfffu;

    return id != 0 ? id : 1u;
}

static unsigned *
led_get(void)
{
    return __atomic_load_n(&G.led, __ATOMIC_ACQUIRE);
}

/* Ledger index of the page holding pa, ~0 when it is not in a donated run.  `hint` carries the last run found: ranges walk one run at a time. */
static unsigned long long
locate(unsigned long long pa, unsigned *hint)
{
    unsigned i = *hint;

    if (i < G.nruns && pa >= G.run[i].pa && pa < G.run[i].end)
        return G.run[i].first + (pa - G.run[i].pa) / PGO_PAGE;
    for (i = 0; i < G.nruns; i++)
        if (pa >= G.run[i].pa && pa < G.run[i].end) {
            *hint = i;
            return G.run[i].first + (pa - G.run[i].pa) / PGO_PAGE;
        }
    return ~0ull;
}

static unsigned
site_id(const char *func, int line)
{
    unsigned i, id = 0;

    while (__atomic_exchange_n(&G.site_lock, 1u, __ATOMIC_ACQUIRE) != 0)
        ;
    for (i = 1; i <= G.nsites; i++)
        if (G.site[i].func == func && G.site[i].line == line) {
            id = i;
            break;
        }
    if (id == 0 && G.nsites < PGO_MAX_SITES) {
        id = ++G.nsites;
        G.site[id].func = func;
        G.site[id].line = line;
    }
    __atomic_store_n(&G.site_lock, 0u, __ATOMIC_RELEASE);
    return id;           /* 0 = site table full: the transition still happens, its site is just unnamed */
}

static void
record(const char *what, const char *func, int line, unsigned long long pa, unsigned long long other, unsigned alias, unsigned mask, unsigned found, unsigned owner)
{
    struct pgo_rec *r = &G.ring[__atomic_fetch_add(&G.wpos, 1u, __ATOMIC_RELAXED) % PGO_RING];
    unsigned expect = 0;

    ADD(violations, 1);
    if (!__atomic_compare_exchange_n(&r->state, &expect, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        ADD(dropped, 1);
        return;
    }
    r->alias = alias;
    r->what = what;
    r->func = func;
    r->line = line;
    r->pa = pa;
    r->other = other;
    r->mask = mask;
    r->found = found;
    r->owner = owner;
    __atomic_store_n(&r->state, 2u, __ATOMIC_RELEASE);
}

unsigned long long
lkl_pgown_bytes(const struct lkl_pgown_run *runs, unsigned n)
{
    unsigned long long pages = 0;

    for (unsigned i = 0; runs != 0 && i < n; i++)
        pages += runs[i].bytes / PGO_PAGE;
    return pages * sizeof(unsigned);
}

void
lkl_pgown_arm(const struct lkl_pgown_run *runs, unsigned n, void *mem)
{
    unsigned long long pages = 0;
    unsigned i;
    unsigned *led;

    if (led_get() != 0 || runs == 0 || n == 0 || n > PGO_MAX_RUNS || (mem == 0 && lkl_core_host_ops.mem_alloc == 0))
        return;
    for (i = 0; i < n; i++) {
        if (runs[i].bytes == 0 || (runs[i].pa & (PGO_PAGE - 1)) != 0 || (runs[i].bytes & (PGO_PAGE - 1)) != 0 || runs[i].bytes / PGO_PAGE > 0x40000000ull)
            return;
        G.run[i].pa = runs[i].pa;
        G.run[i].end = runs[i].pa + runs[i].bytes;
        G.run[i].first = pages;
        pages += runs[i].bytes / PGO_PAGE;
    }
    if (pages > 0x20000000ull)
        return;
    led = mem != 0 ? (unsigned *)mem : lkl_core_host_ops.mem_alloc((unsigned long)(pages * sizeof(unsigned)));
    if (led == 0)
        return;
    G.led_heap = mem == 0;
    for (unsigned long long p = 0; p < pages; p++)
        led[p] = W_MAKE(PGO_FREE, 0, 0);
    G.nruns = n;
    G.pages = pages;
    G.st.armed_pages = pages;
    __atomic_store_n(&G.led, led, __ATOMIC_RELEASE);
}

void
lkl_pgown_disarm(void)
{
    unsigned *led = __atomic_exchange_n(&G.led, (unsigned *)0, __ATOMIC_ACQ_REL);

    if (led != 0 && G.led_heap && lkl_core_host_ops.mem_free != 0)
        lkl_core_host_ops.mem_free(led);
    G.nruns = 0;
    G.pages = 0;
    G.st.armed_pages = 0;
}

int
lkl_pgown_armed(void)
{
    return led_get() != 0;
}

unsigned
lkl_pgown_class_of(unsigned long long pa)
{
    unsigned *led = led_get();
    unsigned hint = 0;
    unsigned long long i;

    if (led == 0 || (i = locate(pa, &hint)) == ~0ull)
        return PGO_CLASSES;
    return W_CLASS(__atomic_load_n(&led[i], __ATOMIC_RELAXED));
}

void
lkl_pgown_claim(const char *what, unsigned long long pa, unsigned long long bytes, unsigned from, unsigned to, unsigned owner, const char *site, int line)
{
    unsigned *led = led_get();
    unsigned hint = 0, sid;

    if (led == 0)
        return;
    sid = site_id(site, line);
    ADD(claims, 1);
    for (unsigned long long off = 0; off < bytes; off += PGO_PAGE) {
        const unsigned long long i = locate(pa + off, &hint);
        unsigned old;

        if (i == ~0ull)
            continue;
        old = __atomic_load_n(&led[i], __ATOMIC_RELAXED);
        for (;;) {
            if (__atomic_compare_exchange_n(&led[i], &old, W_MAKE(to, owner, sid), 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                break;
        }
        if (W_CLASS(old) != from)
            record(what, site, line, pa + off, 0, 0, PGO_BIT(from), old, owner);
    }
}

void
lkl_pgown_release(const char *what, unsigned long long pa, unsigned long long bytes, unsigned from, unsigned to, unsigned owner, const char *site, int line)
{
    unsigned *led = led_get();
    unsigned hint = 0, sid;

    if (led == 0)
        return;
    sid = site_id(site, line);
    ADD(releases, 1);
    for (unsigned long long off = 0; off < bytes; off += PGO_PAGE) {
        const unsigned long long i = locate(pa + off, &hint);
        unsigned old;

        if (i == ~0ull)
            continue;
        old = __atomic_load_n(&led[i], __ATOMIC_RELAXED);
        for (;;) {
            if (__atomic_compare_exchange_n(&led[i], &old, W_MAKE(to, 0, sid), 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                break;
        }
        if (W_CLASS(old) != from || (owner != 0 && W_OWNER(old) != owner))
            record(what, site, line, pa + off, 0, 0, PGO_BIT(from), old, owner);
    }
}

void
lkl_pgown_expect(const char *what, unsigned long long pa, unsigned long long bytes, unsigned mask, unsigned owner, const char *site, int line)
{
    unsigned *led = led_get();
    unsigned hint = 0;

    if (led == 0)
        return;
    ADD(checks, 1);
    for (unsigned long long off = 0; off < bytes; off += PGO_PAGE) {
        const unsigned long long i = locate(pa + off, &hint);
        unsigned w;

        if (i == ~0ull)
            continue;           /* not a donated page: windows and BOs are checked by lkl_pgown_untracked */
        w = __atomic_load_n(&led[i], __ATOMIC_RELAXED);
        if ((mask & PGO_BIT(W_CLASS(w))) == 0 || (owner != 0 && W_OWNER(w) != 0 && W_OWNER(w) != owner))
            record(what, site, line, pa + off, 0, 0, mask, w, owner);
    }
}

void
lkl_pgown_untracked(const char *what, unsigned long long pa, const char *site, int line)
{
    unsigned *led = led_get();
    unsigned hint = 0;
    unsigned long long i;

    if (led == 0)
        return;
    ADD(checks, 1);
    i = locate(pa, &hint);
    if (i != ~0ull)
        record(what, site, line, pa, 0, 0, PGO_BIT(PGO_CLASSES), __atomic_load_n(&led[i], __ATOMIC_RELAXED), 0);
}

void
lkl_pgown_pt_assign(unsigned long long pa, unsigned owner, const char *site, int line)
{
    unsigned *led = led_get();
    unsigned hint = 0, sid, old;
    unsigned long long i;

    if (led == 0 || (i = locate(pa, &hint)) == ~0ull)
        return;
    sid = site_id(site, line);
    old = __atomic_load_n(&led[i], __ATOMIC_RELAXED);
    for (;;) {
        const unsigned cls = W_CLASS(old);

        if (__atomic_compare_exchange_n(&led[i], &old, W_MAKE(cls, owner, sid), 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            break;
    }
    if (W_CLASS(old) != PGO_PT || (W_OWNER(old) != 0 && W_OWNER(old) != owner))
        record("pt-assign", site, line, pa, 0, 0, PGO_BIT(PGO_PT), old, owner);
}

void
lkl_pgown_pt_check(const char *what, unsigned long long pa, unsigned owner, const char *site, int line)
{
    unsigned *led = led_get();
    unsigned hint = 0, w;
    unsigned long long i;

    if (led == 0)
        return;
    ADD(checks, 1);
    if ((i = locate(pa, &hint)) == ~0ull)
        return;
    w = __atomic_load_n(&led[i], __ATOMIC_RELAXED);
    if (W_CLASS(w) != PGO_PT || W_OWNER(w) != owner)
        record(what, site, line, pa, 0, 0, PGO_BIT(PGO_PT), w, owner);
}

void
lkl_pgown_alias(const char *what, unsigned long long a, unsigned long long b, unsigned long long bytes, const char *site, int line)
{
    if (led_get() == 0)
        return;
    record(what, site, line, a, b, 1, 0, (unsigned)bytes, 0);
}

void
lkl_pgown_stats_get(struct lkl_pgown_stats *out)
{
    out->armed_pages = G.st.armed_pages;
    out->claims = __atomic_load_n(&G.st.claims, __ATOMIC_RELAXED);
    out->releases = __atomic_load_n(&G.st.releases, __ATOMIC_RELAXED);
    out->checks = __atomic_load_n(&G.st.checks, __ATOMIC_RELAXED);
    out->violations = __atomic_load_n(&G.st.violations, __ATOMIC_RELAXED);
    out->dropped = __atomic_load_n(&G.st.dropped, __ATOMIC_RELAXED);
    out->lines = __atomic_load_n(&G.st.lines, __ATOMIC_RELAXED);
}

static int
seen_recently(const struct pgo_rec *r)
{
    for (unsigned i = 0; i < PGO_RECENT && i < G.recent_n; i++)
        if (G.recent_pa[i] == r->pa && G.recent_what[i] == r->what)
            return 1;
    return 0;
}

static void
print_rec(const struct pgo_rec *r, unsigned long long n)
{
    if (r->alias) {
        lkl_printf("ps5: pgown VIOLATION #%llu kind=%s alias a=0x%llx b=0x%llx bytes=0x%x at=%s:%d\n",
                   n, r->what, r->pa, r->other, r->found, r->func, r->line);
        return;
    }
    {
        const unsigned cls = W_CLASS(r->found);
        const unsigned sid = W_SITE(r->found);
        const char *ofunc = sid != 0 && sid <= G.nsites ? G.site[sid].func : "-";
        const int oline = sid != 0 && sid <= G.nsites ? G.site[sid].line : 0;
        char want[48];
        unsigned k = 0;

        for (unsigned c = 0; c <= PGO_CLASSES && k + 10 < sizeof(want); c++)
            if ((r->mask & PGO_BIT(c)) != 0) {
                const char *s = class_name[c];

                if (k != 0)
                    want[k++] = '|';
                while (*s != 0 && k + 2 < sizeof(want))
                    want[k++] = *s++;
            }
        want[k] = 0;
        lkl_printf("ps5: pgown VIOLATION #%llu kind=%s pa=0x%llx new=%s:%d owner=%u want=%s found=%s old_owner=%u old_site=%s:%d\n",
                   n, r->what, r->pa, r->func, r->line, r->owner, want, class_name[cls <= PGO_CLASSES ? cls : PGO_CLASSES],
                   W_OWNER(r->found), ofunc, oline);
    }
}

void
lkl_pgown_flush(void)
{
    unsigned printed = 0;

    if (G.st.violations == 0 || __atomic_exchange_n(&G.flush_lock, 1u, __ATOMIC_ACQUIRE) != 0)
        return;
    for (unsigned i = 0; i < PGO_RING; i++) {
        struct pgo_rec *r = &G.ring[i];

        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != 2u)
            continue;
        if (printed < PGO_LINES_PER_FLUSH && G.st.lines < PGO_LINES_TOTAL && !seen_recently(r)) {
            print_rec(r, ++G.st.lines);
            G.recent_pa[G.recent_n % PGO_RECENT] = r->pa;
            G.recent_what[G.recent_n % PGO_RECENT] = r->what;
            G.recent_n++;
            printed++;
        }
        __atomic_store_n(&r->state, 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&G.flush_lock, 0u, __ATOMIC_RELEASE);
}

#else
unsigned
lkl_pgown_owner(const void *object)
{
    return object != 0 ? 1u : 0u;
}
#endif
