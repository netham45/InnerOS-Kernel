/* Narrow #GP selector-emulation decoder; deliberately not an x86 decoder.
 * 64-bit code (vsx_decode): only ff /5 m16:32, exactly 48 cf, and 8e /4 are admitted.
 * 32-bit code (vsx_decode32, ELF32 tasks and Wine's compat code): only 8e /4 and 8e /5 (mov r/m16 to %fs / %gs) with 32-bit addressing. */
#ifndef VEC_SEGEMU_DECODE_H
#define VEC_SEGEMU_DECODE_H

typedef unsigned char vsx_u8;
typedef unsigned long long vsx_u64;
enum vsx_kind { VSX_NONE = 0, VSX_FARJMP32 = 1, VSX_IRETQ = 2, VSX_MOV_FS = 3, VSX_MOV_GS = 4 };
enum vsx_opkind { VSX_OP_NONE = 0, VSX_OP_REG = 1, VSX_OP_MEM = 2 };
enum vsx_err { VSX_E_TRUNC = 1, VSX_E_PREFIX, VSX_E_OPCODE,
    VSX_E_MODRM, VSX_E_REXW, VSX_E_FORM };
struct vsx_mem { int base; int index; unsigned scale; long long disp; int rip_rel; };
struct vsx_insn { enum vsx_kind kind; unsigned len; enum vsx_opkind op;
    unsigned reg; struct vsx_mem mem; };

static inline int vsx_decode(const vsx_u8 *b, unsigned avail, struct vsx_insn *out)
{
    struct vsx_insn v = {0};
    unsigned n = 0, p66 = 0, rex = 0, have_rex = 0;
    unsigned c, mod, rm, field, count = 0;
    vsx_u64 d = 0;
    *out = v;
    /* Prefix ordering is checked before opcode/form checks. */
    for (;;) {
        if (n >= avail || n >= 15) return -VSX_E_TRUNC;
        c = b[n++];
        if (c == 0x66) {
            if (p66 || have_rex) return -VSX_E_PREFIX;
            p66 = 1;
        } else if (c >= 0x40 && c <= 0x4f) {
            if (have_rex) return -VSX_E_PREFIX;
            rex = c; have_rex = 1;
        } else if (c == 0x67 || c == 0x26 || c == 0x2e ||
                   c == 0x36 || c == 0x3e || c == 0x64 ||
                   c == 0x65 || c == 0xf0 || c == 0xf2 || c == 0xf3) {
            return -VSX_E_PREFIX;
        } else break;
    }
    if (c == 0xcf) {
        if (p66) return -VSX_E_PREFIX;
        if (avail < 2) return -VSX_E_TRUNC;
        if (!(rex & 8)) return -VSX_E_REXW;
        if (rex != 0x48) return -VSX_E_FORM;
        v.kind = VSX_IRETQ;
        v.len = n;
        *out = v;
        return 0;
    }
    if (c != 0xff && c != 0x8e) return -VSX_E_OPCODE;
    if (c == 0xff) {
        if (p66 || (rex & 4)) return -VSX_E_PREFIX;
        if (rex & 8) return -VSX_E_REXW;
        v.kind = VSX_FARJMP32;
    } else v.kind = VSX_MOV_FS;
    if (n >= avail || n >= 15) return -VSX_E_TRUNC;
    field = b[n++];
    mod = field >> 6; rm = field & 7;
    if (((field >> 3) & 7) != (c == 0xff ? 5u : 4u) ||
        (c == 0x8e && (rex & 4)) || (c == 0xff && mod == 3))
        return -VSX_E_MODRM;
    if (mod == 3) {
        v.op = VSX_OP_REG;
        v.reg = rm | ((rex & 1) << 3);
    } else {
        v.op = VSX_OP_MEM;
        v.mem.base = -1; v.mem.index = -1; v.mem.scale = 1;
        if (rm == 4) {
            unsigned sib, idx, base;
            if (n >= avail || n >= 15) return -VSX_E_TRUNC;
            sib = b[n++]; idx = (sib >> 3) & 7; base = sib & 7;
            v.mem.scale = 1u << (sib >> 6);
            if (idx != 4 || (rex & 2)) v.mem.index = (int)(idx | ((rex & 2) << 2));
            if (mod == 0 && base == 5) count = 4;
            else v.mem.base = (int)(base | ((rex & 1) << 3));
        } else if (mod == 0 && rm == 5) {
            v.mem.rip_rel = 1; count = 4;
        } else v.mem.base = (int)(rm | ((rex & 1) << 3));
        if (mod == 1) count = 1;
        if (mod == 2) count = 4;
        if (count > avail - n || count > 15 - n) return -VSX_E_TRUNC;
        for (unsigned i = 0; i < count; ++i) d |= (vsx_u64)b[n++] << (8 * i);
        /* Subtraction in the signed range avoids implementation-defined casts. */
        if (count) v.mem.disp = (long long)(d & (((vsx_u64)1 << (8 * count - 1)) - 1)) -
            (long long)(d & ((vsx_u64)1 << (8 * count - 1)));
    }
    v.len = n;
    *out = v;
    return 0;
}

