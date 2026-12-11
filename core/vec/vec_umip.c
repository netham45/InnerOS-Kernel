/* Emulate the five UMIP-protected instructions before a native user #GP is
 * forwarded as SIGSEGV.  Native endpoints execute on the PS5 CPU, not in
 * Linux's #GP handler, so arch/x86/kernel/umip.c never sees this fault.
 * Only #GP(0) from user mode reaches this decoder.  An unreadable instruction
 * or destination is left to the ordinary fault path, with registers intact.
 */
#include "ext_user_if.h"
#include "vec_internal.h"
#include "vec_segemu_decode.h"  /* ModRM effective-address representation */

#define UMIP_MAX_INSN 15u
#define UMIP_CR0_STATE 0x80050033u /* Linux CR0_STATE: PE|MP|ET|NE|WP|AM|PG */
#define UMIP_GDT_BASE 0xfffffffffffe0000ull
#define UMIP_IDT_BASE 0xffffffffffff0000ull

enum umip_kind { UMIP_SGDT = 1, UMIP_SIDT, UMIP_SMSW, UMIP_SLDT, UMIP_STR };
struct umip_insn {
    enum umip_kind kind;
    unsigned len, reg, width, seg, addr_bits;
    int memory;
    struct vsx_mem mem;
};

/* Return 0 for a complete instruction, 1 for a truncated instruction,
 * negative for anything outside the UMIP instruction family. */
static int
umip_decode(const u8 *b, unsigned avail, int compat, struct umip_insn *out)
{
    unsigned n = 0, p66 = 0, p67 = 0, rex = 0, seg = 0, op, modrm, mod, rm, field, count = 0;
    u64 disp = 0;
    struct umip_insn in = {0};

    while (n < avail && n < UMIP_MAX_INSN) {
        u8 p = b[n];
        if (p == 0x66 && !p66) p66 = 1;
        else if (p == 0x67 && !p67) p67 = 1;
        else if ((p == 0x64 || p == 0x65) && !seg) seg = p;
        else if (!compat && p >= 0x40 && p <= 0x4f && !rex) rex = p;
        else break;
        n++;
    }
    if (n + 2 > avail || n + 2 > UMIP_MAX_INSN) return 1;
    if (b[n++] != 0x0f) return -1;
    op = b[n++];
    if (op != 0x00 && op != 0x01) return -1;
    if (n >= avail || n >= UMIP_MAX_INSN) return 1;
    modrm = b[n++]; mod = modrm >> 6; field = (modrm >> 3) & 7; rm = modrm & 7;
    if (op == 0x01) {
        if (field == 0) in.kind = UMIP_SGDT;
        else if (field == 1) in.kind = UMIP_SIDT;
        else if (field == 4) in.kind = UMIP_SMSW;
    } else {
        if (field == 0) in.kind = UMIP_SLDT;
        else if (field == 1) in.kind = UMIP_STR;
    }
    if (!in.kind || ((in.kind == UMIP_SGDT || in.kind == UMIP_SIDT) && mod == 3)) return -1;
    in.memory = mod != 3;
    in.reg = rm | ((!compat && (rex & 1)) ? 8 : 0);
    in.width = p66 ? 2 : (!compat && (rex & 8)) ? 8 : 4;
    in.seg = seg;
    in.addr_bits = compat ? (p67 ? 16 : 32) : (p67 ? 32 : 64);
    in.mem.base = in.mem.index = -1;
    in.mem.scale = 1;
    if (in.memory) {
        if (in.addr_bits == 16) {
            /* 16-bit addressing uses the bx/bp and si/di pairs. */
            static const signed char base[8] = { 3, 3, 5, 5, 6, 7, 5, 3 };
            static const signed char index[8] = { 6, 7, 6, 7, -1, -1, -1, -1 };
            if (mod == 0 && rm == 6) count = 2;
            else { in.mem.base = base[rm]; in.mem.index = index[rm]; }
            if (mod == 1) count = 1;
            if (mod == 2) count = 2;
        } else if (rm == 4) {
            unsigned sib, idx, bas;
            if (n >= avail || n >= UMIP_MAX_INSN) return 1;
            sib = b[n++]; idx = (sib >> 3) & 7; bas = sib & 7;
            in.mem.scale = 1u << (sib >> 6);
            if (idx != 4 || (!compat && (rex & 2)))
                in.mem.index = idx | ((!compat && (rex & 2)) ? 8 : 0);
            if (mod == 0 && bas == 5) count = 4;
            else in.mem.base = bas | ((!compat && (rex & 1)) ? 8 : 0);
        } else if (mod == 0 && rm == 5) {
            in.mem.rip_rel = in.addr_bits == 64;
            count = 4;
        } else in.mem.base = in.reg;
        if (in.addr_bits != 16) {
            if (mod == 1) count = 1;
            if (mod == 2) count = 4;
        }
        if (count > avail - n || count > UMIP_MAX_INSN - n) return 1;
        for (unsigned i = 0; i < count; ++i) disp |= (u64)b[n++] << (i * 8);
        if (count) {
            u64 sign = 1ull << (count * 8 - 1);
            in.mem.disp = (long long)(disp & (sign - 1)) - (long long)(disp & sign);
        }
    }
    in.len = n;
    *out = in;
    return 0;
}

