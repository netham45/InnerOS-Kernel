#ifndef LKL_GPU_FRAME_GAP_H
#define LKL_GPU_FRAME_GAP_H
/* A pause in an animation, and who was drawing during it.  The scanout shows frames at a steady rate, stops for 100 ms or more and
 * goes on: the line printed at the frame that ends the pause carries the SUBMIT_3D count of every guest GPU context since the frame
 * before it.  The display's own context submitting means it composited and the frame did not arrive (the display path); only
 * application contexts submitting means they drew without presenting (loading, uploads, shader builds, or a stuck present); no
 * submits means nobody was drawing (a static screen, or the application waiting on something that is not the GPU). */

#define GPU_GAP_MS          100u   /* a pause */
#define GPU_GAP_STEP_MAX_MS 40u    /* consecutive frames this close (25 fps and up) are an animation ... */
#define GPU_GAP_RUN         30u    /* ... once this many of them came in a row */
#define GPU_GAP_LINE_MS     1000u  /* at most one line a second */
#define GPU_GAP_LINES       512u   /* and this many a boot */
#define GPU_GAP_TOP         4u     /* contexts named per line */

/* Late frames of an animation, and who was drawing in them.  A frame that follows an on-time one by more than GPU_LATE_MS but
 * less than a pause is late.  Every GPU_LATE_REPORT_MS with animation in it, one line says per context in how many of the late
 * frames, and of all the animating ones, it submitted: an application that draws in late frames more often than in the others is
 * what the display was waiting behind; "nobody" counts late frames in which no context submitted at all. */
#define GPU_LATE_MS         25u    /* one and a half refreshes at 60 Hz */
#define GPU_LATE_REPORT_MS  15000u
#define GPU_LATE_TOP        6u     /* contexts named per line */
#define GPU_FRAME_ANIMATING 1u
#define GPU_FRAME_LATE      2u

struct gpu_frame_gap {
    unsigned long long last_ms, line_ms, late_line_ms;
    unsigned epoch;                 /* advances with every frame: a context's count is valid while its epoch is this one */
    unsigned run, lines;
    unsigned prev_step_ms, animating, late, nobody;     /* since the last late-frame line */
};

/* What the frame presented at now_ms is: GPU_FRAME_ANIMATING (the one before it was on time), and GPU_FRAME_LATE.  Call before
 * gpu_frame_gap_present, which moves the previous frame's time. */
static inline unsigned gpu_frame_gap_pace(struct gpu_frame_gap *s, unsigned long long now_ms)
{
    const unsigned long long step = s->last_ms ? now_ms - s->last_ms : 0;
    const unsigned prev = s->prev_step_ms;

    s->prev_step_ms = step > GPU_GAP_MS ? GPU_GAP_MS : (unsigned)step;
    if (!prev || prev > GPU_LATE_MS || step >= GPU_GAP_MS)
        return 0;
    return GPU_FRAME_ANIMATING | (step > GPU_LATE_MS ? GPU_FRAME_LATE : 0);
}

/* True when a late-frame line is due; the counts are then the caller's to print and clear. */
static inline int gpu_frame_gap_late_due(struct gpu_frame_gap *s, unsigned long long now_ms)
{
    if (!s->late_line_ms)
        s->late_line_ms = now_ms;
    if (now_ms - s->late_line_ms < GPU_LATE_REPORT_MS)
        return 0;
    s->late_line_ms = now_ms;
    return s->animating != 0;
}

/* A SUBMIT_3D of the context that owns *epoch / *count. */
static inline void gpu_frame_gap_submit(const struct gpu_frame_gap *s, unsigned *epoch, unsigned *count)
{
    if (*epoch != s->epoch) {
        *epoch = s->epoch;
        *count = 0;
    }
    (*count)++;
}

/* A presented frame at now_ms.  Returns the length in ms of the pause it ends when that is to be reported, else 0.  The counts to
 * report are those of epoch s->epoch; the caller then advances it. */
static inline unsigned gpu_frame_gap_present(struct gpu_frame_gap *s, unsigned long long now_ms)
{
    const unsigned long long step = s->last_ms ? now_ms - s->last_ms : 0;
    unsigned report = 0;

    if (s->last_ms && step <= GPU_GAP_STEP_MAX_MS) {
        s->run++;
    } else {
        if (step >= GPU_GAP_MS && s->run >= GPU_GAP_RUN && s->lines < GPU_GAP_LINES &&
            (!s->lines || now_ms - s->line_ms >= GPU_GAP_LINE_MS)) {
            report = step > 0xffffffffull ? 0xffffffffu : (unsigned)step;
            s->line_ms = now_ms;
            s->lines++;
        }
        s->run = 0;
    }
    s->last_ms = now_ms;
    return report;
}

#endif
