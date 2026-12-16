/*
 * host_log.h - K2: cumulative production and loss counters of the core text ring (host_log.c), read by the core trail (core/entry/trail.c).
 *
 * The ring has LKL_LOG_ENTRIES entries of LKL_LOG_PAYLOAD bytes and overwrites.  `entries` (the ring head) is what was produced; it exceeds the capacity by the number of lines
 * that were overwritten whether or not a reader had taken them, so it is production, not loss.  Loss is `lost_bytes`: what the reader (LOG_READ) found lapped.
 *   writes      lkl_host_log_write calls (lkl_printf, guest printk through host_op_print, raw writers)
 *   printfs     lkl_printf / host_log_printf calls; trunc = the ones whose line was 200+ characters and lost its tail
 *   bytes       bytes handed to the ring; read_bytes = bytes the reader drained
 */
#ifndef LKL_HOST_LOG_H
#define LKL_HOST_LOG_H

#include "lkl_host.h"

struct lkl_host_log_counts {
    lkl_u64 entries, writes, bytes, printfs, trunc, read_bytes, lost_bytes;
};

void lkl_host_log_counts(struct lkl_host_log_counts *out);

#endif
