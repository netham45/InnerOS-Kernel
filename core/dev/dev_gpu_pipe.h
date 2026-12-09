/*
 * dev_gpu_pipe.h - the display-pipeline instrumentation of the virtio-gpu device (docs/PS5_DISPLAY_PIPELINE.md).  Compiled in only with -DLKL_GPU_PIPE=1 (default off: every GPIPE_* hook below is an empty
 * statement and none of this exists in the blob).
 *
 * WHAT IT RECORDS (all in memory, nothing is printed from the gpu worker; lkl_dev_gpu_pipe_dump() prints the deltas since its previous call, from the 15 s profile dump):
 *   - a FRAME ID.  A frame is the batch of RESOURCE_FLUSHes the scanout merges into one presenter commit.  The zero-copy routes use the wire sequence number of ps5_zc_scanout.present(seq) / done(seq) as the id, so the
 *     compositor's own stage histograms (which it keys by that seq) line up with this side's; the shm routes (2D / blob copy, virgl readback) count frames locally (the shm protocol has no id).
 *   - per-frame STAGE TIMESTAMPS (gpu_now_ns(), the clock of the host log): the guest's flush arriving at the core (enq), taken by the worker, parked, the pump's gates passing (launch), readback begin / end / picked up,
 *     copy done, presenter call begin / end, the compositor's done, the flush answered.  Per-stage latency histograms (4 sub-buckets per octave), per route.
 *   - why the pump had to wait (block reason counters and the gate wait split by the dominant reason), merged flushes per frame, frame interval, the guest's turnaround (previous done -> next first flush).
 *   - the serial lkl-gpu worker: busy fraction by activity (jobs / events / readback completions / presenter timers), idle time, inbox depth at every dequeue, the longest single occupancy (command type, context),
 *     per-command-type queue wait / occupancy / enqueue -> answered.
 *   - per context: submits, bytes, queue wait, worker occupancy, SUBMIT_STATUS latency, fence latency (enqueue -> answered).
 *   - the guest cursor's path: cursorq enqueue -> the pointer position written to the compositor's socket.
 */
#ifndef LKL_DEV_GPU_PIPE_H
#define LKL_DEV_GPU_PIPE_H

struct gpu_dev;
struct gpu_job;
struct gpu_ctx;

/* routes of a frame */
enum { GPR_NONE = 0, GPR_COPY2D = 1, GPR_BLOB = 2, GPR_RB3D = 3, GPR_ZC3D = 4, GPR_ZCDUMB = 5, GPR_ZCBLOB = 6, GPR_N = 7 };
/* why the pump could not present (the GTL_BLOCK masks, plus 16 = the compositor still holds this image) */
#define GPB_RB     1u
#define GPB_INFL   2u
#define GPB_WRIT   4u
#define GPB_NOBUF  8u
#define GPB_IMG    16u
/* worker activities */
enum { GPW_JOB = 0, GPW_EVENT, GPW_RB, GPW_TICK, GPW_N };
/* notes */
enum { GPN_FRAME_TIMEOUT = 0, GPN_ZC_TIMEOUT, GPN_RB_FAIL, GPN_DROPPED, GPN_N };
/* frame events from the scanout */
enum { GPE_PR0 = 1, GPE_RB_BEGIN, GPE_RB_END, GPE_PICK, GPE_COPY_DONE };

