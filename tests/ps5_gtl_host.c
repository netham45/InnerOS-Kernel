/* Host test of core/target/ps5/ps5_gtl.c (the default-off scanout frame timeline): drives ps5_gtl_event with synthetic times and checks the ring lines. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "lkl_host.h"
#include "lkl_target.h"
#include "lkl_dev.h"
#include "dev_gpu.h"

static char ring[1 << 20];
static unsigned ring_len;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(ring + ring_len, sizeof(ring) - ring_len, fmt, ap);
    va_end(ap);
    ring_len += (unsigned)n;
    return n;
}

#include "../core/target/ps5/ps5_gtl.c"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* one full frame: first flush arrives at a, the pump starts at a + wait, readback executor begins +wake, ends +rb, the worker picks it +pick, the copy ends +cp, commit takes pr, the
 * compositor callback comes fd after the commit; returns the callback time. */
static lkl_u64 frame(lkl_u64 a, unsigned arr, unsigned busy, unsigned blk, lkl_u64 wait, lkl_u64 wake, lkl_u64 rb, lkl_u64 pick, lkl_u64 cp, lkl_u64 pr, lkl_u64 fd)
{
    lkl_u64 t = a;
    unsigned i;

    for (i = 0; i < arr; i++)
        ps5_gtl_event(GTL_ARRIVE, a + i * 100, busy);
    if (blk)
        ps5_gtl_event(GTL_BLOCK, a + 50, blk);
    t = a + wait;
    ps5_gtl_event(GTL_START, t, 0);
    ps5_gtl_event(GTL_RB_BEGIN, t + wake, 0);
    ps5_gtl_event(GTL_RB_END, t + wake + rb, 0);
    t += wake + rb + pick;
    ps5_gtl_event(GTL_PICK, t, 0);
    t += cp;
    ps5_gtl_event(GTL_COPY_DONE, t, 0);
    ps5_gtl_event(GTL_PR0, t, 0);
    t += pr;
    ps5_gtl_event(GTL_PR1, t, 0);
    t += fd;
    ps5_gtl_event(GTL_FRAME_DONE, t, 0);
    return t;
}

int main(void)
{
    lkl_u64 t = 1000000;
    unsigned i;
    const char *p;

    for (i = 1; i < 120; i++)                                   /* frames before the first window print nothing */
        t = frame(t + 500, 1, 0, 0, 100, 50, 7000, 30, 4000, 300, 9000);
    CHECK(ring_len == 0);
    /* frame 120 opens the window: 2 merged flushes, a frame was in flight and the pump waited on it (blk 2) */
    t = frame(t + 500, 2, 1, 2, 800, 60, 7000, 40, 4100, 250, 16000);
    p = strstr(ring, "ps5: gtl n=120 ");
    CHECK(p != NULL);
    CHECK(p && strstr(p, "arr=2 busy=1 blk=2 wait=800 wake=60 rb=7000 pick=40 cp=4100 pr=250 fd=16000 gap=") != NULL);
    CHECK(p && strstr(p, " iv=") != NULL);
    /* the next frames: 36 ms apart = every second vblank; a short one; a long one */
    for (i = 0; i < 100; i++)
        t = frame(t + 500, 1, 0, 0, 100, 50, 7000, 30, 4000, 300, 20000);
    CHECK(strstr(ring, "ps5: gtl n=220 ") != NULL);
    for (i = 0; i < 199; i++)
        t = frame(t + 500, 1, 0, 0, 100, 50, 7000, 30, 4000, 300, 12000);
    p = strstr(ring, "ps5: gtl sum win=1 frames=300 ");
    CHECK(p != NULL);
    CHECK(p && strstr(p, "iv_le20ms=") != NULL && strstr(p, " iv_gt36ms=0 ") != NULL);
    CHECK(strstr(ring, "ps5: gtl n=421 ") == NULL);             /* the window is closed: no more lines until the next one */
    {   /* every line fits the ring's 199 character limit */
        const char *l = ring;
        while (*l) {
            const char *e = strchr(l, '\n');
            CHECK(e != NULL && (unsigned)(e - l) < 199);
            if (e == NULL)
                break;
            l = e + 1;
        }
    }
    {   /* the ZERO-COPY route (core/dev/dev_gpu_scanout.c sc_zc_pump / gpu_sc_img_done): ARRIVE, BLOCK(4 = writer fences), START, PR0, PR1, FRAME_DONE and NO readback / pick / copy stamps */
        lkl_u64 a = t + 700, st;

        ps5_gtl_event(GTL_ARRIVE, a, 0);
        ps5_gtl_event(GTL_BLOCK, a + 20, 4);
        ps5_gtl_event(GTL_START, a + 2500, 0);          /* fences retired 2.5 ms after the flush */
        ps5_gtl_event(GTL_PR0, a + 2500, 0);
        ps5_gtl_event(GTL_PR1, a + 2650, 0);            /* img_ready took 150 us */
        st = a + 2650 + 16400;
        ps5_gtl_event(GTL_FRAME_DONE, st, 0);           /* done(seq) 16.4 ms later = the VideoOut flip latency */
        p = strstr(ring, "ps5: gtl sum win=1");
        CHECK(p != NULL);                               /* window 1 already closed: this frame is outside a window, so no line; the next window opens later */
        /* force a fresh window: frames until nframes == 120 + 4000 */
        for (i = 0; i < 3900; i++)
            t = frame(st + 500 + i, 1, 0, 0, 100, 50, 7000, 30, 4000, 300, 12000);
        {
            lkl_u64 b = t + 700;

            ps5_gtl_event(GTL_ARRIVE, b, 0);
            ps5_gtl_event(GTL_BLOCK, b + 20, 4);
            ps5_gtl_event(GTL_START, b + 2500, 0);
            ps5_gtl_event(GTL_PR0, b + 2500, 0);
            ps5_gtl_event(GTL_PR1, b + 2650, 0);
            ps5_gtl_event(GTL_FRAME_DONE, b + 2650 + 16400, 0);
        }
        p = strstr(ring, "ps5: gtl n=4120 ");
        CHECK(p != NULL && strstr(p, "arr=1 busy=0 blk=4 wait=2500 wake=0 rb=0 pick=0 cp=0 pr=150 fd=16400 gap=") != NULL);
    }
    if (fails == 0)
        printf("ps5_gtl_host: ok\n");
    return fails != 0;
}
