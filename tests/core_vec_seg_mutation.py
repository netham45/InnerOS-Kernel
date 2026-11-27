#!/usr/bin/env python3
"""Mutation check of segment selector mapping and ia32 entry routing against core/vec/test/vec_host.c.
Every mutant must make the host test fail.  Exit 0 only if all die.  Writes build/core-vec-seg-mutation.json."""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
M = [
    ("vec_regs.c", "fs to Linux: standard selector shown", "return sel == (u16)std ? 0 : sel;", "return sel;"),
    ("vec_regs.c", "fs to Linux: everything hidden", "return sel == (u16)std ? 0 : sel;", "return 0;"),
    ("vec_regs.c", "fs image not read", "    o->fs = vec_sel_to_linux(FLD16(tf, VK->trapframe_tf_fs), VK->k_UFSSEL);\n", "    o->fs = 0;\n"),
    ("vec_regs.c", "gs image not read", "    o->gs = vec_sel_to_linux(FLD16(tf, VK->trapframe_tf_gs), VK->k_UGSSEL);\n", "    o->gs = 0;\n"),
    ("vec_regs.c", "cs accepts any value", "if (in->cs == VK->k_UCODESEL || (in->cs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->cs)))", "if (1)"),
    ("vec_regs.c", "cs: native selector refused", "if (in->cs == VK->k_UCODESEL || (in->cs <= 0xffff", "if ((in->cs <= 0xffff"),
    ("vec_regs.c", "cs: LDT selector refused", "if (in->cs == VK->k_UCODESEL || (in->cs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->cs)))", "if (in->cs == VK->k_UCODESEL)"),
    ("vec_regs.c", "cs: upper bits unchecked", "(in->cs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->cs))", "LKL_VEC_SEL_IS_LDT((u32)in->cs)"),
    ("vec_regs.c", "ss accepts any value", "if (in->ss == VK->k_UDATASEL || (in->ss <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->ss)))", "if (1)"),
    ("vec_regs.c", "ss: native selector refused", "if (in->ss == VK->k_UDATASEL || (in->ss <= 0xffff", "if ((in->ss <= 0xffff"),
    ("vec_regs.c", "cs/ss never written", "            TF64(tf, tf_cs) = in->cs;\n", "            (void)0;\n"),
    ("vec_regs.c", "ss never written", "            TF64(tf, tf_ss) = in->ss;\n", "            (void)0;\n"),
    ("vec_regs.c", "cs refusal not counted", "        else\n            VEC_STAT(sel_rejects);\n    }\n    if (in->ss", "        else\n            (void)0;\n    }\n    if (in->ss"),
    ("vec_regs.c", "fs: base-driven not restored", "    else if (in->fs == 0 || in->fs == VK->k_UFSSEL)\n        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;", "    else if (in->fs == 0 || in->fs == VK->k_UFSSEL)\n        (void)0;"),
    ("vec_regs.c", "ia32 null fs advertises native TLS", "    if (ia32_process && in->fs == 0)\n        FLD16(tf, VK->trapframe_tf_fs) = 0;", "    if (ia32_process && in->fs == 0)\n        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;"),
    ("vec_regs.c", "native and WoW64 fs incorrectly nulled", "    if (ia32_process && in->fs == 0)", "    if (in->fs == 0)"),
    ("vec_regs.c", "fs: LDT selector not written", "        FLD16(tf, VK->trapframe_tf_fs) = (u16)in->fs;", "        (void)0;"),
    ("vec_regs.c", "fs: junk selector accepted", "    else if (in->fs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->fs))", "    else if (in->fs <= 0xffff)"),
    ("vec_regs.c", "gs: junk selector accepted", "    else if (in->gs <= 0xffff && LKL_VEC_SEL_IS_LDT((u32)in->gs))", "    else if (in->gs <= 0xffff)"),
    ("vec_regs.c", "gs: LDT selector not written", "        FLD16(tf, VK->trapframe_tf_gs) = (u16)in->gs;", "        (void)0;"),
    ("vec_regs.c", "fs refusal falls to null", "        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;\n        VEC_STAT(sel_rejects);", "        FLD16(tf, VK->trapframe_tf_fs) = 0;\n        VEC_STAT(sel_rejects);"),
    ("vec_regs.c", "fs refusal not counted", "        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;\n        VEC_STAT(sel_rejects);", "        FLD16(tf, VK->trapframe_tf_fs) = (u16)VK->k_UFSSEL;"),
    ("vec_regs.c", "selector refusal is an error", "        else\n            VEC_STAT(sel_rejects);\n    }\n    if (in->ss != TF64(tf, tf_ss)) {", "        else {\n            rejected++;\n            VEC_STAT(sel_rejects);\n        }\n    }\n    if (in->ss != TF64(tf, tf_ss)) {"),
    ("vec_dispatch.c", "registry hash uses 12 bits", ">> (64 - KT_BITS)) & (KT_SLOTS - 1u);", ">> 52) & (KT_SLOTS - 1u);"),
    ("vec_dispatch.c", "registry probes 16", "#define KT_PROBES 128u", "#define KT_PROBES 16u"),
    ("vec_regs.c", "ldt size ignored", "    u32 n = VK->k_LDT_MAX;\n", "    u32 n = 0;\n"),
    ("vec_regs.c", "ldt size unknown not defaulted", "    if (n == 0)\n        return LKL_VEC_LDT_DEFAULT;", "    if (n == 0)\n        return 4;"),
    ("vec_regs.c", "ldt size no upper clamp", "return n < 4 ? 4 : n > 8192 ? 8192 : n;", "return n < 4 ? 4 : n;"),
    ("vec_regs.c", "ldt size no lower clamp", "return n < 4 ? 4 : n > 8192 ? 8192 : n;", "return n > 8192 ? 8192 : n;"),
    ("vec_regs.c", "ldt size upper clamp value", "n > 8192 ? 8192 : n;", "n > 8192 ? 4096 : n;"),
    ("vec_dispatch.c", "compat entry routed as x64", "TF64(tf, tf_cs) != VK->k_UCODESEL || vec_entry_is_int80(tf)", "vec_entry_is_int80(tf)"),
    ("vec_dispatch.c", "compat entry not counted", "        VEC_STAT(compat_syscalls);\n", ""),
]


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
            res.append({"mutant": name, "status": "killed" if killed else "SURVIVED"})
            surv += 0 if killed else 1
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    json.dump({"mutants": res, "survivors": surv}, open(os.path.join(ROOT, "build", "core-vec-seg-mutation.json"), "w"), indent=1)
    for r in res:
        print(r["status"], "-", r["mutant"])
    print("survivors:", surv)
    return 1 if surv else 0


if __name__ == "__main__":
    sys.exit(main())