#if LKL_TARGET_GPU_PIPE
/* stage histograms: 4 sub-buckets per octave of microseconds (b[0] = under 1 us, up to about 1 s) */
#define GPP_NB 88u
struct gpipe_h { lkl_u64 n, sum, max; lkl_u32 b[GPP_NB]; };
/* a small-value histogram: exact counts of 0 .. 32, c[33] = more */
#define GPP_LIN 34u
struct gpipe_l { lkl_u64 n, sum, max; lkl_u32 c[GPP_LIN]; };
/* stage ids (gpipe.st[]) */
enum {
    GPS_FL_QUEUE = 0,   /* a RESOURCE_FLUSH: queued by the lease holder -> taken by the worker */
    GPS_FL_TOTAL,       /* a RESOURCE_FLUSH: queued -> answered (the guest's flip event) */
    GPS_HOLD,           /* the frame's first flush: taken by the worker -> parked for the frame (held in its writers' context queue until their streams' statuses came back) */
    GPS_GATE0,          /* the frame's first flush parked -> the pump launched the frame, by the dominant reason the pump had to wait: none */
    GPS_GATE_RB,        /*   a readback in flight */
    GPS_GATE_INFL,      /*   the previous frame still waits for the compositor's done */
    GPS_GATE_WRIT,      /*   the writers' fences (GPU) had not retired */
    GPS_GATE_NOBUF,     /*   no free presenter buffer */
    GPS_GATE_IMG,       /*   the compositor still holds this image (zero-copy: one present per image) */
    GPS_WAKE,           /* launch -> the readback executor began (shm route, virgl readback) */
    GPS_RB,             /* the readback transfer (vtest GET) */
    GPS_PICK,           /* readback done -> the worker picked it up */
    GPS_COPY,           /* the row copy into the presenter buffer (launch or pick -> copy done) */
    GPS_PRESENT,        /* the presenter call (Wayland commit / present request written to the socket) */
    GPS_ANSWER,         /* the compositor's done -> a flush of this frame answered to the guest */
    GPS_IV,             /* previous present -> this present */
    GPS_GUEST,          /* previous frame's done -> the next frame's first flush queued: the guest's own turnaround */
    GPS_CUR_SEND,       /* a cursorq request queued -> the pointer position / image written to the compositor's socket */
    GPS_N
};
#define GPT_N 35u       /* command types: 0x100.. 0x10f, 0x200 .. 0x20f, 0x300, 0x301, other */
#define GPP_CTX 32u     /* per-context rows; slots above share the last row */
#define GPP_RING 64u
struct gpipe_frec { lkl_u32 id, route, arr, blk; lkl_u64 t_done_ns; lkl_u32 gate, wake, rb, pick, cp, pr, flip, ans, e2e, gap, iv; };
struct gpipe_cmd { struct gpipe_h q, occ, tot; };
struct gpipe_ctx { lkl_u32 used, id; char name[16]; lkl_u64 submits, bytes; struct gpipe_h q, work, status, fence; };
struct gpipe {
    struct gpipe_h st[GPS_N];
    struct gpipe_h flip[GPR_N], e2e[GPR_N];     /* present -> done, first flush queued -> done, by route */
    struct gpipe_l arr;                         /* flushes merged into one frame */
    lkl_u64 frames[GPR_N], flushes;
    lkl_u64 blk[5];                             /* pump refusals by reason (GPB_RB, INFL, WRIT, NOBUF, IMG) */
    lkl_u64 notes[GPN_N];
    lkl_u64 busy_ns[GPW_N], idle_ns, n_job, n_ev;
    struct gpipe_l inq;                         /* the inbox depth at every dequeue */
    lkl_u64 occ_max_ns;
    lkl_u32 occ_max_type, occ_max_ctx;
    struct gpipe_cmd cmd[GPT_N];
    struct gpipe_ctx ctx[GPP_CTX];
    struct gpipe_frec ring[GPP_RING];
    lkl_u32 ring_n;                             /* frames recorded since boot (ring index = n % GPP_RING) */
};
extern struct gpipe gpu_pipe;
lkl_u64 gpu_pipe_h_pct_us(const struct gpipe_h *h, unsigned pct);     /* upper bound of the bucket holding the percentile, in us (0 when empty) */
lkl_u64 gpu_pipe_h_avg_us(const struct gpipe_h *h);
void gpu_pipe_reset(void);
void gpu_pipe_clear(void);                                           /* statistics start over, the contexts keep their identity */
#endif

