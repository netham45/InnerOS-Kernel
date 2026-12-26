/*
 * ps5_panicdump.h - panic -> FCRAM crash dump -> in-kernel soft reset for the 10.60 console (design: local://panic-dump-reset.md).
 *
 * Wire format: ps5_panicdump_fmt.h (self-contained).  This file is the core-side API.  Position independent, no libc, 10.60 only (every Sony address is a raw kernel image offset
 * with its verification recorded in ps5_panicdump.c, outside the firmware-literal lint of core/target/ps5, like ps5_panicdiag).
 *
 * Moving parts
 *   hook      P3 (0x802be0, vpanic's dump routine) and P4 (0x42ce46, the #DF handler's panic call) jump to a landing pad in the stripped hole 0x24030.. (ps5_panicdump_pad.S).  The pad
 *             validates a descriptor in the core image (magic), claims the panic (one CPU), switches to a static panic stack in the core image and calls ps5_panicdump_entry.  When the core
 *             is gone (slot zero or magic mismatch) the pad replays the stock behaviour.  The patches themselves are installed by ps5_panicdiag.c (same verify-then-write machinery);
 *             ps5_panicdiag_install calls ps5_panicdump_arm, ps5_panicdiag_remove calls ps5_panicdump_disarm first.
 *   stage 1   registers, panic text, Sony's records, curthread, backtraces, stack, core header, vitals, log ring, newest pf bank -> FCRAM [0x1fa00000, 0x1fe00000), committed after the
 *             backtraces, after the stack and at the end with
 *             sections, sfence, header, read-back, state=COMPLETE.
 *   modes     PARK       stage 1, then park (interrupts on).  Other CPUs keep running (stop_cpus_hard is patched out).
 *             IMMEDIATE  stage 1, then the ICC Reboot from the panicking CPU.  Other CPUs are stopped by Sony's own stop_cpus_hard (patch removed).  The next boot runs fsck (BFS is dirty).
 *             GRACEFUL   (default) stage 1, then a core rescue kthread (created at arm time, sleeping) stops the guest and our host I/O, runs bufshutdown, force-unmounts nullfs and BFS in
 *                        reverse mount order, notifies the NVMe controller and sends the ICC Reboot.  The panicking CPU spins on a TSC deadline and falls back to IMMEDIATE's reset.
 *             A #DF always takes the IMMEDIATE path (a double-faulted CPU has no usable stack; GRACEFUL needs a healthy kernel thread).
 *
 * The default mode is the build-time -DPS5_PANICDUMP_DEFAULT_MODE=<0|1|2> (PARK unless set); nothing selects it at run time.
 */
#ifndef PS5_PANICDUMP_H
#define PS5_PANICDUMP_H

#include "../ps5/ps5_abi.h"
#include "ps5_panicdump_fmt.h"

/* Reset behaviour flags (struct pd_desc.reset_flags, also written into the notes section). */
#define PD_RF_SONY_PREFIX         0x1u   /* replay Sony's panic-tail prefix (0x507a60, 0x508bc0) before the ICC message (off by default: the stock Reboot path does not run them) */
#define PD_RF_PANIC_TAIL_BYTES    0x2u   /* use the bytes of Sony's panic tail (0x826b60: depth 1, reason 0x10) instead of the "ICC: Reboot" bytes (0x826240) */
#define PD_RF_WIDE_COPY           0x4u   /* FCRAM copy with rep movsq instead of rep movsb (only after the phase-1 console test accepted it) */

/* Newest pf bank, for the dump (core/target/ps5/ps5_pf.c fills it; weak symbol lkl_pf_panic_view). */
struct ps5_pd_pfview {
    ps5_u64 w;
    const void *rows;               /* lkl_pf_record array */
    ps5_u32 nrows, row_size;
    const void *paths;              /* pf_path array */
    ps5_u32 npaths, path_size;
    ps5_u32 total_rows, rsvd;
};

/* 0 = armed (descriptor installed in the pad slot, rescue thread running), 1 = not firmware 10.60 (skipped), else a failure code; the kernel is left as ps5_panicdiag_install wrote it. */
int ps5_panicdump_arm(const struct ps5_bases *b);
/* Called by the core's teardown before it waits for the host kthreads: stops the rescue thread unless it is the caller or a panic is in progress (ps5_panicdump_arm brings it back). */
void ps5_panicdump_quiesce(void);
/* Zero the pad slot first, then stop and join the rescue thread.  Always succeeds. */
void ps5_panicdump_disarm(const struct ps5_bases *b);
/* The same for a core that is not the newest: the pad slot is only zeroed when it still leads to this core. */
void ps5_panicdump_leave(void);
/* Runtime mode switch (PDF_MODE_*).  Also installs/removes the stop_cpus_hard patch (PARK and GRACEFUL keep the other CPUs running, IMMEDIATE needs Sony's stop).  Returns 0 or -1. */
int ps5_panicdump_set_mode(unsigned mode);
unsigned ps5_panicdump_mode(void);
/* GRACEFUL deadline of the panicking CPU in milliseconds (clamped to 3000..5000), default 4000. */
void ps5_panicdump_set_deadline_ms(unsigned ms);

#endif
