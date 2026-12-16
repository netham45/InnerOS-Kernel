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
 *   stage 1   registers, panic text, Sony's records, curthread, backtraces, stack, core header, vitals, log ring, newest pf bank -> FCRAM [0x1fa00000, 0x1fe00000), committed with
 *             sections, sfence, header, read-back, state=COMPLETE.
 *   modes     PARK       stage 1, then park (interrupts on).  Other CPUs keep running (stop_cpus_hard is patched out).
 *             IMMEDIATE  stage 1, then the ICC Reboot from the panicking CPU.  Other CPUs are stopped by Sony's own stop_cpus_hard (patch removed).  The next boot runs fsck (BFS is dirty).
 *             GRACEFUL   (default) stage 1, then a core rescue kthread (created at arm time, sleeping) stops the guest and our host I/O, runs bufshutdown, force-unmounts nullfs and BFS in
 *                        reverse mount order, notifies the NVMe controller and sends the ICC Reboot.  The panicking CPU spins on a TSC deadline and falls back to IMMEDIATE's reset.
 *             A #DF always takes the IMMEDIATE path (a double-faulted CPU has no usable stack; GRACEFUL needs a healthy kernel thread).
 *
 * Control byte (PS5_PD_CTL_*): bits 48..55 of the loader's stage word uap[PS5_UAP_STAGE] (ps5_stage.c hands them to ps5_panicdump_stage_ctl; the loader's session grammar has to learn a
 * key that sets them), or the build-time default -DPS5_PANICDUMP_BOOT_CTL=<byte> (used when the stage word carries none); -DPS5_PANICDUMP_DEFAULT_MODE=<0|1|2> changes the default mode.
 *   bits 0-1  mode + 1  (0 = keep the default, 1 PARK, 2 IMMEDIATE, 3 GRACEFUL)
 *   bit 2     SYNTH: after arming, run stage 1 once from the rescue kthread with a synthetic frame (no reset, no park): phase 2 of the console test plan
 *   bit 3     PANIC: after arming, the rescue kthread executes `ud2` (a real kernel trap -> the whole chain): phase 3-5
 *   bit 4     RESETNOW: the rescue kthread calls the reset primitive directly (ICC Reboot without a panic) - never used outside the console plan
 */
#ifndef PS5_PANICDUMP_H
#define PS5_PANICDUMP_H

#include "../ps5/ps5_abi.h"
#include "ps5_panicdump_fmt.h"

#define PS5_PANICDUMP_STAGE_SHIFT 48
#define PS5_PANICDUMP_STAGE_MASK  (0xffull << PS5_PANICDUMP_STAGE_SHIFT)
#define PS5_PD_CTL_MODE_MASK      0x03u
#define PS5_PD_CTL_SYNTH          0x04u
#define PS5_PD_CTL_PANIC          0x08u
#define PS5_PD_CTL_RESETNOW       0x10u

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
/* Loader stage control byte (bits 0..7 above; the caller already shifted and masked).  Takes effect at arm time (mode) or on the rescue thread (actions). */
void ps5_panicdump_stage_ctl(unsigned ctl);
/* Runtime mode switch (PDF_MODE_*).  Also installs/removes the stop_cpus_hard patch (PARK and GRACEFUL keep the other CPUs running, IMMEDIATE needs Sony's stop).  Returns 0 or -1. */
int ps5_panicdump_set_mode(unsigned mode);
unsigned ps5_panicdump_mode(void);
/* GRACEFUL deadline of the panicking CPU in milliseconds (clamped to 3000..5000), default 4000. */
void ps5_panicdump_set_deadline_ms(unsigned ms);
/* Stage 1 from ordinary kernel-thread context with a synthetic frame (entry kind SYNTH), no park, no reset.  Returns the PDF_CHECK_* of the committed dump read back (0 = OK), or -1 when
 * FCRAM could not be located. */
int ps5_panicdump_synth(void);

#endif
