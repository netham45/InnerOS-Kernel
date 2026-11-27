/*
 * host_ft.c - the function-level timer table (core/host/lkl_ft.h, docs/PS5_FN_TIMERS.md).
 *
 * A static table of LKL_FT_SITES sites.  A site's name pointer is claimed by one CAS (names are string literals of the instrumented code), its counters are relaxed atomics: no lock, no allocation,
 * no printing, so a region may end in any thread context including a DEAD unwind.  Freestanding: no libc.
 */
#include <stddef.h>
#include "lkl_ft.h"

struct ft_site {
    lkl_u64 n, cycles, max, max_tsc, hist[LKL_FT_HIST];
} __attribute__((aligned(64)));                          /* one site per cache-line group: two threads timing different sites never write the same line */

static struct ft_site ft_tab[LKL_FT_SITES];
static const char *ft_name[LKL_FT_SITES];                /* [LKL_FT_OVERFLOW] stays NULL: its name is synthesized */

static int
ft_streq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

unsigned
lkl_ft_site(const char *name)
{
    unsigned i;

    if (name == NULL)
        return LKL_FT_OVERFLOW;
    for (i = 0; i < LKL_FT_OVERFLOW; i++) {
        const char *cur = __atomic_load_n(&ft_name[i], __ATOMIC_ACQUIRE);

        if (cur == NULL) {
            const char *none = NULL;

            if (__atomic_compare_exchange_n(&ft_name[i], &none, name, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return i;
            cur = none;                                  /* lost the race: the winner's name may be ours */
        }
        if (cur == name || ft_streq(cur, name))
            return i;
    }
    return LKL_FT_OVERFLOW;
}

void
lkl_ft_add_impl(unsigned site, lkl_u64 cycles)
{
    struct ft_site *s = &ft_tab[site < LKL_FT_SITES ? site : LKL_FT_OVERFLOW];
    lkl_u64 q = cycles >> 10, m;
    unsigned b = q != 0 ? 64u - (unsigned)__builtin_clzll(q) : 0u;

    if (b >= LKL_FT_HIST)
        b = LKL_FT_HIST - 1u;
    __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->cycles, cycles, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->hist[b], 1, __ATOMIC_RELAXED);
    m = __atomic_load_n(&s->max, __ATOMIC_RELAXED);
    while (cycles > m) {
        if (__atomic_compare_exchange_n(&s->max, &m, cycles, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            __atomic_store_n(&s->max_tsc, lkl_ft_tsc(), __ATOMIC_RELAXED);          /* only a new maximum pays the second rdtsc */
            break;
        }
    }
}

unsigned
lkl_ft_snapshot(struct lkl_ft_stat *out, unsigned max)
{
    unsigned i, k, n = 0;

    for (i = 0; i < LKL_FT_SITES && n < max; i++) {
        const char *name = i == LKL_FT_OVERFLOW ? "ft.overflow" : __atomic_load_n(&ft_name[i], __ATOMIC_ACQUIRE);
        struct ft_site *s = &ft_tab[i];
        struct lkl_ft_stat *o = &out[n];

        if (name == NULL || (i == LKL_FT_OVERFLOW && __atomic_load_n(&s->n, __ATOMIC_RELAXED) == 0))
            continue;
        o->n = __atomic_load_n(&s->n, __ATOMIC_RELAXED);
        o->cycles = __atomic_load_n(&s->cycles, __ATOMIC_RELAXED);
        o->max = __atomic_load_n(&s->max, __ATOMIC_RELAXED);
        o->max_tsc = __atomic_load_n(&s->max_tsc, __ATOMIC_RELAXED);
        for (k = 0; k < LKL_FT_HIST; k++)
            o->hist[k] = __atomic_load_n(&s->hist[k], __ATOMIC_RELAXED);
        o->name = name;
        n++;
    }
    return n;
}
