/*
 * wrec.h - the printer of the per-thread wait recorder (core/vec/vec_wrec.h), driven by the wake watchdog thread (entry/wakewd.c, 250 ms ticks).
 *
 * Lines (`ps5: wrec ...`, key=value, at most 199 characters, at most 16 of them per tick so the log ring is never flooded):
 *   every 15 s   win  seq ms live busy busy_ms top claims evict slow qdrop   the window: length, live records, threads with busy time, their busy ms, the top threads printed
 *                t    seq tid tgid comm busy_ms wait_ms usr_ms n max_ms cum flt other cur   one of the top WR_TOP threads by BUSY time in the window (time in entries into Linux that are not voluntary waits:
 *                                                                              futex / epoll / poll / select / sleep / accept / recv calls of ANY length are wait_ms), then the main thread (tid = tgid) of
 *                                                                              the process of each of them when it is not among them (WR_MAINS).  usr_ms = the window minus busy and wait = time outside any
 *                                                                              entry into Linux.  n, busy_ms, wait_ms, usr_ms, flt, other are this window's; cum=1: the first window the thread is listed, so its
 *                                                                              figures are since it started; flt = faults/ms/longest ms@address; cur = the entry it is in now (kind:number/age_ms/a0/a1) or `-`, last on the line
 *                s    seq tid nr n ms max_ms        its syscall rows (the three longest of the window); nr >= 1024: an i386 call (1024 + its number; a 32-bit game's futex is 1264)
 *                c    seq tid nr n us max_us        its three most frequent syscalls of the window, of ANY length: the calls too short for a row of `s` (space-saving, so n and us may exceed the truth by what the
 *                                                                              least of its 6 counters held)
 *                f    seq tid addr op n ms max_ms   its futex waits by address (the two longest); op 256 = futex_waitv
 *                i    seq tid fd req n ms max_ms    its ioctls by fd and request (the two longest)
 *                x    tid run_ms wk0 wk1 wt0 eag tmo werr rq oth   the host's side: run_ms = the time the native thread ran in user mode in the window (td_uticks, sampled at its entries; compare
 *                                                                              with usr_ms: the rest of usr_ms is time it was not running, descheduled by the host or interrupted), then its futex ENTRIES by
 *                                                                              outcome as n/us (wake that woke nobody / someone, wait that slept and was woken / found the word changed / timed out / failed,
 *                                                                              requeue and wake_op, anything else).  Only entries that went through Linux: the lease-free fast paths (wake with no waiter, wait
 *                                                                              that finds the word changed) answer before the record and are in `ps5: fastfx`
 *                m    tid mig vmig yld same ccx xccx   where it ran in the window.  A user interval is the time between two entries (lease-free fast-path calls, preemption and waits off CPU included);
 *                                                                              same / ccx / xccx = n/us of the intervals that ended on the same physical CPU as the one before them, on another CPU of
 *                                                                              that CCX, on the other CCX; mig = CPU changes/CCX changes (ccx+xccx / xccx); vmig = entries on another vCPU than the one
 *                                                                              before; yld = entries that returned to user mode with the host reschedule flag set (the kernel then puts the thread at
 *                                                                              the tail of its priority)
 *   within 250 ms  slow tid tgid comm k nr a0 a1 ms ago_ms   an entry of at least 168 ms that is not a voluntary wait (the stalls one by one); `slow lost=N` when the ring was overrun
 * An entry is noted when it ENDS, but the printer credits the window with the time of the entry the thread is in at the print (its part in the window: a thread blocked the whole window in one call
 * is all `busy_ms` or all `wait_ms`, not `usr_ms`) and takes that back when the entry ends; `cur` shows it.  The futex wait rows of a LISTED thread show who it waits for (the address is the
 * guest's mutex / condvar).
 */
#ifndef LKL_WREC_H
#define LKL_WREC_H

#include "lkl_core_abi.h"

/* BOOT (lkl_core_wake_watch_start): forget the previous boot's records and the printer's window state. */
void lkl_wrec_reset(void);
/* Every wakewd tick.  tsc = the TSC now, tsc_khz = TSC cycles per millisecond (0: not calibrated yet, nothing happens). */
void lkl_wrec_tick(lkl_u64 now_ns, lkl_u64 tsc, lkl_u64 tsc_khz);

#endif
