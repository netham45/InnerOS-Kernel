/*
 * wrec.h - the printer of the per-thread wait recorder (core/vec/vec_wrec.h), driven by the wake watchdog thread (entry/wakewd.c, 250 ms ticks).
 *
 * Lines (`ps5: wrec ...`, key=value, at most 199 characters, at most 16 of them per tick so the log ring is never flooded):
 *   every 15 s   win  seq ms live busy in_ms top claims evict slow qdrop     the window: length, live records, threads that spent time in entries, their total, the top threads printed
 *                t    seq tid tgid comm in_ms n max_ms flt= cur= other= cum   one of the top WR_TOP threads by time in entries in the window (n, in_ms, flt, other: this window; cum=1: the
 *                                                                              first window the thread is listed, so its figures are since it started); flt = faults/ms/longest ms@address;
 *                                                                              cur = the entry it is in now (kind:number age_ms a0 a1) or `-`
 *                s    seq tid nr n ms max_ms        its syscall rows (the three longest of the window)
 *                f    seq tid addr op n ms max_ms   its futex waits by address (the two longest); op 256 = futex_waitv
 *                i    seq tid fd req n ms max_ms    its ioctls by fd and request (the two longest)
 *   within 250 ms  slow tid tgid comm k nr a0 a1 ms ago_ms   an entry of at least 168 ms (the stalls one by one); `slow lost=N` when the ring was overrun
 * A thread that was blocked the whole window in one call (an idle worker) produces no row: an entry is noted when it ends.  Its `cur` shows it when it is listed for other reasons.
 */
#ifndef LKL_WREC_H
#define LKL_WREC_H

#include "lkl_core_abi.h"

/* BOOT (lkl_core_wake_watch_start): forget the previous boot's records and the printer's window state. */
void lkl_wrec_reset(void);
/* Every wakewd tick.  tsc = the TSC now, tsc_khz = TSC cycles per millisecond (0: not calibrated yet, nothing happens). */
void lkl_wrec_tick(lkl_u64 now_ns, lkl_u64 tsc, lkl_u64 tsc_khz);

#endif
