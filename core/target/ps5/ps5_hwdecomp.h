/*
 * ps5_hwdecomp.h - OPT-IN console experiment: can the PS5's hardware decompression engine decode Oodle Kraken blocks of a PC game, and how fast (docs/PS5_HWDECOMP.md).
 *
 * Off unless the guest command line (recipe key cmdline.extra) carries `ps5_hwdecomp=1`.  When it does, the first successful BOOT starts one core thread that waits HWDECOMP_DELAY_MS (the boot is
 * never held up), then calls the kernel's a53io_decompress_kblocks / a53io_decompress_block on four embedded real Borderlands 4 blocks, compares every output with the SHA-256 of a software
 * decode, runs 1000 timed decodes (serial, then 4 deep) and prints ONE result line:
 *
 *   ps5: hwdecomp result=<ok|no-framing|timeout|no-memory|bad-sample|budget|loop-fail|skipped:why> att=<K|B><b|c|f><var><+|d|s|w|x|t|g>... win=<K|B><b|c|f> var1=<n|-> match=<m>/<n> iters=<i> lat_us=<min>/<p50>/<p99>/<max> mibps=<serial> q4_mibps=<4 deep> leaked=<0|1>
 *
 * (att: api K = a53io_decompress_kblocks with a size table, B = a53io_decompress_block; src b = chunk body, c = chunk with its header, f = the whole PC block; var = the extra-bits encoding 0-4; result + =
 * output equals the software decode, d = decoded but different, s = submit refused, w = wait error, x = nonzero status, t = timeout, g = wrote past its buffer.)  A "ps5: hwdecomp start" line precedes it, so a
 * console hang inside the kernel call still leaves a trace.
 *
 * 10.60 ONLY: the three kernel functions are called at raw offsets of kernel_1060.bin after the firmware table identity and the first bytes of each function match; any other kernel skips (result=skipped).
 * RISK: the request goes through the A53 ring that also serves the SSD, and ps5_ampr_diag.c documents that the A53MM mutex is held over an unbounded sleep by the AMPR wait.  Every wait of this experiment
 * is bounded (2 s) and it stops for good at the first timeout, but a decode the engine never completes can stall SSD I/O console wide.  Never enabled by a recipe default.
 */
#ifndef PS5_HWDECOMP_H
#define PS5_HWDECOMP_H

#include "ps5_abi.h"

#define HWDECOMP_DELAY_MS 20000u

/* Stage BIND: remember the kernel text base when this is the one kernel the offsets belong to (10.60). */
void ps5_hwdecomp_bind(const struct ps5_bases *bases);
/* After a successful user BOOT: start the experiment thread when `ps5_hwdecomp=1`.  Returns at once. */
void ps5_hwdecomp_boot(void);

#endif
