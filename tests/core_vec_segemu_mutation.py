#!/usr/bin/env python3
"""Mutation check of the stock-Wine code of core/vec (vec_segemu.c request building, the vec_sig.c #GP hook, vec_syscall.c / vec_dispatch.c `int $0x80`
identification and dispatch, vec_dispatch.c decline handling) against core/vec/test/vec_host.c (t_segemu, t_int80).  Every mutant must make the host test fail.
Exit 0 only if all die.  Writes build/core-vec-segemu-mutation.json."""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
M = [
    # ---- vec_segemu.c
    ("vec_segemu.c", "compat mode not detected", "compat = TF64(tf, tf_cs) != VK->k_UCODESEL;", "compat = 0;"),
    ("vec_segemu.c", "64-bit code decoded as compat", "compat = TF64(tf, tf_cs) != VK->k_UCODESEL;", "compat = 1;"),
    ("vec_segemu.c", "usable task not required", "    if (!vec_usable(kt))\n        return 0;\n    compat", "    compat"),
    ("vec_segemu.c", "compat decoder not used", "r = compat ? vsx_decode32(buf, avail, &in) : vsx_decode(buf, avail, &in);\n    if (r == -VSX_E_TRUNC", "r = vsx_decode(buf, avail, &in);\n    if (r == -VSX_E_TRUNC"),
    ("vec_segemu.c", "compat decoder not used on the second read", "        r = compat ? vsx_decode32(buf, avail, &in) : vsx_decode(buf, avail, &in);\n    }", "        r = vsx_decode(buf, avail, &in);\n    }"),
    ("vec_segemu.c", "compat ea not wrapped", "                c.segemu.ea &= 0xffffffffull;           /* 32-bit addressing wraps */", "                (void)0;"),
    ("vec_segemu.c", "gs flag not set", "        if (in.kind == VSX_MOV_GS)\n            c.segemu.flags |= LKL_SEGEMU_F_GS;", "        (void)0;"),
    ("vec_segemu.c", "compat flag not set", "        if (compat)\n            c.segemu.flags |= LKL_SEGEMU_F_COMPAT;", "        (void)0;"),
    ("vec_segemu.c", "gs request kind", "        c.segemu.kind = (u32)LKL_SEGEMU_MOV_FS;", "        c.segemu.kind = (u32)in.kind;"),
    ("vec_segemu.c", "rip 0 read", "if (rip == 0 || rip >= LKL_VEC_TASK_SIZE)", "if (rip >= LKL_VEC_TASK_SIZE)"),
    ("vec_segemu.c", "rip beyond the user range read", "if (rip == 0 || rip >= LKL_VEC_TASK_SIZE)", "if (rip == 0)"),
    ("vec_segemu.c", "rip at the limit read", "rip >= LKL_VEC_TASK_SIZE)", "rip > LKL_VEC_TASK_SIZE)"),
    ("vec_segemu.c", "first chunk not cut at the page end", "    first = 4096u - (unsigned)(rip & 4095u);\n", "    first = VEC_INSN_MAX;\n"),
    ("vec_segemu.c", "page size wrong", "4096u - (unsigned)(rip & 4095u)", "2048u - (unsigned)(rip & 2047u)"),
    ("vec_segemu.c", "first chunk too long", "    if (first > VEC_INSN_MAX)\n        first = VEC_INSN_MAX;\n", ""),
    ("vec_segemu.c", "first copyin failure ignored", "    if (VI->copyin((const void *)(unsigned long)rip, buf, first) != 0)\n        return 0;\n", "    (void)VI->copyin((const void *)(unsigned long)rip, buf, first);\n"),
    ("vec_segemu.c", "second chunk only on truncation", "if (r == -VSX_E_TRUNC && first < VEC_INSN_MAX) {", "if (first < VEC_INSN_MAX) {"),
    ("vec_segemu.c", "second chunk never read", "if (r == -VSX_E_TRUNC && first < VEC_INSN_MAX) {", "if (0) {"),
    ("vec_segemu.c", "second chunk failure ignored", "            VI->copyin((const void *)(unsigned long)(rip + first), buf + first, VEC_INSN_MAX - first) != 0)\n            return 0;", "            0)\n            return 0;\n        (void)VI->copyin((const void *)(unsigned long)(rip + first), buf + first, VEC_INSN_MAX - first);"),
    ("vec_segemu.c", "second chunk length", "buf + first, VEC_INSN_MAX - first) != 0)", "buf + first, VEC_INSN_MAX - first + 1) != 0)"),
    ("vec_segemu.c", "second chunk range check", "if (rip + VEC_INSN_MAX > LKL_VEC_TASK_SIZE ||", "if ("),
    ("vec_segemu.c", "decode failure accepted", "    if (r != 0)\n        return 0;\n\n    c.kind", "    c.kind"),
    ("vec_segemu.c", "kind not passed", "    c.segemu.kind = (u32)in.kind;", "    c.segemu.kind = 0;"),
    ("vec_segemu.c", "length not passed", "    c.segemu.len = in.len;", "    c.segemu.len = 0;"),
    ("vec_segemu.c", "far jmp ea not computed", "        c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len);\n        break;\n    case VSX_IRETQ:", "        break;\n    case VSX_IRETQ:"),
    ("vec_segemu.c", "ea uses the wrong rip", "c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len);\n            if (compat)", "c.segemu.ea = vsx_ea(&in.mem, gpr, rip + 1, in.len);\n            if (compat)"),
    ("vec_segemu.c", "ea uses the wrong length", "c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len);\n            if (compat)", "c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len - 1);\n            if (compat)"),
    ("vec_segemu.c", "register value not masked", "c.segemu.value = gpr[in.reg] & 0xffffu;", "c.segemu.value = gpr[in.reg];"),
    ("vec_segemu.c", "register value from the wrong register", "c.segemu.value = gpr[in.reg] & 0xffffu;", "c.segemu.value = gpr[0] & 0xffffu;"),
    ("vec_segemu.c", "memory flag not set", "            c.segemu.flags = LKL_SEGEMU_F_MEM;", "            c.segemu.flags = 0;"),
    ("vec_segemu.c", "memory form ea not computed", "            c.segemu.ea = vsx_ea(&in.mem, gpr, rip, in.len);\n            if (compat)", "            if (compat)"),
    ("vec_segemu.c", "operand kind swapped", "        if (in.op == VSX_OP_REG) {", "        if (in.op == VSX_OP_MEM) {"),
    ("vec_segemu.c", "gpr rcx/rdx swapped", "gpr[1] = c.regs.rcx; gpr[2] = c.regs.rdx;", "gpr[1] = c.regs.rdx; gpr[2] = c.regs.rcx;"),
    ("vec_segemu.c", "gpr rbx/rsp swapped", "gpr[3] = c.regs.rbx;\n    gpr[4] = c.regs.rsp;", "gpr[3] = c.regs.rsp;\n    gpr[4] = c.regs.rbx;"),
    ("vec_segemu.c", "gpr r13 wrong", "gpr[13] = c.regs.r13;", "gpr[13] = c.regs.r12;"),
    ("vec_segemu.c", "gpr r14 wrong", "gpr[14] = c.regs.r14;", "gpr[14] = c.regs.r15;"),
    ("vec_segemu.c", "thread-left result lost", "    return left ? 2 : 1;", "    return 1;"),
    ("vec_segemu.c", "decline result lost", "    if (left == 2)\n        return 0;", "    if (0)\n        return 0;"),
    ("vec_segemu.c", "unknown kind accepted", "    default:\n        return 0;\n    }\n    left", "    default:\n        break;\n    }\n    left"),
    # ---- vec_sig.c
    ("vec_sig.c", "any trap decoded", "if (c.kind == VC_FAULT && trapno == VEC_T_PROTFLT) {", "if (c.kind == VC_FAULT) {"),
    ("vec_sig.c", "segemu never tried", "if (c.kind == VC_FAULT && trapno == VEC_T_PROTFLT) {", "if (0) {"),
    ("vec_sig.c", "wrong trap number", "#define VEC_T_PROTFLT 9 ", "#define VEC_T_PROTFLT 13 "),
    ("vec_sig.c", "thread-left ignored", "            if (sr == 2)\n                return;", "            if (0)\n                return;"),
    ("vec_sig.c", "handled still reports the fault", "            if (sr == 1)\n                goto resumed;", "            if (0)\n                goto resumed;"),
    ("vec_sig.c", "decode before the locks are dropped", "    VI->mtx_unlock_flags_(vec_ps_lock(ps), 0, \"lkl\", 0);\n    VI->mtx_unlock_flags_(vec_proc_lock(proc), 0, \"lkl\", 0);\n    if (forward) {", "    if (forward) {"),
    ("vec_sig.c", "#GP keeps SIGBUS", "            c.signal = lkl_vec_signal_to_linux(BSD_SIGSEGV);\n            c.code = 0x80;", "            c.code = 0x80;"),
    ("vec_sig.c", "#GP code", "            c.signal = lkl_vec_signal_to_linux(BSD_SIGSEGV);\n            c.code = 0x80;\n            c.address = 0;", "            c.signal = lkl_vec_signal_to_linux(BSD_SIGSEGV);\n            c.code = 1;\n            c.address = 0;"),
    ("vec_sig.c", "#GP address kept", "            c.signal = lkl_vec_signal_to_linux(BSD_SIGSEGV);\n            c.code = 0x80;\n            c.address = 0;", "            c.signal = lkl_vec_signal_to_linux(BSD_SIGSEGV);\n            c.code = 0x80;"),
    ("vec_sig.c", "int3 code", "            c.code = 0x80;\n            c.address = 0;\n        }\n        if (trapno == VEC_T_PROTFLT) {", "            c.code = 1;\n            c.address = 0;\n        }\n        if (trapno == VEC_T_PROTFLT) {"),
    ("vec_sig.c", "int3 address kept", "            c.code = 0x80;\n            c.address = 0;\n        }\n        if (trapno == VEC_T_PROTFLT) {", "            c.code = 0x80;\n        }\n        if (trapno == VEC_T_PROTFLT) {"),
    ("vec_sig.c", "int3 not translated", "if (c.signal == BSD_SIGTRAP && trapno == VEC_T_BPTFLT) {", "if (0) {"),
    ("vec_sig.c", "every SIGTRAP translated as int3", "if (c.signal == BSD_SIGTRAP && trapno == VEC_T_BPTFLT) {", "if (c.signal == BSD_SIGTRAP) {"),
    ("vec_sig.c", "SIGSEGV for every trap", "        if (trapno == VEC_T_PROTFLT) {\n            /* #GP from user mode:", "        if (1) {\n            /* #GP from user mode:"),
    # ---- vec_dispatch.c
    ("vec_dispatch.c", "segemu entry not run", "    case VC_SEGEMU:\n        c->action = lkl_ext_user_segemu(task, &c->segemu, &c->regs);\n        break;", "    case VC_SEGEMU:\n        c->action = 0;\n        break;"),
    ("vec_dispatch.c", "decline not recognised", "if (action == LKL_EXT_USER_SEGEMU_DECLINED || action < 0) {", "if (0) {"),
    ("vec_dispatch.c", "negative result not a decline", "if (action == LKL_EXT_USER_SEGEMU_DECLINED || action < 0) {", "if (action == LKL_EXT_USER_SEGEMU_DECLINED) {"),
    ("vec_dispatch.c", "linux error not counted", "            if (action < 0)\n                VEC_STAT(ext_errors);\n", ""),
    ("vec_dispatch.c", "decline not counted", "            VEC_STAT(segemu_declined);\n            return 2;", "            return 2;"),
    ("vec_dispatch.c", "done not counted", "        if (action == 0)\n            VEC_STAT(segemu_done);", "        if (action == 0)\n            (void)0;"),
    ("vec_dispatch.c", "int80 not dispatched", "    if (TF64(tf, tf_cs) != VK->k_UCODESEL || vec_entry_is_int80(tf))\n        return vec_int80(td, kt, tf);", ""),
    ("vec_dispatch.c", "int80 number not masked to eax", "    u64 nr = TF64(tf, tf_rax) & 0xffffffffull;", "    u64 nr = TF64(tf, tf_rax);"),
    ("vec_dispatch.c", "int80 ABI tag missing", "    u64 priv = LKL_NR_IA32_TAG | nr;", "    u64 priv = nr;"),
    ("vec_dispatch.c", "int80 served not counted", "    VEC_STAT(int80_served);\n", ""),
    ("vec_dispatch.c", "int80 image rax not the private number", "    c.regs.rax = priv;                          /*", "    /*"),
    ("vec_dispatch.c", "int80 orig_rax", "lkl_vec_regs_from_tf(tf, TD_PCB(td), priv, &c.regs);\n    c.regs.rax = priv;", "lkl_vec_regs_from_tf(tf, TD_PCB(td), 0, &c.regs);\n    c.regs.rax = priv;"),
    ("vec_dispatch.c", "private numbers reachable by syscall", "    if (__builtin_expect(c.regs.rax >= LKL_NR_PRIVATE_BASE, 0))", "    if (0)"),
    ("vec_dispatch.c", "private base off by one", "c.regs.rax >= LKL_NR_PRIVATE_BASE, 0))", "c.regs.rax > LKL_NR_PRIVATE_BASE, 0))"),
    # ---- vec_syscall.c
    ("vec_syscall.c", "int80 shuffle not skipped", "    if (TF64(tf, tf_cs) == VK->k_UCODESEL && !vec_entry_is_int80(tf)) {", "    if (1) {"),
    ("vec_syscall.c", "syscall shuffle skipped", "    if (TF64(tf, tf_cs) == VK->k_UCODESEL && !vec_entry_is_int80(tf)) {", "    if (0) {"),
    ("vec_syscall.c", "no ia32 import still identifies", "    if (VI->ia32_syscall == NULL)\n        return 0;\n", ""),
    ("vec_syscall.c", "return address slot", "ra = *(const u8 *const *)((const u8 *)tf - 8);", "ra = *(const u8 *const *)((const u8 *)tf - 16);"),
    ("vec_syscall.c", "kernel base unchecked", "    if ((u64)(unsigned long)ra < LKL_VEC_KERNEL_BASE)\n        return 0;\n", ""),
    ("vec_syscall.c", "kernel base compare", "(u64)(unsigned long)ra < LKL_VEC_KERNEL_BASE", "(u64)(unsigned long)ra <= LKL_VEC_KERNEL_BASE"),
    ("vec_syscall.c", "call opcode unchecked", "    if (ra[-5] != 0xe8)\n        return 0;\n", ""),
    ("vec_syscall.c", "call opcode", "if (ra[-5] != 0xe8)", "if (ra[-5] != 0xe9)"),
    ("vec_syscall.c", "rel32 offset", "__builtin_memcpy(&rel, ra - 4, sizeof(rel));", "__builtin_memcpy(&rel, ra - 5, sizeof(rel));"),
    ("vec_syscall.c", "target compare", "== (u64)(unsigned long)VI->ia32_syscall;", "!= (u64)(unsigned long)VI->ia32_syscall;"),
    ("vec_syscall.c", "rel32 sign", "(u64)(long long)rel ==", "(u64)(unsigned int)rel =="),
]


