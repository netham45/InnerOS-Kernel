/* ps5_risk.c - see ps5_risk.h.  Position independent, no libc. */
#include "ps5_risk.h"
#include "host_internal.h"

struct ps5_risk_cpu ps5_risk[PS5_RISK_CPUS];

int ps5_risk_format(char *buf, unsigned long len, ps5_u64 now, unsigned tsc_per_us)
{
    unsigned cpu;
    int n = 0;

    for (cpu = 0; cpu < PS5_RISK_CPUS; cpu++) {
        const ps5_u64 word = ps5_risk[cpu].word, since = word >> 4;
        int k;

        if (word == 0 || now < since || (now - since) / tsc_per_us < 1000)
            continue;
        k = host_snprintf(buf + n, len - (unsigned long)n, "%s%u:%u:%llu", n ? "," : " rk=", cpu, (unsigned)(word & 15), (unsigned long long)((now - since) / tsc_per_us));
        if (k <= 0 || (unsigned long)k >= len - (unsigned long)n)
            break;
        n += k;
    }
    buf[n] = 0;
    return n;
}
