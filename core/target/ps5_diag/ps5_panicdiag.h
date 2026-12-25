/*
 * ps5_panicdiag.h - TEMPORARY diagnostic: keep a 10.60 console alive after a kernel panic or fatal trap, and report the panic through the core's log ring.
 *
 * Background and every address: ps5-panic-patch-review (local://panic-patch-review.md of the PanicPatchReview session, kernel_1060.bin raw offsets).  Stock 10.60 answers a panic
 * with: stop every other CPU (IPI 0xff), write the Sony system dump, send the ICC power-off about a second later.  Nothing can drain a log buffer in between, so our stream just stops.
 *
 * Patch sites (10.60 only), all verified against the stock bytes before anything is written and read back after:
 *   pad        0x24030..0x240df  the panic landing pad of ps5_panicdump (ps5_panicdump_pad.S) in the stripped 0xcc hole; the 8-byte pad slot after it is armed last / disarmed first
 *   P3  0x802be0   vpanic's dump routine jumps to the pad (the pad replays the stock prologue and rejoins at 0x802be6 when the core is gone)
 *   P4  0x42ce46   the double-fault handler's panic() call goes to the pad's #DF entry (stock: panic)
 *   P1  0x80333f   the tail of the trap-time dump routine (0x802f70) returns instead of calling systemdump: trap_fatal then prints its full register dump and reaches panic()
 *   N1-N3 0x802ffe, 0x8030c2, 0x8030cc  the three ICC calls of 0x802f70 (ICC "in crash" flag 0xa42a60, EMC crash-begin 0x2d8820 and 0x2d8790(5)) become 5-byte nops: they would hang every other
 *         ICC user (the NVMe/NVS shutdown of the graceful stage 2 among them) before the dump code decides anything
 *   P2  0xaff5e0   stop_cpus_hard returns 0 immediately (not in the table: ps5_panicdiag_set_stop_cpus, flipped by ps5_panicdump_set_mode: PARK and GRACEFUL keep the CPUs running)
 *
 * Installed from PREPARE after the CFI routes, removed (stock bytes verified) by FINI.  install arms ps5_panicdump (descriptor into the pad slot, rescue kthread) and remove disarms it first.
 * No patch points into the heap except through the pad slot, whose target the pad validates against a magic before using it (killed loader: stock behaviour).
 * Every site is verified against the stock bytes BEFORE anything is written (any mismatch: nothing is written), and read back AFTER.
 *
 * The reader (ps5_panicdiag_poll, called from the guest's timer programming, host_timer.c) watches panicstr; once it is set it puts the panic site, the panic text and Sony's crash record into the
 * core log ring at once and again every 80 ms, and sets msgbuftrigger.  Surviving the panic is NOT a goal (user, 2026-12-13): the console is expected to die shortly after; the patches only buy the
 * time for the text to get out.
 *
 * NOT for release builds.  The constants live here (outside core/target/ps5 and its firmware-literal lint) on purpose: they are 10.60 raw offsets, gated on firmware 0x10600006.
 */
#ifndef PS5_PANICDIAG_H
#define PS5_PANICDIAG_H

#include "../ps5/ps5_abi.h"

/* 0 = installed (or already installed by this code), 1 = not firmware 10.60 (skipped), 2 = stock bytes mismatch (nothing written), 5 = read-back mismatch (stock restored).
 * Kernel text is written directly (user ruling: it is writable), followed by a pmap_invalidate_all(kernel_pmap) and the all-core instruction sync.  A non-zero result leaves the kernel as it was. */
int ps5_panicdiag_install(const struct ps5_bases *b);
/* Put the stock bytes back and verify.  0 = stock (or never installed), else the install-style code; a failure leaves the (heap-free) patch in place. */
int ps5_panicdiag_remove(const struct ps5_bases *b);
/* A core that is not the newest stops reading and gives the pad up if the pad still leads to it; the patches belong to the newer core. */
void ps5_panicdiag_leave(const struct ps5_bases *b);
/* Report a panic once panicstr is set (cheap when it is not).  Called from the guest's timer programming (host_timer.c); does nothing unless install succeeded. */
void ps5_panicdiag_poll(void);
/* Crash report for the pf heartbeat thread, independent of the guest (no timer hook, no lease, no lkl_printf): reads panicstr, the dump-owner word and a hash of Sony's crash
 * record and, while any shows a crash, hands `pf core crash ...` lines (one per call of `sink`, each with its leading text and a trailing LF) to the sink at most every 20 ms.
 * Returns 0 when nothing happened (or the patch is not installed), else the state bits: 1 panicstr set, 2 Sony's record changed since install, 4 dump-owner word set.  A double
 * fault never sets panicstr (P4 bypasses panic()) but does write the record, so it shows as state 2. */
unsigned ps5_panicdiag_crash_report(void (*sink)(const char *s, int n));
/* P2 (stop_cpus_hard): stock = 1 restores Sony's function, 0 patches it to return at once.  0 on success (also when already so), 2 = neither stock nor patched (nothing written), 5 = read-back mismatch. */
int ps5_panicdiag_set_stop_cpus(const struct ps5_bases *b, int stock);
/* Host tests replace the TLB/instruction sync (the default calls the kernel functions at text + firmware offset). */
void ps5_panicdiag_set_sync(void (*sync)(ps5_u64 text));
/* Host tests replace the emission clock (default: rdtsc). */
void ps5_panicdiag_set_clock(ps5_u64 (*clock)(void));

#endif