static u64 *
umip_reg(struct lkl_vec_regs *r, unsigned n)
{
    switch (n) {
    case 0: return &r->rax; case 1: return &r->rcx;
    case 2: return &r->rdx; case 3: return &r->rbx;
    case 4: return &r->rsp; case 5: return &r->rbp;
    case 6: return &r->rsi; case 7: return &r->rdi;
    case 8: return &r->r8;  case 9: return &r->r9;
    case 10: return &r->r10; case 11: return &r->r11;
    case 12: return &r->r12; case 13: return &r->r13;
    case 14: return &r->r14; default: return &r->r15;
    }
}

int
vec_umip_try(void *td, struct lkl_ktask *kt, void *tf)
{
    u8 code[UMIP_MAX_INSN], result[10] = {0};
    struct umip_insn in;
    struct lkl_vec_regs regs;
    u64 rip = TF64(tf, tf_rip), value = 0;
    unsigned first, len;
    int compat, dec;

    if (!vec_usable(kt) || TF64(tf, tf_err) != 0 || !rip || rip >= LKL_VEC_TASK_SIZE)
        return 0;
    compat = TF64(tf, tf_cs) != VK->k_UCODESEL;
    first = 4096u - (unsigned)(rip & 4095u);
    if (first > UMIP_MAX_INSN) first = UMIP_MAX_INSN;
    if (VI->copyin((const void *)(unsigned long)rip, code, first) != 0) return 0;
    dec = umip_decode(code, first, compat, &in);
    if (dec == 1 && first < UMIP_MAX_INSN &&
        rip + UMIP_MAX_INSN <= LKL_VEC_TASK_SIZE &&
        VI->copyin((const void *)(unsigned long)(rip + first), code + first,
                   UMIP_MAX_INSN - first) == 0)
        dec = umip_decode(code, UMIP_MAX_INSN, compat, &in);
    if (dec != 0) return 0;

    lkl_vec_regs_from_tf(tf, TD_PCB(td), (u64)-1, &regs);
    switch (in.kind) {
    case UMIP_SGDT: value = UMIP_GDT_BASE; break;
    case UMIP_SIDT: value = UMIP_IDT_BASE; break;
    case UMIP_SMSW: value = UMIP_CR0_STATE; break;
    case UMIP_SLDT: value = lkl_ext_user_umip_ldt(kt->handle) ? 10 * 8 : 0; break;
    case UMIP_STR: value = 8 * 8; break; /* Linux x86_64 GDT_ENTRY_TSS * 8 */
    }
    if (in.kind == UMIP_SGDT || in.kind == UMIP_SIDT) {
        len = compat ? 6 : 10;
        for (unsigned i = 2; i < len; ++i) result[i] = (u8)(value >> (8 * (i - 2)));
    } else {
        len = in.memory ? 2 : in.width;
        for (unsigned i = 0; i < len; ++i) result[i] = (u8)(value >> (8 * i));
    }
    if (!in.memory) {
        /* Linux's umip.c writes exactly opnd_bytes into the saved GPR. */
        __builtin_memcpy(umip_reg(&regs, in.reg), result, len);
    } else {
        u64 gpr[16], addr;
        for (unsigned i = 0; i < 16; ++i) gpr[i] = *umip_reg(&regs, i);
        addr = vsx_ea(&in.mem, gpr, rip, in.len);
        if (in.addr_bits == 16) addr &= 0xffff;
        if (in.addr_bits == 32) addr &= 0xffffffff;
        if (in.seg == 0x64) addr += regs.fs_base;
        if (in.seg == 0x65) addr += regs.gs_base;
        if (addr >= LKL_VEC_TASK_SIZE || len > LKL_VEC_TASK_SIZE - addr ||
            VI->copyout(result, (void *)(unsigned long)addr, len) != 0)
            return 0;
    }
    regs.rip += in.len;
    (void)lkl_vec_regs_to_tf(tf, TD_PCB(td), &regs, kt->ia32_process);
    return 1;
}
