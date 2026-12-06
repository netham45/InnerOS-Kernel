/*
 * ps5_mw_stats.c - the periodic `ps5: mw` ring lines: where waits ended by timeout or signal and then found their work already there (docs/PS5_MISSED_WAKE.md).
 *
 * One line per site that timed out at least once (or was ended by a signal with its condition already true), from the counters of host_mw.c (core/host/lkl_mw.h; lock-free reads,
 * monotonic since load: differences of two lines are the rates):
 *
 *     ps5: mw <site> w=<waits> to=<timeouts> miss=<missed> ms=<missed_ms>/<max_ms> wait_ms=<wait_ms> sig=<n>
 *     ps5: mw sigdelay <site> ms=<sum_ms>/<max_ms>                (only when sig > 0: the time those waits had slept)
 *
 * w = timed waits that returned (a latency site: events served), to = ended by timeout (a latency site: served >= 5 ms late), miss = timeouts that found the work a wake should have
 * delivered (a latency site: served >= 100 ms late), ms = the delay those cost (sum/max), wait_ms = time slept (a latency site: the sum of the delays), sig = waits a signal ended while
 * their condition was already true.  At most MAX_LINES site lines per call, in registration order; with more candidates the ones with the most missed wakes (then signals, then timeouts)
 * come first and the rest are dropped.  Then `ps5: mw pend <site> age_ms=<n>` for every latency site whose oldest event has waited for its service >= 100 ms (the stall, while it lasts), `ps5: mw irq pending=<mask> oldest_ms=<n>` when a host irq source is waiting for the lkl-irq thread, and one summary line
 * `ps5: mw total sites=<used> to=<sum> miss=<sum> sig=<sum>`.  lkl_printf formats into a 200 byte buffer (host_log.c): every line stays under 199 characters with 15-digit counters and a name of at most 24
 * characters (longer names are cut), one lkl_printf call per line.
 */
#include "lkl_mw.h"

extern int lkl_printf(const char *fmt, ...);
extern lkl_u64 lkl_host_irq_pending(void);

#define MAX_LINES 40u
#define NAME_MAX_CHARS 24u
#define LU(x) ((unsigned long long)(x))
#define MS(ns) ((ns) / 1000000ull)

static struct lkl_mw_stat snap[LKL_MW_SITES];
static lkl_u32 busy;

/* Larger = prints first when the lines must be cut. */
static int
more_urgent(const struct lkl_mw_stat *a, const struct lkl_mw_stat *b)
{
    if (a->missed != b->missed)
        return a->missed > b->missed;
    if (a->missed_sig != b->missed_sig)
        return a->missed_sig > b->missed_sig;
    return a->timeouts > b->timeouts;
}

static void
site_line(const struct lkl_mw_stat *s)
{
    char name[NAME_MAX_CHARS + 1];
    unsigned i;

    for (i = 0; i < NAME_MAX_CHARS && s->name[i] != 0; i++)
        name[i] = (s->name[i] > ' ' && s->name[i] < 127) ? s->name[i] : '_';          /* a space would break the line's fields */
    name[i] = 0;
    lkl_printf("ps5: mw %s w=%llu to=%llu miss=%llu ms=%llu/%llu wait_ms=%llu sig=%llu\n", name, LU(s->waits), LU(s->timeouts), LU(s->missed), LU(MS(s->missed_ns)),
               LU(MS(s->missed_max_ns)), LU(MS(s->wait_ns)), LU(s->missed_sig));
    if (s->missed_sig != 0)
        lkl_printf("ps5: mw sigdelay %s ms=%llu/%llu\n", name, LU(MS(s->sig_ns)), LU(MS(s->sig_max_ns)));
}

void
ps5_mw_stats_line(void)
{
    unsigned used, cand[LKL_MW_SITES], ncand = 0, i, j, nline;
    lkl_u64 to_sum = 0, miss_sum = 0, sig_sum = 0, pend, old_ns, now;

    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
        return;
    used = lkl_mw_snapshot(snap, LKL_MW_SITES);
    for (i = 0; i < used; i++) {
        to_sum += snap[i].timeouts;
        miss_sum += snap[i].missed;
        sig_sum += snap[i].missed_sig;
        if (snap[i].timeouts != 0 || snap[i].missed_sig != 0)
            cand[ncand++] = i;
    }
    if (ncand > MAX_LINES) {                    /* the most urgent MAX_LINES first (selection sort of the head: ncand <= 64) */
        for (i = 0; i < MAX_LINES; i++) {
            unsigned best = i, t;

            for (j = i + 1; j < ncand; j++)
                if (more_urgent(&snap[cand[j]], &snap[cand[best]]))
                    best = j;
            t = cand[i];
            cand[i] = cand[best];
            cand[best] = t;
        }
        nline = MAX_LINES;
    } else {
        nline = ncand;
    }
    for (i = 0; i < nline; i++)
        site_line(&snap[cand[i]]);
    now = lkl_mw_now();
    for (i = 0; i < used; i++)          /* a latency site whose oldest event has waited for its service for >= LKL_MW_LOST_NS: the stall, while it lasts */
        if (snap[i].pending_since_ns != 0 && now > snap[i].pending_since_ns && now - snap[i].pending_since_ns >= LKL_MW_LOST_NS) {
            char name[NAME_MAX_CHARS + 1];
            unsigned k;

            for (k = 0; k < NAME_MAX_CHARS && snap[i].name[k] != 0; k++)
                name[k] = (snap[i].name[k] > ' ' && snap[i].name[k] < 127) ? snap[i].name[k] : '_';
            name[k] = 0;
            lkl_printf("ps5: mw pend %s age_ms=%llu\n", name, LU(MS(now - snap[i].pending_since_ns)));
        }
    pend = lkl_host_irq_pending();
    if (pend != 0) {
        old_ns = lkl_host_irq_oldest_pending_ns();
        lkl_printf("ps5: mw irq pending=0x%llx oldest_ms=%llu\n", LU(pend), LU(MS(old_ns)));
    }
    lkl_printf("ps5: mw total sites=%u to=%llu miss=%llu sig=%llu\n", used, LU(to_sum), LU(miss_sum), LU(sig_sum));
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
