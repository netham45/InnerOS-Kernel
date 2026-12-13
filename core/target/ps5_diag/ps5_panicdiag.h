/*
 * ps5_panicdiag.h - TEMPORARY diagnostic: keep a 10.60 console alive after a kernel panic or fatal trap, and report the panic through the core's log ring.
 *
 * Background and every address: ps5-panic-patch-review (local://panic-patch-review.md of the PanicPatchReview session, kernel_1060.bin raw offsets).  Stock 10.60 answers a panic
 * with: stop every other CPU (IPI 0xff), write the Sony system dump, send the ICC power-off about a second later.  Nothing can drain a log buffer in between, so our stream just stops.
 *
 * Four 10.60-only text patches plus two stubs placed in a stripped-function hole:
 *   P1  0x80333f   the tail of the trap-time dump routine (0x802f70) returns instead of calling systemdump: trap_fatal then prints its full register dump and reaches panic().
 *   P2  0xaff5e0   stop_cpus_hard returns 0 immediately: no CPU is ever frozen.
 *   P3  0x802be0   vpanic's dump routine jumps to PARK (0x24230): the panicking CPU idles with interrupts ON (it still acknowledges TLB-shootdown and rendezvous IPIs).
 *   P4  0x42ce46   the double-fault handler's panic() call goes to DFPARK (0x24260): `cli; hlt` (a CPU that has just double-faulted has no trustworthy kernel stack to take interrupts on).
 *
 * Neither stub points into the heap, so a patch left behind by a killed loader is harmless.  Installed from PREPARE after the CFI routes, removed (stock bytes verified) by FINI.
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
/* Report a panic once panicstr is set (cheap when it is not).  Called from the guest's timer programming (host_timer.c); does nothing unless install succeeded. */
void ps5_panicdiag_poll(void);
/* Host tests replace the TLB/instruction sync (the default calls the kernel functions at text + firmware offset). */
void ps5_panicdiag_set_sync(void (*sync)(ps5_u64 text));
/* Host tests replace the emission clock (default: rdtsc). */
void ps5_panicdiag_set_clock(ps5_u64 (*clock)(void));

#endif
