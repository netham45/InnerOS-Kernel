/*
 * ps5_gtl.c - the PS5 scanout frame timeline (default off: -DLKL_GPU_TIMELINE=1, LKL_TARGET_GPU_TIMELINE in core/include/lkl_target.h).
 *
 * ZERO-COPY ROUTE (docs/PS5_ZERO_COPY_PRESENT.md): the readback / row-copy stages do not exist there (rb = pick = cp = 0 in every line): wait = first flush arrival -> the writers' fences retired and the present
 * is sent (GTL_START in sc_zc_pump; blk=4 says the fences were the reason), pr = the img_ready call, fd = present -> the compositor's done(seq) = the VideoOut flip latency, iv = present -> present.
 *
 * Why: the desktop presents ~30 frames/s on a 60 Hz output although the readback alone costs ~7 ms.  The scanout pipeline of core/dev/dev_gpu_scanout.c is strictly serial (one frame
 * in flight: the next flush's readback only starts after the previous frame's callback, sc_pump), so a frame costs  writer fences + readback + row copy + commit + the compositor's
 * frame callback, and the sum decides whether frames land on every vblank or every other one.  This file records those stages per frame for a bounded window and prints them.
 *
 * One ring line per presented frame inside a capture window (all times in microseconds of the console's CLOCK_MONOTONIC, the clock of the host log's `[N ms]` prefix):
 *   ps5: gtl n=<frame> t=<present-commit time> arr=<flushes merged into this frame> busy=<mask at the first arrival: 1 frame in flight, 2 readback running, 4 older flush waiting>
 *            blk=<why the pump had to wait: 1 readback busy, 2 frame in flight, 4 writer fences, 8 no free buffer> wait=<first flush arrival -> pump start>
 *            wake=<pump start -> readback executor began> rb=<readback transfer> pick=<readback done -> worker picked it up> cp=<row copy into the presenter buffer>
 *            pr=<presenter commit call> fd=<commit -> compositor frame callback> gap=<previous frame callback -> this frame's first flush> iv=<previous commit -> this commit>
 * and one summary line per window (interval histogram + averages).  A window is WIN_FRAMES frames starting at frame WIN_FIRST and again every WIN_PERIOD frames, WIN_MAX windows per boot.
 * Called from the gpu worker only, except GTL_RB_BEGIN / GTL_RB_END (the readback executor: two relaxed stores).
 */
#include "lkl_host.h"
#include "lkl_target.h"
#include "lkl_dev.h"
#include "dev_gpu.h"

#if LKL_TARGET_GPU_TIMELINE

#define WIN_FIRST   120u
#define WIN_FRAMES  300u
#define WIN_PERIOD  4000u
#define WIN_MAX     4u
#define LU(x) ((unsigned long long)(x))

static struct {
    /* frame under construction */
    lkl_u64 p_first, p_last;                /* first / last merged flush arrival */
    u32 p_arr, p_busy, p_blk;
    /* the frame in the pipeline */
    lkl_u64 c_first, c_start, c_cp, c_pr0, c_pr1, c_pick;
    u32 c_arr, c_busy, c_blk;
    int c_live;
    /* the executor's stamps (relaxed) */
    lkl_u64 rb_begin, rb_end;
    /* history */
    lkl_u64 prev_pr1, prev_fd;
    u32 nframes, win_idx, win_left;
    /* window sums */
    lkl_u64 s_wait, s_wake, s_rb, s_pick, s_cp, s_pr, s_fd, s_gap, s_arr, s_n;
    u32 h20, h36, hbig;
} T;

static lkl_u64
sub0(lkl_u64 a, lkl_u64 b)
{
    return a > b ? a - b : 0;
}

static int
capturing(void)
{
    return T.win_left != 0;
}

