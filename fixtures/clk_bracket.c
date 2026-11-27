/* clk_bracket.c: clock_gettime() as the application sees it (vDSO / fast path) must agree with the kernel's own clock: for each clock,
 * u1 = vdso read, k = syscall(SYS_clock_gettime), u2 = vdso read must satisfy u1 <= k <= u2.  Reports violations and the worst offset. usage: clk_bracket [N=200000] */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static int64_t T(struct timespec t) { return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec; }
int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 200000;
    static const int cl[] = { CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW };
    static const char *nm[] = { "MONOTONIC", "REALTIME", "BOOTTIME", "MONOTONIC_RAW" };
    int bad = 0;
    for (int c = 0; c < 4; c++) {
        long low = 0, high = 0; int64_t worstlow = 0, worsthigh = 0, sumdiff = 0;
        for (long i = 0; i < n; i++) {
            struct timespec a, k, b; clock_gettime(cl[c], &a); syscall(SYS_clock_gettime, cl[c], &k); clock_gettime(cl[c], &b);
            int64_t ua = T(a), uk = T(k), ub = T(b);
            if (uk < ua) { low++; if (ua - uk > worstlow) worstlow = ua - uk; }      /* kernel clock BEHIND the app clock */
            if (uk > ub) { high++; if (uk - ub > worsthigh) worsthigh = uk - ub; }   /* kernel clock AHEAD */
            sumdiff += (ua + ub) / 2 - uk;
        }
        printf("%-14s kernel behind app: %ld (worst %lld ns)  kernel ahead: %ld (worst %lld ns)  mean(app-kernel) %lld ns\n", nm[c], low, (long long)worstlow, high, (long long)worsthigh, (long long)(sumdiff / n));
        bad += low + high > 0;
    }
    printf("clk_bracket %s\n", bad ? "FAIL" : "ok");
    return bad;
}
