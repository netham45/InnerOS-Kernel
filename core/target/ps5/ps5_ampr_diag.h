#ifndef PS5_AMPR_DIAG_H
#define PS5_AMPR_DIAG_H

#include "ps5_abi.h"

struct ps5_bases;

/* Bind once after the firmware table; only a successful user BOOT and
 * throttled later user control calls sample the calling BigApp process. */
void ps5_ampr_diag_bind(const struct ps5_bases *bases);
void ps5_ampr_diag_tick(void *td, int boot);

/* Window-boundary heartbeat (pf diagnostic).  Formats a lock-free, read-only snapshot of the kernel locks the pf sampler's tdfind can queue on
 * (the sampled thread's proc mutex, the BigApp proc mutex, tidhash_lock, the A53MM mutex and its owner pid, the gbase VM lock) into buf, each as
 * `name=<lock word>><owner tid.td_state.oncpu>`.  sampler_td is the native thread the sampler is looking up (0: none).  Returns the length, 0 when the
 * 10.60 offsets are not bound.  Never takes a lock, never sleeps; safe from any core kthread. */
int ps5_ampr_diag_hb(char *buf, unsigned long len, ps5_u64 sampler_td);

#endif
