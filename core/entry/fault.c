/*
 * fault.c - pcb_onfault pad and call-on-stack (see lkl_fault.h).
 */
#include "lkl_keep.h"
#include "lkl_fault.h"
#include "lkl_host.h"

/*
 * The pad.  Entered by trap() returning to pcb_onfault: kernel mode, registers
 * and rsp as at the faulting instruction (possibly misaligned, mid-function).
 * Never returns: lkl_host_dead unwinds to the entry frame with longjmp.
 */
__asm__(
    "	.text\n"
    "	.type	lkl_fault_pad, @function\n"
    "lkl_fault_pad:\n"
    "	cld\n"
    "	movq	%rsp, %rdi\n"          /* rsp at the fault: the note walks it for return addresses and finds the trap frame below it */
    "	subq	$1024, %rsp\n"         /* the kernel trap frame (hardware frame + saved registers) sits just below the faulting rsp: keep the pad's own */
    "	andq	$-16, %rsp\n"          /* calls out of it, or they would overwrite the registers the note is about to print */
    "	call	lkl_fault_note\n"
    "	movl	$3, %edi\n"             /* LKL_HOST_DEAD_FAULT */
    "	call	lkl_host_dead\n"
    "	ud2\n"
    "	.size	lkl_fault_pad, .-lkl_fault_pad\n"
    /* int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg) */
    "	.globl	lkl_call_on_stack\n"
    "	.hidden	lkl_call_on_stack\n"
    "	.type	lkl_call_on_stack, @function\n"
    "lkl_call_on_stack:\n"
    "	pushq	%rbp\n"
    "	movq	%rsp, %rbp\n"
    "	andq	$-16, %rdi\n"
    "	movq	%rdi, %rsp\n"
    "	movq	%rdx, %rdi\n"
    "	call	*%rsi\n"
    "	movq	%rbp, %rsp\n"
    "	popq	%rbp\n"
    "	ret\n"
    "	.size	lkl_call_on_stack, .-lkl_call_on_stack\n");

extern char lkl_fault_pad[] LKL_HIDDEN;
void lkl_fault_note(unsigned long fault_rsp) LKL_HIDDEN;

static int put_hex(char *p, lkl_u64 v)
{
    static const char hx[] = "0123456789abcdef";
    int n = 0, i;

    for (i = 60; i >= 0; i -= 4) {
        if (n == 0 && i && !(v >> i))
            continue;
        p[n++] = hx[(v >> i) & 15];
    }
    return n;
}

/* The kernel trap frame of the fault.  trap() returned to pcb_onfault (this pad) with the stack as at the faulting instruction; the CPU had
 * pushed the hardware frame at (rsp & ~15) downwards and alltraps the registers below it, so struct trapframe ends at that address and its
 * tf_rsp names the faulting rsp - which proves the guess.  tf_rip is NOT the faulting instruction (trap() overwrote it with pcb_onfault = this pad),
 * so it is not printed; the faulting function is read from the stack's return addresses and the register values.  The pad moved off the frame (subq above) so it is still intact.  td_frame is NOT
 * it: for a kernel thread that is the unused user frame (this note used to print trap=0 err=0 addr=0 from it). */
static const lkl_u8 *fault_frame(unsigned long fault_rsp)
{
    const lkl_u8 *tf;
    unsigned long top = fault_rsp & ~15ul;
    unsigned long d;

    if (kab->sizeof_trapframe == 0 || kab->sizeof_trapframe > 512)
        return 0;
    /* The frame normally ends exactly at `top`; look a little lower too (a frame pushed under a different alignment).  Candidates are only
     * read while the whole frame lies in the stack page span of fault_rsp or the one below it (the pad moved 1 KiB down, so these pages are
     * the live stack); the proof is tf_rsp == fault_rsp. */
    for (d = 0; d <= 64; d += 8) {
        unsigned long base = top - kab->sizeof_trapframe - d;

        if ((base >> 12) + 1 < (fault_rsp >> 12))
            break;
        tf = (const lkl_u8 *)base;
        if (*(const lkl_u64 *)(tf + kab->trapframe_tf_rsp) == fault_rsp)
            return tf;
    }
    return 0;
}

static int put_reg(char *m, int n, const char *name, lkl_u64 v, lkl_u64 base, lkl_u64 total)
{
    int i;

    m[n++] = ' ';
    for (i = 0; name[i]; i++)
        m[n++] = name[i];
    m[n++] = '=';
    if (v >= base && v < base + total) {             /* a pointer into the blob: relative, like the return addresses */
        m[n++] = '+';
        v -= base;
    }
    return n + put_hex(m + n, v);
}

/* Called by the pad on the faulting stack (nothing may fault here: the stack words are read only while they lie inside the same kernel
 * stack page span as rsp). Writes to the log ring (LOG_READ after DEAD): fault and raw stack words, bounded task-stack location
 * (including distance to its lower guard), then the general registers. The original RIP was replaced by pcb_onfault in trap(). */
