/*
 * vec_trace.h - the syscall / process-lifecycle trace ring (BOOT flag LKL_BOOT_F_TRACE, default off).
 *
 * Producers: lkl_dispatch (one SYSCALL record per Linux syscall, slow or fast path, written when it returns to user mode) and core/proc
 * (FORK / EXEC / EXIT).  Consumer: LKL_SNAP_TRACE (`lklctl trace`) for the K7 syscall-correlation audit.  Bounded: a power-of-two
 * ring of 128-byte records that overwrites the oldest; nothing blocks, allocates or prints on the producer side.  Off = one relaxed
 * load of vec_trace_enabled per syscall.
 *
 * Protocol (lock-free, any number of producers, any number of readers): the slot's `seq` word is its lock.  A producer takes ticket
 * t = head + 1 by a CAS of the slot's seq from a published ticket (< LKL_TRACE_SEQ_BUSY) to BUSY|t, then advances head, writes the record
 * and publishes seq = t with a release store.  No two producers are ever in one slot; a producer that finds the slot still BUSY with a
 * ticket a lap behind (its owner was preempted) records nothing and counts a drop (no ticket consumed: seqs stay gapless).  A reader wants
 * seq s: it loads the slot's seq, copies, re-loads it; the copy is valid only if both loads equal s.  A slot holding a newer seq (or
 * BUSY with a newer ticket) means s was overwritten (lost); a smaller seq or BUSY|s means the producer has not finished (the read stops
 * there: not_ready).  Records dropped for a lapped slot are in hdr->dropped; written + dropped = events produced.
 */
#ifndef LKL_VEC_TRACE_H
#define LKL_VEC_TRACE_H

#include "lkl_vec.h"

#define LKL_TRACE_RING_EVENTS 8192u    /* 1 MiB of 128-byte records */
#define LKL_TRACE_SEQ_BUSY    (1ull << 63)   /* slot seq flag: a producer is filling the slot (low bits = its ticket) */

extern lkl_u32 vec_trace_enabled;      /* read relaxed by the dispatcher; set by lkl_vec_trace_start */

/* `buf` = nevents * sizeof(struct lkl_trace_event) bytes, zeroed by the caller; nevents a power of two >= 4.  The ring keeps `buf`
 * until lkl_vec_trace_stop() hands it back (NULL when it was not started).  Starting resets all counters. */
void  lkl_vec_trace_start(void *buf, lkl_u32 nevents);
void *lkl_vec_trace_stop(void);

static inline int vec_trace_on(void)
{
    return __atomic_load_n(&vec_trace_enabled, __ATOMIC_RELAXED) != 0;
}

lkl_u64 vec_trace_tsc(void);
/* Producers: all return at once when the ring is not running. */
void vec_trace_syscall(const struct lkl_ktask *kt, lkl_u32 nr, lkl_u64 ts_entry, lkl_s64 result, lkl_u32 flags);
void vec_trace_fork(const struct lkl_ktask *parent, lkl_s32 child_pid, lkl_s32 child_bsd_pid);
void vec_trace_exec(lkl_s32 pid, lkl_s32 tid, const char *path, lkl_u32 len);   /* path: as passed to execve / SPAWN (tail kept when long) */
void vec_trace_exit(const struct lkl_ktask *kt, lkl_s64 wait_status, lkl_u32 flags);
/* The task is about to report EXIT with a fault signal and kt holds the fault that preceded it: record it (then clears kt's fault). */
void vec_trace_fault(struct lkl_ktask *kt, lkl_s32 linux_signal);

/* Reader: fills up to `max` events with seq >= from (0 = oldest kept).  Returns the number copied; *next = the seq to ask for next,
 * *lost = events overwritten before `from` was read, hdr gets written/overwritten/first_seq/not_ready/ring_events/flags. */
lkl_u32 lkl_vec_trace_read(lkl_u64 from, struct lkl_trace_event *out, lkl_u32 max, lkl_u64 *next, lkl_u64 *lost, struct lkl_snap_trace *hdr);

#endif
