/*
 * vec_segemu.c - the narrow decode exception of docs/KERNEL_LKL_SEGMENT_ABI.md section 11 (user ruling 2026-11-13: stock, unmodified Wine must run 32-bit Windows
 * programs; plan 3.3, AGENTS.md).  A user #GP in 64-bit mode may be completed here when the single faulting instruction is exactly one of
 *     ff /5   far jmp m16:32        selector 0x23    (to Linux's 32-bit code segment)
 *     48 cf   iretq                 CS slot 0x23     (idem)
 *     8e /4   mov r/m16,%fs         value 0x63       (Linux's 32-bit TLS segment)
 * (vec_segemu_decode.h accepts nothing else).  In compat-mode (32-bit) code, for the TLS selectors of an ELF32 task, exactly
 *     8e /4, 8e /5   mov r/m16,%fs|%gs   value 0x63 / 0x6b / 0x73 (Linux's TLS entries 12..14; vsx_decode32)
 * The core decodes, computes the effective address and hands Linux a resolved request; Linux reads the operands
 * (full fault semantics), checks the selector VALUES and maps them onto LDT aliases of the mm (kernel/arch/lkl/kernel/ext_user/ldt.c).  Everything that is not
 * exactly that - another instruction, another selector, an unreadable or truncated instruction - returns 0 here and the ordinary
 * fault path (Linux's own #GP / SIGSEGV) runs: no general decoder, no scanning, no fallback.
 *
 * Runs from lkl_sv_sendsig with the proc/ps locks dropped (copyin may fault in the page it reads; only the instruction bytes at tf_rip are read here).
 */
#include "vec_internal.h"
#include "ext_user_if.h"
#include "vec_segemu_decode.h"

#define VEC_INSN_MAX 15u
static inline u64
segemu_tsc(void)
{
    u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}


int
vec_segemu_try(void *td, struct lkl_ktask *kt, void *tf)
{
    struct vec_call c;
    struct vsx_insn in;
    vsx_u8 buf[VEC_INSN_MAX];
    vsx_u64 gpr[16];
    u64 rip = TF64(tf, tf_rip);
    unsigned first, avail;
    int r, left;
    u64 redirect_t0 = 0;

    int compat;

    if (!vec_usable(kt))
        return 0;
    compat = TF64(tf, tf_cs) != VK->k_UCODESEL;         /* 32-bit code: its own decoder (32-bit operand / address sizes) */
    if (rip == 0 || rip >= LKL_VEC_TASK_SIZE)
        return 0;
    /* The instruction page is resident (the CPU just fetched it); a second page is read only when the instruction crosses into it. */
    first = 4096u - (unsigned)(rip & 4095u);
    if (first > VEC_INSN_MAX)
        first = VEC_INSN_MAX;
    if (VI->copyin((const void *)(unsigned long)rip, buf, first) != 0)
        return 0;
    avail = first;
    r = compat ? vsx_decode32(buf, avail, &in) : vsx_decode(buf, avail, &in);
    if (r == -VSX_E_TRUNC && first < VEC_INSN_MAX) {
        if (rip + VEC_INSN_MAX > LKL_VEC_TASK_SIZE ||
            VI->copyin((const void *)(unsigned long)(rip + first), buf + first, VEC_INSN_MAX - first) != 0)
            return 0;
        avail = VEC_INSN_MAX;
        r = compat ? vsx_decode32(buf, avail, &in) : vsx_decode(buf, avail, &in);
    }
    if (r != 0)
        return 0;

    c.kind = VC_SEGEMU;
    c.action = 0;
    c.signal = c.code = 0;
    c.address = 0;
    c.trap_number = c.error_code = 0;
    lkl_vec_regs_from_tf(tf, TD_PCB(td), (u64)-1, &c.regs);
    gpr[0] = c.regs.rax; gpr[1] = c.regs.rcx; gpr[2] = c.regs.rdx; gpr[3] = c.regs.rbx;
    gpr[4] = c.regs.rsp; gpr[5] = c.regs.rbp; gpr[6] = c.regs.rsi; gpr[7] = c.regs.rdi;
    gpr[8] = c.regs.r8;  gpr[9] = c.regs.r9;  gpr[10] = c.regs.r10; gpr[11] = c.regs.r11;
    gpr[12] = c.regs.r12; gpr[13] = c.regs.r13; gpr[14] = c.regs.r14; gpr[15] = c.regs.r15;
    c.segemu.kind = (u32)in.kind;
    c.segemu.len = in.len;
    c.segemu.flags = 0;
    c.segemu.pad = 0;
    c.segemu.ea = 0;
    c.segemu.value = 0;
    switch (in.kind) {
    case VSX_FARJMP32:
        c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len);
        break;
    case VSX_IRETQ:
        break;                                          /* Linux reads the frame at the user rsp */
    case VSX_MOV_FS:
    case VSX_MOV_GS:
        if (in.op == VSX_OP_REG) {
            c.segemu.value = gpr[in.reg] & 0xffffu;
        } else {
            c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len);
            if (compat)
                c.segemu.ea &= 0xffffffffull;           /* 32-bit addressing wraps */
            c.segemu.flags = LKL_SEGEMU_F_MEM;
        }
        if (in.kind == VSX_MOV_GS)
            c.segemu.flags |= LKL_SEGEMU_F_GS;
        if (compat)
            c.segemu.flags |= LKL_SEGEMU_F_COMPAT;
        c.segemu.kind = (u32)LKL_SEGEMU_MOV_FS;
        break;
    default:
        return 0;
    }
    if (in.kind == VSX_FARJMP32 || in.kind == VSX_IRETQ)
        redirect_t0 = segemu_tsc();
    left = vec_handle(td, kt, &c);
    if (left == 2)
        return 0;                                       /* declined: nothing changed, the ordinary fault path follows */
    if (redirect_t0 != 0 && left == 0) {
        VEC_STAT(segemu_redirect_count);
        __atomic_add_fetch(&vec_stats.segemu_redirect_cycles, segemu_tsc() - redirect_t0, __ATOMIC_RELAXED);
    }
    return left ? 2 : 1;
}