void
ps5_gtl_event(unsigned ev, lkl_u64 now, lkl_u64 arg)
{
    switch (ev) {
    case GTL_RB_BEGIN:
        __atomic_store_n(&T.rb_begin, now, __ATOMIC_RELAXED);
        return;
    case GTL_RB_END:
        __atomic_store_n(&T.rb_end, now, __ATOMIC_RELAXED);
        return;
    case GTL_ARRIVE:
        if (T.p_arr == 0) {
            T.p_first = now;
            T.p_busy = (u32)arg;
        }
        T.p_last = now;
        T.p_arr++;
        return;
    case GTL_BLOCK:
        T.p_blk |= (u32)arg;
        return;
    case GTL_START:                         /* the pump passed every gate: the pending flushes become the frame in the pipeline */
        T.c_first = T.p_first;
        T.c_arr = T.p_arr;
        T.c_busy = T.p_busy;
        T.c_blk = T.p_blk;
        T.c_start = now;
        T.c_live = 1;
        T.rb_begin = T.rb_end = 0;
        T.c_pick = T.c_cp = T.c_pr0 = T.c_pr1 = 0;
        T.p_first = T.p_last = 0;
        T.p_arr = T.p_busy = T.p_blk = 0;
        return;
    case GTL_PICK:
        if (T.c_live)
            T.c_pick = now;
        return;
    case GTL_COPY_DONE:
        if (T.c_live)
            T.c_cp = now;
        return;
    case GTL_PR0:
        if (T.c_live)
            T.c_pr0 = now;
        return;
    case GTL_PR1:
        if (T.c_live)
            T.c_pr1 = now;
        return;
    case GTL_FRAME_DONE:
        break;
    default:
        return;
    }
    /* GTL_FRAME_DONE: the compositor's callback for the committed frame */
    if (!T.c_live || T.c_pr1 == 0)
        return;
    {
        lkl_u64 rbb = __atomic_load_n(&T.rb_begin, __ATOMIC_RELAXED), rbe = __atomic_load_n(&T.rb_end, __ATOMIC_RELAXED);
        lkl_u64 wait = sub0(T.c_start, T.c_first), wake = rbb ? sub0(rbb, T.c_start) : 0, rb = rbb && rbe ? sub0(rbe, rbb) : 0;
        lkl_u64 pick = T.c_pick && rbe ? sub0(T.c_pick, rbe) : 0;
        lkl_u64 cpb = T.c_pick ? T.c_pick : T.c_start, cp = T.c_cp ? sub0(T.c_cp, cpb) : 0;
        lkl_u64 pr = sub0(T.c_pr1, T.c_pr0), fd = sub0(now, T.c_pr1), gap = T.prev_fd && T.c_first > T.prev_fd ? T.c_first - T.prev_fd : 0;
        lkl_u64 iv = T.prev_pr1 ? sub0(T.c_pr1, T.prev_pr1) : 0;

        T.nframes++;
        if (T.win_left == 0 && T.win_idx < WIN_MAX &&
            (T.nframes == WIN_FIRST || (T.nframes > WIN_FIRST && (T.nframes - WIN_FIRST) % WIN_PERIOD == 0))) {
            T.win_left = WIN_FRAMES;
            T.win_idx++;
            T.s_wait = T.s_wake = T.s_rb = T.s_pick = T.s_cp = T.s_pr = T.s_fd = T.s_gap = T.s_arr = T.s_n = 0;
            T.h20 = T.h36 = T.hbig = 0;
        }
        if (capturing()) {
            lkl_printf("ps5: gtl n=%u t=%llu arr=%u busy=%x blk=%x wait=%llu wake=%llu rb=%llu pick=%llu cp=%llu pr=%llu fd=%llu gap=%llu iv=%llu\n", T.nframes, LU(T.c_pr1), T.c_arr, T.c_busy,
                       T.c_blk, LU(wait), LU(wake), LU(rb), LU(pick), LU(cp), LU(pr), LU(fd), LU(gap), LU(iv));
            T.s_wait += wait; T.s_wake += wake; T.s_rb += rb; T.s_pick += pick; T.s_cp += cp; T.s_pr += pr; T.s_fd += fd; T.s_gap += gap; T.s_arr += T.c_arr; T.s_n++;
            if (iv != 0) {
                if (iv <= 20000)
                    T.h20++;
                else if (iv <= 36000)
                    T.h36++;
                else
                    T.hbig++;
            }
            if (--T.win_left == 0 && T.s_n != 0)
                lkl_printf("ps5: gtl sum win=%u frames=%llu iv_le20ms=%u iv_le36ms=%u iv_gt36ms=%u avg_us: wait=%llu wake=%llu rb=%llu pick=%llu cp=%llu pr=%llu fd=%llu gap=%llu arr_x100=%llu\n",
                           T.win_idx, LU(T.s_n), T.h20, T.h36, T.hbig, LU(T.s_wait / T.s_n), LU(T.s_wake / T.s_n), LU(T.s_rb / T.s_n), LU(T.s_pick / T.s_n), LU(T.s_cp / T.s_n),
                           LU(T.s_pr / T.s_n), LU(T.s_fd / T.s_n), LU(T.s_gap / T.s_n), LU(T.s_arr * 100 / T.s_n));
        }
        T.prev_pr1 = T.c_pr1;
        T.prev_fd = now;
        T.c_live = 0;
    }
}

#endif