void lkl_fault_note(unsigned long fault_rsp)
{
    static volatile unsigned int busy;
    char m[512];
    int n = 0, i, k;
    const lkl_u8 *tf;
    lkl_u64 base, total;
    const unsigned long *sp;
    static const char a[] = "core: FAULT", d[] = " ret:", r2[] = "core: FAULT regs";

    /* A fault inside the note re-enters the pad: the second time through, skip the note. */
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_SEQ_CST))
        return;
    base = lkl_blob_header.relocated_base;
    total = lkl_blob_header.total_size;
    tf = fault_frame(fault_rsp);
    sp = (const unsigned long *)(fault_rsp & ~7ul);
    for (i = 0; i + 1 < (int)sizeof(a); i++)
        m[n++] = a[i];
    if (tf) {
#define TF64(f) (*(const lkl_u64 *)(tf + kab->trapframe_##f))
        n = put_reg(m, n, "trap", TF64(tf_trapno) & 0xffffffff, 0, 0);
        n = put_reg(m, n, "err", TF64(tf_err) & 0xffffffff, 0, 0);
        n = put_reg(m, n, "cr2", TF64(tf_addr), base, total);
        n = put_reg(m, n, "rsp", TF64(tf_rsp), base, total);
        n = put_reg(m, n, "rflags", TF64(tf_rflags), 0, 0);
    } else {
        for (i = 0; "  no-trapframe"[i]; i++)
            m[n++] = "  no-trapframe"[i];
        n = put_reg(m, n, "rsp", fault_rsp, base, total);                    /* so the stack can still be read by hand */
    }
    for (i = 0; i + 1 < (int)sizeof(d); i++)
        m[n++] = d[i];
    for (k = 0; k < 96 && n < 300 && (((unsigned long)(sp + k)) & 0xfff) != 0; k++) {
        lkl_u64 w = sp[k];

        if (w >= base && w < base + total) {
            m[n++] = ' ';
            m[n++] = '+';
            n += put_hex(m + n, w - base);
        }
    }
    m[n++] = '\n';
    lkl_host_log_write(m, n);
    {
        static const char h[] = "core: FAULT stack";
        unsigned long size = 0;
        unsigned long low = (unsigned long)lkl_core_host_ops.thread_stack(&size);
        unsigned long rsp = tf ? TF64(tf_rsp) : fault_rsp;
        unsigned long left = low && rsp >= low && rsp - low < size ?
            rsp - low : 0;

        n = 0;
        for (i = 0; i + 1 < (int)sizeof(h); i++)
            m[n++] = h[i];
        n = put_reg(m, n, "low", low, base, total);
        n = put_reg(m, n, "high", low && size <= ~0ul - low ? low + size : 0, base, total);
        n = put_reg(m, n, "left", left, 0, 0);
        n = put_reg(m, n, "outside", !low || rsp < low || rsp - low >= size, 0, 0);
        m[n++] = '\n';
        lkl_host_log_write(m, n);
    }
    /* tf_rip is gone (trap() replaced it with this pad), so the first words at the fault rsp are the best proof of WHERE it faulted: a call's pushed
     * return address at [rsp] means the fault is in the callee's first instructions, a saved rbp/args means mid-function.  Raw words, blob pointers
     * relative, read only while they lie in the stack page span of rsp. */
    {
        static const char sk[] = "core: FAULT stk";

        n = 0;
        for (i = 0; i + 1 < (int)sizeof(sk); i++)
            m[n++] = sk[i];
        for (k = 0; k < 10 && (((unsigned long)(sp + k)) & 0xfff) != 0; k++)
            n = put_reg(m, n, "", sp[k], base, total);
        m[n++] = '\n';
        lkl_host_log_write(m, n);
    }
    if (tf) {
        static const char *const names[] = { "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
        const lkl_u64 vals[15] = { TF64(tf_rax), TF64(tf_rbx), TF64(tf_rcx), TF64(tf_rdx), TF64(tf_rsi), TF64(tf_rdi), TF64(tf_rbp), TF64(tf_r8),
                                   TF64(tf_r9), TF64(tf_r10), TF64(tf_r11), TF64(tf_r12), TF64(tf_r13), TF64(tf_r14), TF64(tf_r15) };
        int from;

        for (from = 0; from < 15; from += 8) {         /* two lines: a line is at most 16 + 8 x 22 = 192 bytes */
            n = 0;
            for (i = 0; i + 1 < (int)sizeof(r2); i++)
                m[n++] = r2[i];
            for (k = from; k < from + 8 && k < 15; k++)
                n = put_reg(m, n, names[k], vals[k], base, total);
            m[n++] = '\n';
            lkl_host_log_write(m, n);
        }
#undef TF64
    }
    __atomic_store_n(&busy, 0, __ATOMIC_SEQ_CST);
}
_Static_assert(LKL_HOST_DEAD_FAULT == 3, "fault.c pad passes 3");

static void **onfault_slot(void *td)
{
    lkl_u8 *pcb = *(lkl_u8 **)((lkl_u8 *)td + kab->thread_td_pcb);

    return (void **)(pcb + kab->pcb_pcb_onfault);
}

void *lkl_fault_arm(void *td)
{
    void **slot = onfault_slot(td);
    void *prev = *slot;

    *slot = lkl_fault_pad;
    return prev;
}

void lkl_fault_restore(void *td, void *prev)
{
    *onfault_slot(td) = prev;
}