/*
 * `int $0x80` as a #GP.  On the PS5 (retail 10.60) IDT vector 0x80 is a DPL 0 gate and the kernel has no ia32 syscall stub (docs/PS5_RESEARCH_ANSWERS.md section 6, R:F Q31): a user `int $0x80`
 * raises #GP with hardware error code (0x80 << 3) | 2 = 0x402 and the saved rip points AT the `cd 80`.  The guest's i386 ABI is that instruction (the vDSO's int80 gate, glibc's
 * fallback), so the core serves it here the way the hardware would have: rip += 2 (32 bits in compat mode), then the exact path of an `int $0x80` frame (vec_int80: Linux's ia32 table,
 * the register image untouched).  Nothing else is decoded: the error code and the two bytes must both match, so no other #GP is ever taken for it.  Native tiers never get here (their
 * gate is DPL 3 and reaches lkl_dispatch).
 */
int
vec_int80_trap_try(void *td, struct lkl_ktask *kt, void *tf)
{
    u8 b[2];
    u64 rip = TF64(tf, tf_rip), next;

    if (!vec_usable(kt))
        return 0;
    if ((TF64(tf, tf_cs) & 3) != 3 || TF64(tf, tf_err) != 0x402)
        return 0;
    if (rip == 0 || rip + 2 > LKL_VEC_TASK_SIZE)
        return 0;
    if (VI->copyin((const void *)(unsigned long)rip, b, 2) != 0)
        return 0;
    if (b[0] != 0xcd || b[1] != 0x80)
        return 0;
    next = rip + 2;
    if (TF64(tf, tf_cs) != VK->k_UCODESEL)
        next &= 0xffffffffull;                          /* eip wraps at 4 GiB */
    TF64(tf, tf_rip) = next;
    (void)vec_int80(td, kt, tf);
    return 1;
}
