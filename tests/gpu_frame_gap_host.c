/* The frame-gap record (core/dev/gpu_frame_gap.h): a pause is reported only when it interrupts an animation, at most once a
 * second, and a context's submit count covers exactly the time since the last presented frame.
 * cc -std=gnu11 -Wall -Werror -Icore/dev tests/gpu_frame_gap_host.c && ./a.out */
#include <assert.h>
#include <stdio.h>
#include "gpu_frame_gap.h"

static unsigned long long now = 10000;
static struct gpu_frame_gap s;
static unsigned epoch, count;

static unsigned frame(unsigned after_ms)
{
    now += after_ms;
    const unsigned gap = gpu_frame_gap_present(&s, now);
    s.epoch++;
    return gap;
}

static void animate(unsigned frames)
{
    while (frames--)
        assert(frame(16) == 0);
}

int main(void)
{
    /* a static screen redrawn now and then is not a pause */
    assert(frame(16) == 0);
    assert(frame(500) == 0);
    assert(frame(500) == 0);
    /* too short an animation before it */
    animate(10);
    assert(frame(300) == 0);
    /* an animation that stops and goes on; a slow frame below 100 ms is not one */
    animate(40);
    assert(frame(90) == 0);
    animate(40);
    assert(frame(250) == 250);
    /* at most one line a second */
    animate(40);
    assert(frame(150) == 0);
    animate(60);
    assert(frame(150) == 150);

    /* the count covers only what was submitted since the last frame */
    gpu_frame_gap_submit(&s, &epoch, &count);
    gpu_frame_gap_submit(&s, &epoch, &count);
    assert(count == 2 && epoch == s.epoch);
    animate(1);
    assert(epoch != s.epoch);
    gpu_frame_gap_submit(&s, &epoch, &count);
    assert(count == 1);

    /* bounded for the whole boot */
    unsigned lines = s.lines;
    for (unsigned i = 0; i < 2 * GPU_GAP_LINES; i++) {
        animate(80);
        if (frame(120))
            lines++;
    }
    assert(lines == GPU_GAP_LINES);
    puts("gpu_frame_gap_host: PASS");
    return 0;
}
