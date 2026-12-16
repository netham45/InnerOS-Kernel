/*
 * ps5_gpuhang.h - one-shot GPU hang capture for the PS5 (firmware 10.60 only).
 *
 * The poller (ps5_gpuhang_poll, called from the guest's timer programming next to ps5_panicdiag_poll in host_timer.c) samples the command processor every 250 ms through the GPU's MMIO
 * window (the qword at kernel image offset 0x3a12538 holds its kernel VA).  When GRBM_STATUS.GUI_ACTIVE is set and CP_IB1_BASE/BUFSZ/OFFSET plus CP_ME_HEADER_DUMP have not moved for 1.5 s
 * it logs once: the CP/GRBM/SPI/GCVM-fault registers (`ps5: gpuhang regs ...`), every live shader wave (`ps5: gpuhang wave ...`, at most 48) and `ps5: gpuhang done n=...`.  It re-arms only
 * after the sampled values change.  Nothing is written to the GPU except GRBM_GFX_INDEX/SQ_IND_INDEX while the waves are read (GRBM_GFX_INDEX is restored to broadcast, 0xE0000000).
 *
 * Register offsets are absolute dword offsets (gfx10.1 headers + segment bases 0x1260/0xA000, cross-checked against Sony's own register-name table); constants live in the .c on purpose, like
 * ps5_panicdiag (outside core/target/ps5 and its firmware-literal lint), gated on firmware 0x10600006.
 */
#ifndef PS5_GPUHANG_H
#define PS5_GPUHANG_H

#include "../ps5/ps5_abi.h"

/* 0 = installed, 1 = not firmware 10.60 (skipped). */
int ps5_gpuhang_install(const struct ps5_bases *b);
/* The poller stops; always succeeds. */
void ps5_gpuhang_remove(void);
/* Cheap until 250 ms have passed since the last sample; does nothing unless install succeeded. */
void ps5_gpuhang_poll(void);

/* The pf heartbeat thread's GPU line (`pf core gc ...`, see ps5_gpuhang.c): CP/GRBM/GCVM registers plus the gc driver's bookkeeping read from kernel memory (GPU resets since boot, page-fault and
 * completion counters, the ring owner and the context the gfx ring is granted to, Sony's last formatted GPU protection fault text).  Rate limited to one sample per 250 ms, written through
 * @sink only when something changed or at 1 s (GPU busy) / 5 s (idle); runs ps5_gpuhang_poll afterwards so the hang capture needs no guest tick.  Returns 1 when it sampled, 0 when it did not
 * (not installed, not due, another sampler running, @sink NULL).  Called from the heartbeat thread only. */
unsigned ps5_gpuhang_report(void (*sink)(const char *s, int n));

/* Host tests: replace the sampling clock (default rdtsc), the MMIO accessors (default volatile loads/stores) and the lowest accepted kernel VA (default 0xffff800000000000). */
void ps5_gpuhang_set_clock(ps5_u64 (*clock)(void));
void ps5_gpuhang_set_mmio(ps5_u32 (*rd)(ps5_u64 va), void (*wr)(ps5_u64 va, ps5_u32 v));
void ps5_gpuhang_set_va_min(ps5_u64 va_min);

#endif
