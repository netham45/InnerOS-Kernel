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

    /* late frames: only those that follow an on-time one and are shorter than a pause */
    struct gpu_frame_gap p = { 0 };
    unsigned long long t = 1000;
    static const struct { unsigned after, pace; } step[] = {
        { 0, 0 }, { 16, 0 }, { 17, GPU_FRAME_ANIMATING }, { 33, GPU_FRAME_ANIMATING | GPU_FRAME_LATE },
        { 33, 0 }, { 16, 0 }, { 16, GPU_FRAME_ANIMATING }, { 500, 0 }, { 16, 0 },
    };
    for (unsigned i = 0; i < sizeof(step) / sizeof(step[0]); i++) {
        t += step[i].after;
        assert(gpu_frame_gap_pace(&p, t) == step[i].pace);
        gpu_frame_gap_present(&p, t);
    }
    /* one line per window, and none for a window without animation */
    assert(!gpu_frame_gap_late_due(&p, 1000));
    p.animating = 3;
    assert(!gpu_frame_gap_late_due(&p, 1000 + GPU_LATE_REPORT_MS - 1));
    assert(gpu_frame_gap_late_due(&p, 1000 + GPU_LATE_REPORT_MS));
    p.animating = 0;
    assert(!gpu_frame_gap_late_due(&p, 1000 + 2 * GPU_LATE_REPORT_MS));
    puts("gpu_frame_gap_host: PASS");
    return 0;
}
