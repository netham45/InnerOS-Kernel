/* Pure formatters of ps5_hwdiag.h (no core headers beyond lkl_keep.h, so tests/ps5_hwdiag_host.c compiles this file alone). */
#include "ps5_hwdiag.h"
#include "lkl_keep.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

#define LU(x) ((unsigned long long)(x))
#define ST_VAL   (1ull << 63)
#define ST_OVER  (1ull << 62)
#define ST_UC    (1ull << 61)
#define ST_EN    (1ull << 60)
#define ST_MISCV (1ull << 59)
#define ST_ADDRV (1ull << 58)
#define ST_PCC   (1ull << 57)

const char *ps5_pat_type(unsigned long long pat, unsigned idx)
{
    switch ((pat >> (8u * (idx & 7u))) & 0xff) {
    case 0: return "UC";
    case 1: return "WC";
    case 4: return "WT";
    case 5: return "WP";
    case 6: return "WB";
    case 7: return "UC-";
    default: return "??";
    }
}

unsigned ps5_pte_pat_index(unsigned long long pte, int large)
{
    return (unsigned)((((pte >> (large ? 12 : 7)) & 1u) << 2) | (((pte >> 4) & 1u) << 1) | ((pte >> 3) & 1u));
}

static unsigned valid_banks(const struct ps5_hwdiag *d)
{
    unsigned i, n = 0;

    for (i = 0; i < d->nbanks && i < PS5_HWDIAG_BANKS; i++)
        if (d->bank[i].status & ST_VAL)
            n++;
    return n;
}

int ps5_hwdiag_format(char *buf, unsigned long len, const struct ps5_hwdiag *d, const char *why, unsigned line)
{
    int n;

    if (!buf || !d || !why || len < 96)
        return 0;
    if (line == 0) {
        n = host_snprintf(buf, len,
            "ps5: hwdiag %s cpu=%u pat=%llx pat_types=%s/%s/%s/%s/%s/%s/%s/%s mtrrcap=%llx mcg_cap=%llx banks=%u mcg_status=%llx valid=%u",
            why, d->cpu, LU(d->pat),
            ps5_pat_type(d->pat, 0), ps5_pat_type(d->pat, 1), ps5_pat_type(d->pat, 2), ps5_pat_type(d->pat, 3),
            ps5_pat_type(d->pat, 4), ps5_pat_type(d->pat, 5), ps5_pat_type(d->pat, 6), ps5_pat_type(d->pat, 7),
            LU(d->mtrrcap), LU(d->mcg_cap), d->nbanks, LU(d->mcg_status), valid_banks(d));
        return n > 0 && (unsigned long)n < len ? n : 0;
    }
    if (line == 1) {
        unsigned i, pos;

        n = host_snprintf(buf, len, "ps5: mtrr %s cpu=%u var=%u", why, d->cpu, d->nvar);
        if (n <= 0 || (unsigned long)n >= len)
            return 0;
        pos = (unsigned)n;
        for (i = 0; i < d->nvar && i < PS5_HWDIAG_MTRR_VAR; i++) {
            if (!(d->mtrr_var[2 * i + 1] & (1ull << 11)))
                continue;                                     /* mask.V clear: the pair is unused */
            n = host_snprintf(buf + pos, len - pos, " v%u=%llx:%llx", i, LU(d->mtrr_var[2 * i]), LU(d->mtrr_var[2 * i + 1]));
            if (n <= 0 || (unsigned long)n >= len - pos)
                return 0;
            pos += (unsigned)n;
        }
        if (d->mtrrcap & (1ull << 8)) {
            n = host_snprintf(buf + pos, len - pos, " fix=");
            if (n <= 0 || (unsigned long)n >= len - pos)
                return 0;
            pos += (unsigned)n;
            for (i = 0; i < PS5_HWDIAG_MTRR_FIX; i++) {
                n = host_snprintf(buf + pos, len - pos, "%s%llx", i ? "," : "", LU(d->mtrr_fix[i]));
                if (n <= 0 || (unsigned long)n >= len - pos)
                    return 0;
                pos += (unsigned)n;
            }
        }
        return (int)pos;
    }
    {
        unsigned want = line - 2, i, seen = 0;

        for (i = 0; i < d->nbanks && i < PS5_HWDIAG_BANKS; i++) {
            const struct ps5_hwdiag_bank *b = &d->bank[i];

            if (!(b->status & ST_VAL))
                continue;
            if (seen++ != want)
                continue;
            n = host_snprintf(buf, len, "ps5: mca %s cpu=%u bank=%u status=%llx addr=%llx misc=%llx flags=VAL%s%s%s%s%s%s",
                              why, d->cpu, i, LU(b->status), LU(b->addr), LU(b->misc),
                              (b->status & ST_OVER) ? ",OVER" : "", (b->status & ST_UC) ? ",UC" : "", (b->status & ST_EN) ? ",EN" : "",
                              (b->status & ST_MISCV) ? ",MISCV" : "", (b->status & ST_ADDRV) ? ",ADDRV" : "", (b->status & ST_PCC) ? ",PCC" : "");
            return n > 0 && (unsigned long)n < len ? n : 0;
        }
    }
    return 0;
}

int ps5_mt_format(char *buf, unsigned long len, unsigned long long seq, unsigned long long tsc, unsigned cpu, const char *op, const char *step,
                  unsigned long long pa, unsigned long long bytes, unsigned long long old, unsigned long long nw, int large, unsigned long long pat)
{
    int n;

    if (!buf || !op || !step || len < 128)
        return 0;
    n = host_snprintf(buf, len, "\npf core mt k=%llu tsc=%llu cpu=%u op=%s step=%s pa=%llx bytes=%llx old=%llx new=%llx oldt=%s newt=%s\n",
                      LU(seq), LU(tsc), cpu, op, step, LU(pa), LU(bytes), LU(old), LU(nw),
                      ps5_pat_type(pat, ps5_pte_pat_index(old, large)), ps5_pat_type(pat, ps5_pte_pat_index(nw, large)));
    return n > 0 && (unsigned long)n < len ? n : 0;
}
