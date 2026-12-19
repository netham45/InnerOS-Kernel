/* Host test of the kernel's always-on per-syscall stage profile (kernel/arch/lkl/include/asm/sysprof.h, compiled alone with -DLKL_SYSPROF_HOST) and of its mirror in the core (ps5_kmirror.h
 * struct k_sysprof): row selection, histogram buckets, the stage arithmetic of one hold, the deferred unbind / release stages going to the row of the call they belong to, a hold whose body never returned, backwards stamps, the
 * per-token sum, and that the two layouts are identical byte for byte. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "ps5_kmirror.h"

typedef lkl_u64 u64;
typedef lkl_u32 u32;
#define LKL_SYSPROF_HOST 1
#include "asm/sysprof.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static struct lkl_sysprof_row rows[LKL_SYSPROF_ROWS], rows2[LKL_SYSPROF_ROWS];

int main(void)
{
    struct lkl_sysprof_pending pend;
    u64 step[6];
    unsigned b;

    /* the two layouts are one: constants, sizes and every field offset */
    _Static_assert(SP_ROWS == LKL_SYSPROF_ROWS && SP_STAGES == LKL_SYSPROF_STAGES && SP_HIST == LKL_SYSPROF_HIST, "sysprof constants");
    _Static_assert(sizeof(struct sp_row) == sizeof(struct lkl_sysprof_row) && sizeof(struct k_sysprof) == sizeof(struct lkl_sysprof), "sysprof sizes");
    _Static_assert(offsetof(struct sp_row, cyc) == offsetof(struct lkl_sysprof_row, cyc) && offsetof(struct sp_row, max) == offsetof(struct lkl_sysprof_row, max) &&
                   offsetof(struct sp_row, hist) == offsetof(struct lkl_sysprof_row, hist) && offsetof(struct k_sysprof, row) == offsetof(struct lkl_sysprof, row), "sysprof offsets");

    /* rows: 0..478 are the syscall numbers, everything else is the last row */
    CHECK(lkl_sysprof_row_of(0) == 0 && lkl_sysprof_row_of(202) == 202 && lkl_sysprof_row_of(478) == 478);
    CHECK(lkl_sysprof_row_of(479) == 479 && lkl_sysprof_row_of(480) == 479 && lkl_sysprof_row_of(0xffff) == 479 && lkl_sysprof_row_of(~0ull) == 479);

    /* buckets: < 128 cycles is bucket 0, bucket b is [2^(6+b), 2^(7+b)), the last bucket is open */
    CHECK(lkl_sysprof_bucket(0) == 0 && lkl_sysprof_bucket(127) == 0 && lkl_sysprof_bucket(128) == 1 && lkl_sysprof_bucket(255) == 1 && lkl_sysprof_bucket(256) == 2);
    CHECK(lkl_sysprof_bucket(511) == 2 && lkl_sysprof_bucket(512) == 3 && lkl_sysprof_bucket(1023) == 3 && lkl_sysprof_bucket(1024) == 4);
    for (b = 1; b < LKL_SYSPROF_HIST - 1; b++)
        CHECK(lkl_sysprof_bucket(1ull << (6 + b)) == b && lkl_sysprof_bucket((1ull << (7 + b)) - 1) == b);
    CHECK(lkl_sysprof_bucket(1ull << 30) == LKL_SYSPROF_HIST - 1 && lkl_sysprof_bucket(~0ull) == LKL_SYSPROF_HIST - 1);

    /* spans: a missing or backwards stamp is zero */
    CHECK(lkl_sysprof_span(100, 150) == 50 && lkl_sysprof_span(0, 150) == 0 && lkl_sysprof_span(150, 100) == 0 && lkl_sysprof_span(100, 100) == 0);

    /* one hold: stamps enter 1000, acquired 1100, switch_to_host_task 1150..1250, [0] 1100 [1] 1300 [2] 1400 [3] 1500 [4] 2500 [5] 2700 */
    memset(&pend, 0, sizeof(pend));
    pend.sw0 = 1150; pend.sw1 = 1250; pend.got = 1120;
    step[0] = 1100; step[1] = 1300; step[2] = 1400; step[3] = 1500; step[4] = 2500; step[5] = 2700;
    CHECK(lkl_sysprof_hold(rows, &pend, 202, step, 1000, 1100) == 1);
    CHECK(rows[202].n == 1 && rows[202].cyc[LKL_SYSPROF_ACQ] == 100 && rows[202].cyc[LKL_SYSPROF_BIND] == 200 && rows[202].cyc[LKL_SYSPROF_IMPORT] == 100 &&
          rows[202].cyc[LKL_SYSPROF_PREBODY] == 100 && rows[202].cyc[LKL_SYSPROF_BODY] == 1000 && rows[202].cyc[LKL_SYSPROF_EXPORT] == 200);
    CHECK(rows[202].cyc[LKL_SYSPROF_BIND_SW] == 100 && rows[202].cyc[LKL_SYSPROF_BIND_POST] == 50);            /* inside the 200 of bind: 50 before the switch, 100 in it, 50 after */
    CHECK(rows[202].cyc[LKL_SYSPROF_PRE_GET] == 20 && rows[202].cyc[LKL_SYSPROF_PRE_BEGIN] == 30);             /* the 50 before the switch: 20 to the end of lkl_cpu_get, 30 from there to the switch */
    CHECK(rows[202].cyc[LKL_SYSPROF_UNBIND] == 0 && rows[202].cyc[LKL_SYSPROF_RELEASE] == 0);
    CHECK(rows[202].max == 0 && rows[202].hist[3] == 0 && pend.partial == 600 && pend.nr == 202 && pend.valid == 0);      /* the histogram entry waits for the release */

    /* the stages known after the release, added by the task's next hold to the row of the call they belong to (202), not to the next call's row; with them the call's histogram entry and maximum:
     * transport = 600 + 50 + 250 = 900, bucket 3 */
    pend.parked = 2800;                                                                    /* the park ended at 2800: 50 of the 250 of release, the lease put took 200 */
    lkl_sysprof_released(&pend, 2700, 2750, 3000);
    CHECK(pend.valid == 1 && pend.unbind == 50 && pend.release == 250 && pend.rel_park == 50 && pend.rel_put == 200);
    pend.sw0 = 5010; pend.sw1 = 5060;
    step[0] = 5000; step[1] = 5100; step[2] = 5150; step[3] = 5200; step[4] = 5300; step[5] = 5350;
    CHECK(lkl_sysprof_hold(rows, &pend, 0, step, 4900, 4950) == 1);
    CHECK(rows[202].cyc[LKL_SYSPROF_UNBIND] == 50 && rows[202].cyc[LKL_SYSPROF_RELEASE] == 250 && rows[202].n == 1 && pend.valid == 0);
    CHECK(rows[202].cyc[LKL_SYSPROF_REL_PARK] == 50 && rows[202].cyc[LKL_SYSPROF_REL_PUT] == 200);
    CHECK(rows[202].max == 900 && rows[202].hist[3] == 1);
    CHECK(rows[0].n == 1 && rows[0].cyc[LKL_SYSPROF_UNBIND] == 0 && rows[0].cyc[LKL_SYSPROF_BODY] == 100 && rows[0].max == 0 && pend.partial == 250 && pend.nr == 0);     /* 100 + 50 + 50 + 50 */
    CHECK(rows[0].cyc[LKL_SYSPROF_BIND_SW] == 50 && rows[0].cyc[LKL_SYSPROF_BIND_POST] == 40);

    /* a hold whose body never returned (exit, a rejected call): not counted, but the previous hold's deferred stages are still flushed (250 + 10 + 40 = 300: bucket 2) */
    lkl_sysprof_released(&pend, 5350, 5360, 5400);
    step[4] = 0;
    CHECK(lkl_sysprof_hold(rows, &pend, 231, step, 6000, 6010) == 0 && rows[231].n == 0 && rows[0].cyc[LKL_SYSPROF_UNBIND] == 10 && rows[0].cyc[LKL_SYSPROF_RELEASE] == 40);
    CHECK(rows[0].max == 300 && rows[0].hist[2] == 1 && rows[231].hist[2] == 0);
    step[4] = 6100; step[5] = 0;
    CHECK(lkl_sysprof_hold(rows, &pend, 231, step, 6000, 6010) == 0 && rows[231].n == 0);

    /* a hand-off to another CPU's TSC: backwards stamps are zero intervals, the call is still counted */
    pend.sw0 = 8500; pend.sw1 = 8000;
    step[0] = 9000; step[1] = 8000; step[2] = 8100; step[3] = 8200; step[4] = 8300; step[5] = 8400;
    CHECK(lkl_sysprof_hold(rows, &pend, 7, step, 9500, 9000) == 1);
    CHECK(rows[7].n == 1 && rows[7].cyc[LKL_SYSPROF_ACQ] == 0 && rows[7].cyc[LKL_SYSPROF_BIND] == 0 && rows[7].cyc[LKL_SYSPROF_IMPORT] == 100 && rows[7].cyc[LKL_SYSPROF_EXPORT] == 100);
    CHECK(rows[7].cyc[LKL_SYSPROF_BIND_SW] == 0 && rows[7].cyc[LKL_SYSPROF_BIND_POST] == 0 && pend.partial == 300);
    lkl_sysprof_released(&pend, 8400, 8450, 8500);

    /* the largest transport total is kept and the histogram counts every call that has been released */
    pend.sw0 = 10050; pend.sw1 = 10150;
    step[0] = 10000; step[1] = 10300; step[2] = 10400; step[3] = 10500; step[4] = 10600; step[5] = 10700;
    CHECK(lkl_sysprof_hold(rows, &pend, 202, step, 9990, 10000) == 1);
    CHECK(rows[7].max == 400 && rows[7].hist[2] == 1 && rows[7].cyc[LKL_SYSPROF_UNBIND] == 50 && rows[7].cyc[LKL_SYSPROF_RELEASE] == 50);       /* 300 + 50 + 50 */
    CHECK(rows[202].n == 2 && rows[202].max == 900 && rows[202].hist[3] == 1);                                                                  /* this call is not released yet */
    lkl_sysprof_released(&pend, 10700, 10710, 10750);
    pend.sw0 = 11010; pend.sw1 = 11050;
    step[0] = 11000; step[1] = 11100; step[2] = 11150; step[3] = 11200; step[4] = 11300; step[5] = 11350;
    CHECK(lkl_sysprof_hold(rows, &pend, 202, step, 10990, 11000) == 1);
    CHECK(rows[202].n == 3 && rows[202].max == 900 && rows[202].hist[3] == 2 && rows[202].cyc[LKL_SYSPROF_UNBIND] == 60 && rows[202].cyc[LKL_SYSPROF_RELEASE] == 290);      /* 600 + 10 + 40 = 650 */

    /* the tokens' tables are summed */
    memset(rows2, 0, sizeof(rows2));
    lkl_sysprof_sum(&rows2[202], &rows[202]);
    lkl_sysprof_sum(&rows2[202], &rows[202]);
    CHECK(rows2[202].n == 6 && rows2[202].max == 900 && rows2[202].hist[3] == 4 && rows2[202].cyc[LKL_SYSPROF_BODY] == 2 * rows[202].cyc[LKL_SYSPROF_BODY] &&
          rows2[202].cyc[LKL_SYSPROF_BIND_SW] == 2 * rows[202].cyc[LKL_SYSPROF_BIND_SW]);

    if (fails) {
        fprintf(stderr, "lkl_sysprof_host: %d failures\n", fails);
        return 1;
    }
    printf("lkl_sysprof_host: ok\n");
    return 0;
}
