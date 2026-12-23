/*
 * stutter.h - who the game's threads waited for, and what each of them did during a late frame.  Always on (LKL_PF builds), bounded, printed to the log ring.
 *
 * Three inputs, all cheap:
 *   - a wait record for every block of a target thread of at least LKL_ST_MIN_NS, from the guest scheduler (who woke it, on what, how long it slept and how long from the wake until it ran);
 *   - a sample of every target thread's state every LKL_ST_SAMPLE_MS (running, queued for a CPU, blocked in Linux on what, or off the CPU outside Linux);
 *   - a late frame from the display (core/dev/gpu_frame_gap.h).
 * Every LKL_ST_WINDOW_NS the printer writes: the window's wait-for edges by time (`stutter edge`), what the late frames' longest waits were and who released them (`stutter late-by`), where each
 * thread's time went inside late frames (`stutter late-th`) and the worst late frame thread by thread (`stutter worst`).
 *
 * Portable: no kernel call, no allocation.  Writers of waits may run on any CPU at once; samples and ticks belong to one thread; late frames come from one thread.
 */
#ifndef LKL_STUTTER_H
#define LKL_STUTTER_H

#include "lkl_core_abi.h"
#include "uapi/asm/host_ops.h"          /* struct lkl_stutter_note */

#define LKL_ST_MIN_NS      100000ull            /* a shorter block cannot make a frame late: not recorded */
#define LKL_ST_SAMPLE_MS   5u
#define LKL_ST_WINDOW_NS   15000000000ull
#define LKL_ST_WAITS       4096u                /* powers of two */
#define LKL_ST_SAMPLES     4096u
#define LKL_ST_LATES       16u
#define LKL_ST_NAMES       512u
#define LKL_ST_EDGES       512u
#define LKL_ST_BY          256u
#define LKL_ST_THREADS     64u
#define LKL_ST_PCS         256u

/* A sample's state. */
enum { LKL_ST_USER = 0, LKL_ST_LINUX, LKL_ST_QUEUED, LKL_ST_BLOCKED, LKL_ST_OFF, LKL_ST_STATES };
/* What a wait or a blocked sample is on. */
enum { LKL_ST_FUTEX = 0, LKL_ST_IOCTL, LKL_ST_IO, LKL_ST_POLL, LKL_ST_SLEEP, LKL_ST_FAULT, LKL_ST_KERNEL, LKL_ST_SYS };

struct lkl_st_wait {
    lkl_u64 seq;                                 /* 1 + its index: published last */
    lkl_u64 end_ns, block_ns, run_ns, obj;
    lkl_u32 tid, waker, cls, nr;
};
struct lkl_st_sample {
    lkl_u64 t_ns, obj, rip;                      /* rip: the user instruction pointer of a thread that is running or queued in user mode, 0 = none */
    lkl_u32 tid, tgid;
    lkl_u8 state, cpu, cls, pad;
};
/* A user instruction pointer seen inside late frames: how often, and how often a sibling (same process) was waiting for a CPU at that moment (a spin on a lock whose holder cannot run). */
struct lkl_st_pc { lkl_u64 rip; lkl_u32 tid, n, sib_queued, queued; };
struct lkl_st_late_req { lkl_u64 seq, end_ns, len_ns; };
struct lkl_st_name { lkl_u32 tid; char comm[16]; };
struct lkl_st_edge { lkl_u64 obj, ns, max_ns, run_ns, run_max_ns; lkl_u32 tid, waker, cls, n; };
struct lkl_st_by { lkl_u64 obj, ns; lkl_u32 tid, waker, cls, frames; };
struct lkl_st_thread { lkl_u32 tid, user_sib_queued, samples[LKL_ST_STATES]; };
struct lkl_st_frame_thread { lkl_u32 tid, waker, cls, blk_cls, user_sib_queued, samples[LKL_ST_STATES]; lkl_u64 obj, blk_obj, ns; };

struct lkl_st {
    struct lkl_st_wait wait[LKL_ST_WAITS];
    struct lkl_st_sample sample[LKL_ST_SAMPLES];
    struct lkl_st_late_req late[LKL_ST_LATES];
    struct lkl_st_name name[LKL_ST_NAMES];
    struct lkl_st_edge edge[LKL_ST_EDGES];
    struct lkl_st_by by[LKL_ST_BY];
    struct lkl_st_thread th[LKL_ST_THREADS];
    struct lkl_st_frame_thread frame[LKL_ST_THREADS], worst[6];
    struct lkl_st_pc pc[LKL_ST_PCS];
    lkl_u64 whead, wtail, shead, lhead, ltail, win_ns, win_waits, win_lost, win_late_ns, worst_ns;
    lkl_u32 win_late, nworst;
};

void lkl_st_reset(struct lkl_st *s);
void lkl_st_note_wait(struct lkl_st *s, lkl_u64 now_ns, const struct lkl_stutter_note *n);
void lkl_st_note_name(struct lkl_st *s, lkl_u32 tid, const char *comm);
/* One thread's state at this tick (all samples of a tick carry the same t_ns). */
void lkl_st_note_sample(struct lkl_st *s, const struct lkl_st_sample *sample);
void lkl_st_note_late(struct lkl_st *s, lkl_u64 now_ns, lkl_u64 len_ns);
/* What a syscall (nr as the guest numbers it, ia32 = the i386 table) blocks on. */
unsigned lkl_st_class(unsigned nr, int ia32);
/* The object a call of class cls blocks on, from its first two arguments. */
lkl_u64 lkl_st_object(unsigned cls, lkl_u64 a0, lkl_u64 a1);
/* How the printer names a user instruction pointer: the mapping's path (name) and the offset in the file; 0, or nonzero when it cannot now. */
struct lkl_st_out {
    void (*line)(void *ctx, const char *text);       /* one NUL-terminated line under 199 characters */
    int (*module)(void *ctx, lkl_u32 tid, lkl_u64 rip, char *name, unsigned len, lkl_u64 *offset);
    void *ctx;
};
/* Take the new waits and late frames; print when the window is over. */
void lkl_st_tick(struct lkl_st *s, lkl_u64 now_ns, const struct lkl_st_out *out);

#endif
