/*
 * ps5_epladder.h - stage 6 (PS5_STAGE_LADDER): the console ladder rungs 1-7 (and 41) of docs/ps5_p3/endpoint_readiness.md section 7, one rung per boot, BEFORE any Linux guest or user mapping runs.
 *
 * Every rung mimics core/proc/proc_start.c's lkl_endpoint_start on a native endpoint process, without a Linux task: on a core thread of the kproc "lkl" (host thread_create) fork1(RFPROC|RFCFDG|RFSTOPPED)
 * makes a stopped child, the child's start function (cpu_fork_kthread_handler) runs the rung's steps and ends in exit1, the parent reaps it with kern_wait6(P_PID, WEXITED|WNOHANG) in a bounded poll.
 * Each rung includes everything the lower ones do (the rung number is the cumulative level except 7, which does not include 6; 41 is a variant of 4):
 *   1   read-only probes of the STOPPED child before it runs (and once more after it became a zombie); the child only exits
 *   2   + in the child: vmspace_exec(proc, minuser, maxuser), clear TDP_EXECVMSPC, vmspace_free(old vmspace)
 *   3   + vm_map_lock_ / vm_map_insert(placeholder [PMAP_GRANULE, TASK_SIZE rounded] clamped to maxuser) / vm_map_unlock_
 *   4   + vmspace_acquire_ref, ONE page_block_alloc'd 16 KiB group mapped with ps5_mm_enter (R) then ps5_pte_set RW, RX, hole, ps5_mm_remove(0, 2^47), page_block_free, vmspace_free(ref): all BEFORE exit1
 *   41  rung 4 with the release (ps5_mm_remove(0, 2^47), page_block_free, vmspace_free(ref)) done by the PARENT after the child became a zombie and was reaped (the order Linux's mm_release has after exit1)
 *   5   + 124 x kern_sigaction (catch_all_signals) on the exec'd vmspace through the installed adapter, read back through oact and the sigacts caught bits
 *   6   first user entry WITHOUT Linux: rungs 2-3 and 5 (the sigaction scratch needs the exec'd vmspace), ONE 16 KiB group holding `mov eax, nr; syscall; jmp -9` mapped RX at PS5_EPLADDER_UVA, p_sysent = the
 *       core's Linux vector (its CFI routes must be installed: the stage PREPAREs WITH routes for this rung), the first trapframe built with lkl_vec_regs_to_tf exactly as proc_frame_init does, and the child's start
 *       function RETURNS into user mode (no exit1).  The program traps into lkl_dispatch, which has no ktask for the thread and answers -ENOSYS with PCB_FULL_IRET; it loops.  The parent counts the dispatcher
 *       entries for ~200 ms, kills the child with tdsignal(SIGKILL) under the proc lock, reaps it (the status must say killed by SIGKILL) and releases the group after the reap (as rung 41).  A child that is not a
 *       zombie 3 s after the kill ends the rung with PS5_EPLADDER_CHILD step 4 and NOTHING is released.  The stage must not run after a BOOT (the dispatcher counter must see only this child).
 *   7   + xstate round trip: fpusetregs/fpugetregs with a default Linux image, an MXCSR with reserved bits and a zero xsave header
 * Needs a PREPARED core (host layer up, kproc created): the stage calls PREPARE first.  Nothing here touches a Linux task; the core is left prepared (the payload's normal FINI stops it).
 * Position independent, no libc.
 */
#ifndef PS5_EPLADDER_H
#define PS5_EPLADDER_H

#include "ps5_abi.h"

/* Result word: low byte PS5_EPLADDER_*, bits 8..15 = step, bits 16.. = detail.  0 = every step passed. */
#define PS5_EPLADDER_OK          0
#define PS5_EPLADDER_NOHOST      1   /* no prepared core / no kproc / the caller is not what the ladder needs */
#define PS5_EPLADDER_THREAD      2   /* the core thread could not be created (step 1) or did not finish in time (step 2) */
#define PS5_EPLADDER_FORK        3   /* fork1 / endpoint_cred_set failed (step 1 = fork_req, 2 = fork1, 3 = endpoint_cred_set); detail = errno */
#define PS5_EPLADDER_CHILD       4   /* the child never ran (step 1), never finished its rung (step 2), never became a zombie (step 3) or was still no zombie 3 s after SIGKILL (step 4, rung 6) */
#define PS5_EPLADDER_REAP        5   /* kern_wait6 failed; detail = errno */
#define PS5_EPLADDER_RUNG        6   /* a step of the rung itself failed (child side, or the parent's release of rung 41): step = PS5_ELS_*, detail = errno / observed value */
#define PS5_EPLADDER_UNSUPPORTED 7   /* a number that is no rung: step = the rung number (low byte) */

