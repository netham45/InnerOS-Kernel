/*
 * lkl_fault.h - kernel-mode fault containment and big-stack calls.
 *
 * lkl_fault_arm(td) points td->td_pcb->pcb_onfault at an asm pad.  FreeBSD's
 * trap() resumes kernel-mode #PF (not-present user VA or failed kernel VA) and
 * #GP/#SS/#NP at pcb_onfault when it is non-NULL (amd64/trap.c: T_PROTFLT
 * path, trap_pfault after_vmfault), so a wild access in LKL code lands on the
 * pad, which runs on the faulting stack and calls lkl_host_dead(FAULT): DEAD
 * is set, sleepers wake, and the thread unwinds to its innermost
 * lkl_host_entry_run frame.  copyin/copyout zero pcb_onfault when they finish,
 * so code that calls them inside a guarded region must re-arm.
 * Not containable (plan section 5 item 3): faults with td_critnest != 0 or a
 * non-sleepable lock held, SMAP violations, double faults, stack overflow.
 */
#ifndef LKL_FAULT_H
#define LKL_FAULT_H

/* Returns the previous pcb_onfault (an opaque cookie for restore). */
void *lkl_fault_arm(void *td);
void  lkl_fault_restore(void *td, void *prev);

/* Run fn(arg) with the stack pointer at `top` (16-byte aligned by the callee
 * stub), return its result.  The caller keeps the original stack for its
 * unwind frame (lkl_host_entry_run), so a DEAD longjmp returns correctly. */
int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg);

#endif
