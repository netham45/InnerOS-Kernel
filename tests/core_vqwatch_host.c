/*
 * Host test of the virtqueue stagnation logic (core/dev/dev_vq_watch.h): kick-stuck and done-stuck detection, the report ladder, reset on progress, u16 wrap.
 */
#include <stdio.h>
#include <string.h>

#include "../core/dev/dev_vq_watch.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define MS 1000000ull

int main(void)
{
    struct dev_vq_watch_st s = { 0 };
    unsigned long long k, d, t = 1000 * MS;
    unsigned int rc;

    /* ladder */
    CHECK(dev_vq_watch_step(0) == 0 && dev_vq_watch_step(1999) == 0 && dev_vq_watch_step(2000) == 1 && dev_vq_watch_step(9999) == 1);
    CHECK(dev_vq_watch_step(10000) == 2 && dev_vq_watch_step(59999) == 2 && dev_vq_watch_step(60000) == 3 && dev_vq_watch_step(120000) == 4);

    /* idle queue: nothing outstanding, never stuck */
    CHECK(dev_vq_watch_sample(&s, 5, 5, 5, t, &k, &d) == 0 && k == 0 && d == 0);
    CHECK(dev_vq_watch_sample(&s, 5, 5, 5, t + 10000 * MS, &k, &d) == 0 && k == 0 && d == 0);

    /* a kick that never arrived: avail moved to 8, last_avail stays 5, used 5 */
    t += 20000 * MS;
    CHECK(dev_vq_watch_sample(&s, 8, 5, 5, t, &k, &d) == 0 && k == 0);          /* first sight of the stagnation */
    CHECK(dev_vq_watch_sample(&s, 8, 5, 5, t + 1900 * MS, &k, &d) == 0 && k == 1900);
    rc = dev_vq_watch_sample(&s, 8, 5, 5, t + 2000 * MS, &k, &d);
    CHECK(rc == 1 && k == 2000 && d == 0);                                       /* kick, step 1 */
    CHECK(dev_vq_watch_sample(&s, 8, 5, 5, t + 2250 * MS, &k, &d) == 0 && k == 2250);   /* same step: silent */
    CHECK(dev_vq_watch_sample(&s, 8, 5, 5, t + 10000 * MS, &k, &d) == 1 && k == 10000); /* step 2 */
    /* the device takes them: progress resets the stagnation */
    CHECK(dev_vq_watch_sample(&s, 8, 8, 5, t + 10250 * MS, &k, &d) == 0 && k == 0 && d == 0);

    /* a completion that never arrived: taken (last_avail 8) but used stays 5 */
    memset(&s, 0, sizeof(s));
    t += 20000 * MS;
    CHECK(dev_vq_watch_sample(&s, 8, 8, 5, t, &k, &d) == 0);
    CHECK(dev_vq_watch_sample(&s, 8, 8, 5, t + 2500 * MS, &k, &d) == 2 && d == 2500 && k == 0);
    CHECK(dev_vq_watch_sample(&s, 9, 9, 6, t + 2750 * MS, &k, &d) == 0 && d == 0);          /* used moved: reset (owned is 3 again, a new stagnation starts) */
    CHECK(dev_vq_watch_sample(&s, 9, 9, 9, t + 3000 * MS, &k, &d) == 0 && d == 0 && k == 0); /* all done */

    /* u16 wrap: avail 2 (wrapped), last_avail 65534, used 65534 -> 4 unprocessed */
    memset(&s, 0, sizeof(s));
    t += 20000 * MS;
    CHECK(dev_vq_watch_sample(&s, 2, 65534, 65534, t, &k, &d) == 0);
    CHECK(dev_vq_watch_sample(&s, 2, 65534, 65534, t + 3000 * MS, &k, &d) == 1 && k == 3000);

    printf("core_vqwatch_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