/* rung 6: the stage PREPAREs with the Linux vector's CFI routes (ps5_stage.c), every other rung without */
#define PS5_EPLADDER_RUNG_USER   6

/* the user program's group (rung 6): 16 KiB aligned, inside the placeholder, away from ps5_sig_scratch.c's 0x7fffffff8000 */
#define PS5_EPLADDER_UVA         0x7fffffff0000ull

/* PS5_EPLADDER_RUNG steps */
#define PS5_ELS_EXEC          10   /* vmspace_exec returned detail */
#define PS5_ELS_EXEC_VM       11   /* p_vmspace after vmspace_exec is not a new vmspace */
#define PS5_ELS_EXEC_BOUNDS   12   /* the user range of the vector is not usable (maxuser too small) */
#define PS5_ELS_MAP_INSERT    20   /* vm_map_insert returned detail (the map was unlocked again) */
#define PS5_ELS_MAP_RANGE     21   /* the placeholder bounds are empty */
#define PS5_ELS_PMAP_ALLOC    30   /* page_block_alloc returned NULL */
#define PS5_ELS_PMAP_REF      31   /* vmspace_acquire_ref returned NULL or another vmspace than p_vmspace */
#define PS5_ELS_PMAP_ENTER    32   /* ps5_mm_enter returned detail */
#define PS5_ELS_PMAP_PTE      33   /* ps5_pte_set / ps5_pte_read failed: detail = errno */
#define PS5_ELS_PMAP_ACCESS   36   /* a PTE grants another access than the step asked for: detail = phase << 8 | slot << 4 | observed access */
#define PS5_ELS_PMAP_REMOVE   38   /* ps5_mm_remove returned detail */
#define PS5_ELS_PMAP_RESIDENT 39   /* resident count after the remove differs from the baseline: detail = difference & 0xffff */
#define PS5_ELS_REL_REMOVE    41   /* rung 41, parent side: ps5_mm_remove returned detail */
#define PS5_ELS_REL_RESIDENT  42   /* rung 41, parent side: resident count after the remove differs from the baseline */
#define PS5_ELS_SIG_ACT       50   /* kern_sigaction refusals: detail = first errno (the ring has the count) */
#define PS5_ELS_SIG_CAUGHT    51   /* sigacts caught bits / oact readback differ from the registered set: detail = number of mismatches */
#define PS5_ELS_FPU_SET       70   /* fpusetregs returned detail (the default image) */
#define PS5_ELS_FPU_GET       71   /* fpugetregs returned detail that is neither 0x20001 nor 0x20002 */
#define PS5_ELS_FPU_COMPARE   72   /* the image read back differs from the one set: detail = case << 8 | what */
#define PS5_ELS_FPU_MXCSR     73   /* the reserved-bit MXCSR case: set rc or readback mismatch */
#define PS5_ELS_FPU_ZERO      74   /* the zero-header case: set or get refused */
#define PS5_ELS_FPU_SIZE      75   /* the image size the CPU reports does not fit the kernel's save area */
#define PS5_ELS_USER_VEC      80   /* rung 6: the Linux vector is not usable by a user process (no vector, or a handler slot does not hold its CFI thunk): detail = which (1 vector, 2 dispatcher, 3 fetch, 4 retval, 5 sendsig, 6 trap) */
#define PS5_ELS_USER_MAP      81   /* rung 6: the program group could not be mapped / made RX / written: detail = errno or the access observed */
#define PS5_ELS_USER_FRAME    82   /* rung 6: the first trapframe does not read back as built (detail = what: 1 cs, 2 ss, 3 rip, 4 rsp, 5 rflags, 6 PCB_FULL_IRET, 7 base refused) */
#define PS5_ELS_USER_ENTRIES  83   /* rung 6, parent: fewer than 2 dispatcher entries while the child ran in user mode: detail = the count */
#define PS5_ELS_USER_STATUS   84   /* rung 6, parent: the reaped child did not die of SIGKILL: detail = wait status */

/* The kernel image bases (text; data offsets are relative to the same base, struct ps5_bases): needed by the rung-1 reads of kernel globals.  Without them (text == 0) those reads are skipped. */
void ps5_epladder_bases(const struct ps5_bases *b);

/* One rung.  `td` is the stage's thread.  Returns the result word. */
ps5_u32 ps5_epladder(void *td, unsigned rung);

#ifdef PS5_HOST_TEST
extern unsigned ps5_epladder_host_xsize;   /* the host harness stands in for CPUID.(0xD,0).EBX */
#endif

#endif