/* Compat-mode (32-bit code) decode of `8e /4` / `8e /5`.  One optional operand-size prefix 66 (redundant for a 16-bit selector move); every other prefix (address-size 67, segment overrides,
 * lock, rep) and every REX-looking byte (an inc/dec here) is refused.  Memory operands use 32-bit addressing: [base + index*scale + disp8/32] or absolute disp32 (mod 0, rm 5);
 * there is no rip-relative form. */
static inline int vsx_decode32(const vsx_u8 *b, unsigned avail, struct vsx_insn *out)
{
    struct vsx_insn v = {0};
    unsigned n = 0, c, mod, rm, field, count = 0;
    vsx_u64 d = 0;
    *out = v;
    if (n >= avail) return -VSX_E_TRUNC;
    c = b[n++];
    if (c == 0x66) {
        if (n >= avail) return -VSX_E_TRUNC;
        c = b[n++];
    }
    if (c != 0x8e) {
        if (c == 0x67 || c == 0x26 || c == 0x2e || c == 0x36 || c == 0x3e || c == 0x64 ||
            c == 0x65 || c == 0xf0 || c == 0xf2 || c == 0xf3 || c == 0x66 || (c >= 0x40 && c <= 0x4f))
            return -VSX_E_PREFIX;
        return -VSX_E_OPCODE;
    }
    if (n >= avail) return -VSX_E_TRUNC;
    field = b[n++];
    mod = field >> 6; rm = field & 7;
    switch ((field >> 3) & 7) {
    case 4: v.kind = VSX_MOV_FS; break;
    case 5: v.kind = VSX_MOV_GS; break;
    default: return -VSX_E_MODRM;
    }
    if (mod == 3) {
        v.op = VSX_OP_REG;
        v.reg = rm;
    } else {
        v.op = VSX_OP_MEM;
        v.mem.base = -1; v.mem.index = -1; v.mem.scale = 1;
        if (rm == 4) {
            unsigned sib, idx, base;
            if (n >= avail) return -VSX_E_TRUNC;
            sib = b[n++]; idx = (sib >> 3) & 7; base = sib & 7;
            v.mem.scale = 1u << (sib >> 6);
            if (idx != 4) v.mem.index = (int)idx;
            if (mod == 0 && base == 5) count = 4;
            else v.mem.base = (int)base;
        } else if (mod == 0 && rm == 5) {
            count = 4;                          /* absolute disp32 */
        } else v.mem.base = (int)rm;
        if (mod == 1) count = 1;
        if (mod == 2) count = 4;
        if (count > avail - n || count > 15 - n) return -VSX_E_TRUNC;
        for (unsigned i = 0; i < count; ++i) d |= (vsx_u64)b[n++] << (8 * i);
        if (count) v.mem.disp = (long long)(d & (((vsx_u64)1 << (8 * count - 1)) - 1)) -
            (long long)(d & ((vsx_u64)1 << (8 * count - 1)));
    }
    v.len = n;
    *out = v;
    return 0;
}

static inline vsx_u64 vsx_ea(const struct vsx_mem *m, const vsx_u64 gpr[16],
                             vsx_u64 rip_of_this_insn, unsigned len)
{
    vsx_u64 a = (vsx_u64)m->disp;
    if (m->rip_rel) return rip_of_this_insn + len + a;
    if (m->base >= 0) a += gpr[m->base];
    if (m->index >= 0) a += gpr[m->index] * m->scale;
    return a;
}
#endif
