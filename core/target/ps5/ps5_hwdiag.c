/* Machine-check / PAT / MTRR report and memory-type event log; see ps5_hwdiag.h.  Position independent, no libc.  Reads only MSRs that Sony's hypervisor passes
 * through (hv_1060 configure_gameos_msr), so no read can be intercepted or answered by the HV, and every register exists on the Zen CPU the kernel already scans. */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "ps5_hwdiag.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

#define MSR_MTRRCAP 0xfeu
#define MSR_MCG_CAP 0x179u
#define MSR_MCG_STATUS 0x17au
#define MSR_MTRR_VAR0 0x200u
#define MSR_PAT 0x277u
#define MSR_MC0_STATUS 0x401u          /* + 4 * bank; ADDR +1, MISC +2 */

static unsigned long long rd(unsigned msr)
{
    unsigned lo, hi;

    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((unsigned long long)hi << 32) | lo;
}

static unsigned cpu_id(void)
{
    unsigned eax = 1, ebx, ecx = 0, edx;

    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return ebx >> 24;
}

void ps5_hwdiag_read(struct ps5_hwdiag *d)
{
    static const unsigned fix[PS5_HWDIAG_MTRR_FIX] = { 0x250, 0x258, 0x259, 0x268, 0x269, 0x26a, 0x26b, 0x26c, 0x26d, 0x26e, 0x26f };
    unsigned i;

    lkl_zero(d, sizeof(*d));
    d->cpu = cpu_id();
    d->pat = rd(MSR_PAT);
    d->mtrrcap = rd(MSR_MTRRCAP);
    d->nvar = (unsigned)(d->mtrrcap & 0xff);
    if (d->nvar > PS5_HWDIAG_MTRR_VAR)
        d->nvar = PS5_HWDIAG_MTRR_VAR;                   /* the HV passes 0x200-0x20f only */
    for (i = 0; i < 2 * d->nvar; i++)
        d->mtrr_var[i] = rd(MSR_MTRR_VAR0 + i);
    if (d->mtrrcap & (1ull << 8))
        for (i = 0; i < PS5_HWDIAG_MTRR_FIX; i++)
            d->mtrr_fix[i] = rd(fix[i]);
    d->mcg_cap = rd(MSR_MCG_CAP);
    d->nbanks = (unsigned)(d->mcg_cap & 0xff);           /* the HV passes exactly the banks below the physical count */
    if (d->nbanks > PS5_HWDIAG_BANKS)
        d->nbanks = PS5_HWDIAG_BANKS;
    d->mcg_status = rd(MSR_MCG_STATUS);
    for (i = 0; i < d->nbanks; i++) {
        d->bank[i].status = rd(MSR_MC0_STATUS + 4 * i);
        if (d->bank[i].status >> 63) {
            d->bank[i].addr = rd(MSR_MC0_STATUS + 4 * i + 1);
            d->bank[i].misc = rd(MSR_MC0_STATUS + 4 * i + 2);
        }
    }
}

static void out(const char *s, int n)
{
    if (n > 0) {
        lkl_host_log_write(s, n);
        lkl_host_log_write("\n", 1);
    }
}

void ps5_hwdiag_report(const char *why)
{
    static struct ps5_hwdiag d;                          /* BSS, not the kernel stack: ~1 KiB */
    char line[640];                                      /* the mtrr line is the longest: 8 pairs + 11 fixed registers, 530 bytes at worst */
    unsigned i;

    ps5_hwdiag_read(&d);
    for (i = 0; i < 2 + PS5_HWDIAG_BANKS; i++) {
        int n = ps5_hwdiag_format(line, sizeof(line), &d, why, i);

        if (n == 0 && i >= 2)
            break;
        out(line, n);
    }
}

void ps5_mt_event(const char *op, const char *step, unsigned long long pa, unsigned long long bytes, unsigned long long old, unsigned long long nw)
{
    static unsigned long long seq;
    char line[300];
    unsigned lo, hi;
    int n;

    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    n = ps5_mt_format(line, sizeof(line), __atomic_fetch_add(&seq, 1, __ATOMIC_RELAXED), ((unsigned long long)hi << 32) | lo, cpu_id(), op, step, pa, bytes, old, nw, 1,
                      rd(MSR_PAT));
    if (n <= 0)
        return;
#if LKL_TARGET_PF
    lkl_host_pf_log_write(line, n);
#else
    lkl_host_log_write(line + 1, n - 1);
#endif
}
