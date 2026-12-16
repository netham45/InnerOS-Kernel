/*
 * trail.h - the core trail (core/entry/trail.c): the one-second diagnostic carrier that does not depend on the guest.
 *
 * Driven by the wake watchdog thread (entry/wakewd.c, 250 ms ticks): independent of the guest's tick, of the CPU lease and of every Linux call, so it keeps printing
 * in a freeze, a tickless idle and a DEAD core.  Every line is `ps5: trail ...`, key=value, cumulative counters, at most 199 characters including the newline (lkl_printf's
 * buffer is 200 bytes and loses the tail of a longer line).  Every line is self-contained, so a lost one does not break a series.
 *
 * Once a second (`seq` counts them):
 *   ps5: trail a: seq up_ms dt_ms ovd_ms deep lg lost trunc wd slp     carrier: time, the 15 s stats line's overdue time, text-ring production and loss, watchdog findings
 *   ps5: trail b: kth co park wt obj stk wired_mb tm irqp               host layer gauges and the clockevent counters
 *   ps5: trail c: lease n=<cpus> <cpu>=held_ms/sleepers/irq_pend_ms/pid ...     only while the guest is RUNNING
 *   ps5: trail t: <target gauges>                                       lkl_target_trail_line (core/target/ps5/ps5_trail.c)
 * One producer line every second out of every 15 (in this order, one per second): host, proc, net, bridge, win, kq, kfds, gpu.
 *
 * Alarms (the T3 conditions that can be read without a lock): ovd_ms >= 30 s, a watchdog loss finding (word / timer / mutex / sem), a lease held >= 30 s, an armed sleep >= 30 s,
 * or lkl_trail_deep_request().  An alarm starts the H0 self-dump: the last 60 s of samples (every 4th, 15 samples, a and b), the watchdog inventory, the virtqueue scan, the lease of
 * every cpu, and the host / proc / win / kfds / gpu / bridge / kq lines, each tagged `deep=<id>`, at most 120 lines, 25 a tick (about 10 ms apart).  Once per 60 s, three per class
 * per boot, one at a time.  `lkl_trail_deep_req` (id << 32 | reason mask) is the request word of the last dump; it is also printed in line a as deep=<id>/<mask hex>.
 */
#ifndef LKL_TRAIL_H
#define LKL_TRAIL_H

#include "lkl_core_abi.h"
#include "lkl_host.h"

#define LKL_TRAIL_RING        64u           /* samples kept for the dump */
#define LKL_TRAIL_LINE        199u          /* characters of one printed line, the newline included */
#define LKL_TRAIL_DEEP_LINES  120u          /* lines of one dump, begin and end included */

#define LKL_TRAIL_R_OVD       0x01u         /* stats_overdue_ms >= 30 s */
#define LKL_TRAIL_R_WD        0x02u         /* a word / timer / mutex / sem finding of the wake watchdog since the previous sample */
#define LKL_TRAIL_R_LEASE     0x04u         /* a CPU lease held >= 30 s */
#define LKL_TRAIL_R_SLEEP     0x08u         /* an armed sleep >= 30 s (the watchdog's third ladder step) */
#define LKL_TRAIL_R_EXT       0x10u         /* lkl_trail_deep_request() */

extern volatile lkl_u64 lkl_trail_deep_req;

/* BOOT (lkl_core_wake_watch_start): forget the previous boot's samples, rate limits and dump state. */
void lkl_trail_reset(void);
/* Every wakewd tick; `wd` is the watchdog's statistics (read-only).  Prints when a second has passed since the previous sample. */
void lkl_trail_tick(lkl_u64 now_ns, const struct lkl_host_wd_stats *wd);
/* Any thread: ask for a dump at the next sample (the compositor's request through a ctl word, a future caller).  Subject to the same rate limits. */
void lkl_trail_deep_request(void);

/* Target hook (core/target/ps5/ps5_trail.c): the body of `ps5: trail t:` into buf (size n, body only); returns its length, 0 = nothing to print.  Weak: absent on other targets. */
int lkl_target_trail_line(char *buf, unsigned long n);

#endif