EQUIV = {
    "usable task not required": "lkl_sv_sendsig already returns for a thread without a usable task before the hook runs (the same test)",
    "decode failure accepted": "after a decode failure in.kind is VSX_NONE and the switch's default arm returns 0: the explicit test is redundant",
    "unknown kind accepted": "vsx_decode returns 0 only with one of the three kinds, so the switch default is unreachable",
}


def main():
    res, surv = [], 0
    for fn, name, old, new in M:
        src = os.path.join(ROOT, "core", "vec", fn)
        base = open(src).read()
        if base.count(old) != 1:
            res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"}); surv += 1; continue
        with tempfile.TemporaryDirectory() as d:
            root = os.path.join(d, "r")
            shutil.copytree(os.path.join(ROOT, "core"), os.path.join(root, "core"))
            os.makedirs(os.path.join(root, "kernel", "arch", "lkl"))
            shutil.copytree(os.path.join(ROOT, "kernel", "arch", "lkl", "include"), os.path.join(root, "kernel", "arch", "lkl", "include"))
            open(os.path.join(root, "core", "vec", fn), "w").write(base.replace(old, new, 1))
            exe = os.path.join(d, "t")
            srcs = [os.path.join(root, "core", "vec", f) for f in sorted(os.listdir(os.path.join(root, "core", "vec"))) if f.startswith("vec_") and f.endswith(".c") and f != "vec_fast.c"]
            cmd = ["cc", "-std=gnu11", "-O1", "-w", "-DLKL_VEC_TEST", "-I" + os.path.join(root, "core/include"), "-I" + os.path.join(root, "core/host"),
                   "-I" + os.path.join(root, "core/vec"), "-I" + os.path.join(root, "core/dev"), "-I" + os.path.join(root, "core/vec/test"),
                   "-I" + os.path.join(root, "kernel/arch/lkl/include")] + srcs + [os.path.join(root, "core/dev/dev_errno.c"), os.path.join(root, "core/vec/test/vec_host.c"), "-lpthread", "-o", exe]
            b = subprocess.run(cmd, capture_output=True, text=True)
            if b.returncode != 0:
                res.append({"mutant": name, "status": "BUILD_FAILED", "stderr": b.stderr[-300:]}); surv += 1; continue
            try:
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                killed = r.returncode != 0
            except subprocess.TimeoutExpired:
                killed = True
            if killed:
                res.append({"mutant": name, "status": "killed"})
            elif name in EQUIV:
                res.append({"mutant": name, "status": "equivalent", "why": EQUIV[name]})
            else:
                res.append({"mutant": name, "status": "SURVIVED"}); surv += 1
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    json.dump({"mutants": res, "survivors": surv}, open(os.path.join(ROOT, "build", "core-vec-segemu-mutation.json"), "w"), indent=1)
    for r in res:
        print(r["status"], "-", r["mutant"])
    print("survivors:", surv)
    return 1 if surv else 0


if __name__ == "__main__":
    sys.exit(main())
