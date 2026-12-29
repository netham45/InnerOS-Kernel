/* ps5_risk.c: the heartbeat names a call that stays open, and stays silent about calls that end in time. */
#define PS5_RISK_HOST_TEST 1
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "ps5_risk.c"

unsigned ps5_risk_test_cpu;
int host_snprintf(char *buf, unsigned long len, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, len, fmt, ap);
    va_end(ap);
    return n;
}

int main(void)
{
    char line[64], tight[20];
    volatile ps5_u64 *a, *b;
    ps5_u64 now;

    assert(ps5_risk_format(line, sizeof(line), __builtin_ia32_rdtsc(), 1596) == 0 && line[0] == 0);
    ps5_risk_test_cpu = 3;
    a = ps5_risk_begin(PS5_RISK_PASID);
    ps5_risk_test_cpu = 15;
    b = ps5_risk_begin(PS5_RISK_FLUSH);
    now = *a >> 4;
    assert(ps5_risk_format(line, sizeof(line), now + 999 * 1596, 1596) == 0);           /* open, but not for a millisecond yet */
    *b = (now + 1596 * 500) << 4 | PS5_RISK_FLUSH;
    assert(ps5_risk_format(line, sizeof(line), now + 2500 * 1596, 1596) == (int)strlen(line) && !strcmp(line, " rk=3:2:2500,15:1:2000"));
    assert(ps5_risk_format(tight, sizeof(tight), now + 2500 * 1596, 1596) == 12 && !strcmp(tight, " rk=3:2:2500"));     /* only whole entries */
    ps5_risk_test_cpu = 7;                                                              /* the thread moved on: the word of the CPU it began on is cleared */
    ps5_risk_end(a);
    ps5_risk_end(b);
    assert(ps5_risk_format(line, sizeof(line), now + 9000 * 1596, 1596) == 0);
    puts("ps5_risk host: OK");
    return 0;
}