#if LKL_TARGET_GPU_PIPE
void gpu_pipe_enq(struct gpu_job *j);
void gpu_pipe_take_stamp(struct gpu_job *j);
void gpu_pipe_take(struct gpu_dev *g, struct gpu_job *j);
void gpu_pipe_pop(struct gpu_dev *g);
void gpu_pipe_occ(struct gpu_dev *g, unsigned type, unsigned ctx_id, unsigned long long t0_ns);
void gpu_pipe_busy(unsigned what, unsigned long long ns);
void gpu_pipe_idle(unsigned long long ns);
void gpu_pipe_job_done(struct gpu_dev *g, struct gpu_job *j);
void gpu_pipe_flush_park(struct gpu_dev *g, struct gpu_job *j);
void gpu_pipe_block(unsigned mask);
void gpu_pipe_launch(struct gpu_dev *g, unsigned route, unsigned id);
void gpu_pipe_ev(unsigned ev);
void gpu_pipe_presented(void);
void gpu_pipe_done(struct gpu_dev *g);
void gpu_pipe_note(unsigned what);
void gpu_pipe_ctx_create(struct gpu_dev *g, unsigned slot, unsigned id, const char *name);
void gpu_pipe_submit(struct gpu_dev *g, struct gpu_ctx *c, unsigned njobs, unsigned bytes);
void gpu_pipe_status(struct gpu_dev *g, struct gpu_ctx *c);
void gpu_pipe_cursor_sent(struct gpu_job *j);
#define GPIPE_ENQ(j)               gpu_pipe_enq(j)
#define GPIPE_TAKE_STAMP(j)        gpu_pipe_take_stamp(j)
#define GPIPE_TAKE(g, j)           gpu_pipe_take((g), (j))
#define GPIPE_POP(g)               gpu_pipe_pop(g)
#define GPIPE_OCC(g, type, ctx, t0) gpu_pipe_occ((g), (type), (ctx), (t0))
#define GPIPE_JOB_DONE(g, j)       gpu_pipe_job_done((g), (j))
#define GPIPE_TSC()                __builtin_ia32_rdtsc()
#define GPIPE_START(j)             ((j)->pp_start = GPIPE_TSC())
#define GPIPE_BATCH_START(j, lead) ((j)->pp_start = (lead)->pp_start)
#define GPIPE_FENCE_ARM(j)         ((j)->pp_fence = GPIPE_TSC())
#define GPIPE_FENCE_FAIL(j)        ((j)->pp_fence = 0)
#define GPIPE_FENCE_DONE(j, tsc)   ((j)->pp_done = (tsc))
/* First result-ready boundary wins (some replies are held by fence ordering). */
#define GPIPE_RESULT(j)            do { if ((j)->pp_done == 0) (j)->pp_done = GPIPE_TSC(); } while (0)
#define GPIPE_NOTIFIED(j)          do { if ((j)->pp_start != 0) gpc_record((j), GPIPE_TSC()); } while (0)
#define GPIPE_FLUSH_PARK(g, j)     gpu_pipe_flush_park((g), (j))
#define GPIPE_BLOCK(mask)          gpu_pipe_block(mask)
#define GPIPE_LAUNCH(g, route, id) gpu_pipe_launch((g), (route), (id))
#define GPIPE_EV(ev)               gpu_pipe_ev(ev)
#define GPIPE_PRESENTED()          gpu_pipe_presented()
#define GPIPE_DONE(g)              gpu_pipe_done(g)
#define GPIPE_NOTE(what)           gpu_pipe_note(what)
#define GPIPE_CTX_CREATE(g, slot, id, name) gpu_pipe_ctx_create((g), (slot), (id), (name))
#define GPIPE_SUBMIT(g, c, n, bytes) gpu_pipe_submit((g), (c), (n), (bytes))
#define GPIPE_STATUS(g, c)         gpu_pipe_status((g), (c))
#define GPIPE_CURSOR_SENT(j)       gpu_pipe_cursor_sent(j)
/* statement `stmt` timed as worker activity `what` (the worker's busy fraction) */
#define GPIPE_BUSY(what, stmt)     do { unsigned long long _pt = gpu_now_ns(); stmt; gpu_pipe_busy((what), gpu_now_ns() - _pt); } while (0)
#define GPIPE_IDLE(stmt)           do { unsigned long long _pt = gpu_now_ns(); stmt; gpu_pipe_idle(gpu_now_ns() - _pt); } while (0)
#else
#define GPIPE_ENQ(j)               ((void)0)
#define GPIPE_TAKE_STAMP(j)        ((void)0)
#define GPIPE_TAKE(g, j)           ((void)0)
#define GPIPE_POP(g)               ((void)0)
#define GPIPE_OCC(g, type, ctx, t0) ((void)0)
#define GPIPE_JOB_DONE(g, j)       ((void)0)
#define GPIPE_START(j)             ((void)0)
#define GPIPE_BATCH_START(j, lead) ((void)0)
#define GPIPE_FENCE_ARM(j)         ((void)0)
#define GPIPE_FENCE_FAIL(j)        ((void)0)
#define GPIPE_FENCE_DONE(j, tsc)   ((void)0)
#define GPIPE_RESULT(j)            ((void)0)
#define GPIPE_NOTIFIED(j)          ((void)0)
#define GPIPE_FLUSH_PARK(g, j)     ((void)0)
#define GPIPE_BLOCK(mask)          ((void)0)
#define GPIPE_LAUNCH(g, route, id) ((void)0)
#define GPIPE_EV(ev)               ((void)0)
#define GPIPE_PRESENTED()          ((void)0)
#define GPIPE_DONE(g)              ((void)0)
#define GPIPE_NOTE(what)           ((void)0)
#define GPIPE_CTX_CREATE(g, slot, id, name) ((void)0)
#define GPIPE_SUBMIT(g, c, n, bytes) ((void)0)
#define GPIPE_STATUS(g, c)         ((void)0)
#define GPIPE_CURSOR_SENT(j)       ((void)0)
#define GPIPE_BUSY(what, stmt)     stmt
#define GPIPE_IDLE(stmt)           stmt
#endif

#endif /* LKL_DEV_GPU_PIPE_H */
