/*
 * ps5_gpuhang.h - GPU hang capture and soft recovery for the PS5 (firmware 10.60 only).
 *
 * The poller (ps5_gpuhang_poll, called from the guest's timer programming next to ps5_panicdiag_poll in host_timer.c and from ps5_gpuhang_report) samples the command processor every 250 ms through the GPU's MMIO
 * window (the qword at kernel image offset 0x3a12538 holds its kernel VA).  When GRBM_STATUS.GUI_ACTIVE is set and CP_IB1_BASE/BUFSZ/OFFSET plus CP_RB0_RPTR have not moved for 1.5 s
 * it logs once: the CP/GRBM/SPI/GCVM-fault registers (`ps5: gpuhang regs ...`), every live shader wave (`ps5: gpuhang wave ...`, at most 48) and `ps5: gpuhang done n=...`.  It re-arms only
 * after the sampled values change.  Writes while the waves are read: GRBM_GFX_INDEX/SQ_IND_INDEX, one wave slot at a time under the spin mutex (text+0x3a124a0) that every Sony GC register accessor takes, with
 * GRBM_GFX_INDEX put back to broadcast (0xE0000000) before it is released, as Sony's own dbggc_wfdebug_read_sq_indirect_register does.  SQ_CMD and the DB_DEBUG read-modify-write take the same mutex.
 * The sampler's own register reads (the CP/GRBM sample every 250 ms from the guest timer and from the pf_gc thread) are made under the same mutex, and none is made while Sony's "GPU reset sequence"
 * flag (text+0x38058a4) is set (amdgpu's amdgpu_device_skip_hw_access during a reset).
 *
 * Soft recovery (amdgpu's gfx_v10_0_ring_soft_recovery driven by amdgpu_ring_soft_recovery, the first thing amdgpu_job_timedout tries): when the CP has not moved for 2 s the job on the graphics
 * ring -- the VMID of the context the ring is granted to, which must have a live wave in the dump -- gets SQ_CMD (kill, broadcast, CHECK_VMID) written repeatedly for at most 10 ms, ended by
 * progress.  The waves of every other VMID are untouched.  A burst that does not end the hang is repeated at the next sample.  Logged as `ps5: gpuhang recover ...` and
 * `ps5: gpuhang soft recovered ...`.  Without it a job whose shader never ends keeps the shared graphics pipeline from Sony's compositor and the system restarts its UI.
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

/* Host tests: replace the sampling clock (default rdtsc), the MMIO accessors (default volatile loads/stores), the lowest accepted kernel VA (default 0xffff800000000000) and the reader of a gc
 * context's VMID (default: a volatile load of the context's first qword). */
void ps5_gpuhang_set_clock(ps5_u64 (*clock)(void));
void ps5_gpuhang_set_mmio(ps5_u32 (*rd)(ps5_u64 va), void (*wr)(ps5_u64 va, ps5_u32 v));
void ps5_gpuhang_set_va_min(ps5_u64 va_min);
void ps5_gpuhang_set_ctx_reader(ps5_u64 (*rd)(ps5_u64 ctx));
/* Host tests: replace the Sony spin mutex functions (default: __mtx_lock_spin_flags / __mtx_unlock_spin_flags of the 10.60 image on the GC register mutex; install checks their prologues). */
void ps5_gpuhang_set_lock(void (*lock)(void), void (*unlock)(void));

/* The golden check (DB_DEBUG.FORCE_MISS_IF_NOT_INFLIGHT, amdgpu's golden_settings_gc_10_1 and cyan_skillfish; Sony's table leaves it out): once, at the first poll sample with the GUI idle and
 * GRBM_GFX_INDEX in broadcast, ps5_gpuhang_poll logs the golden registers (`ps5: gpuhang golden ...`) and sets the bit by a read-modify-write of DB_DEBUG (abs. dword 0x260c) unless Sony's init already
 * did; ps5_gpuhang_remove puts the register back when it is still ours.  Default on; host tests turn it off to count register accesses. */
void ps5_gpuhang_set_golden(int on);

#endif
