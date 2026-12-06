#!/usr/bin/env python3
"""Mutation check of kernel/arch/lkl/kernel/wine_patch.h against tests/core_wine_patch_host.c.  Exit 0 only if every mutant dies.
Writes build/core-wine-patch-host/mutation.json."""
import json, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-wine-patch-host")
HDR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel", "wine_patch.h")
sys.path.insert(0, os.path.join(ROOT, "tests"))
from core_wine_patch_host import cc_cmd  # noqa: E402

M = [
    ("fs insn opcode", "if (b[13] != 0x8e ||", "if (b[13] != 0x8c ||"),
    ("fs insn dx only", "(b[14] != 0xe2 && b[14] != 0xe0)", "(b[14] != 0xe2)"),
    ("fs insn any modrm", "(b[14] != 0xe2 && b[14] != 0xe0)", "0"),
    ("fs reg mapping", "reg = b[14] == 0xe2 ? 2u : 0u;", "reg = b[14] == 0xe2 ? 0u : 2u;"),
    ("fs prefix 66 unchecked", "if (b[0] != 0x66 || b[1] != 0x41", "if (b[1] != 0x41"),
    ("fs rex unchecked", "b[1] != 0x41 || b[2] != 0x8b", "b[2] != 0x8b"),
    ("fs load opcode unchecked", "b[2] != 0x8b || b[3]", "b[3]"),
    ("fs load modrm unchecked", " || b[3] != (0x85u | (reg << 3)) ||", " ||"),
    ("fs test prefix unchecked", "b[8] != 0x66 || b[9] != 0x85", "b[9] != 0x85"),
    ("fs test opcode unchecked", "b[9] != 0x85 || b[10]", "b[10]"),
    ("fs test modrm unchecked", " || b[10] != (0xc0u | (reg << 3) | reg)", ""),
    ("fs jz unchecked", " || b[11] != 0x74 || b[12] != 0x02", ""),
    ("fs jz distance unchecked", " || b[12] != 0x02", ""),
    ("fs disp high byte lost", " | ((unsigned long)b[7] << 24)", ""),
    ("fs disp low bound", "d < LKL_WP_TEB_DATA_LO ||", "0 ||"),
    ("fs disp high bound", "d >= LKL_WP_TEB_DATA_HI ||", "0 ||"),
    ("fs disp alignment", " || (d & 3u))", ")"),
    ("teb range low", "#define LKL_WP_TEB_DATA_LO\t0x2f0u", "#define LKL_WP_TEB_DATA_LO\t0x2ecu"),
    ("teb range high", "#define LKL_WP_TEB_DATA_HI\t0x7d8u", "#define LKL_WP_TEB_DATA_HI\t0x7dcu"),
    ("cs head byte", "0x41, 0x8b, 0x95, 0xbc, 0x00, 0x00, 0x00,\t/* movl 0xbc(%r13),%edx */", "0x41, 0x8b, 0x95, 0xbd, 0x00, 0x00, 0x00,\t/* movl 0xbc(%r13),%edx */"),
    ("cs head length short", "for (i = 0; i < sizeof(head); i++)", "for (i = 1; i < sizeof(head); i++)"),
    ("cs xchg rex.wr only", " || (b[28] == 0x49 && b[29] == 0x87 && b[30] == 0xe6)", ""),
    ("cs xchg rex.wb only", "(b[28] == 0x4c && b[29] == 0x87 && b[30] == 0xf4) || ", ""),
    ("cs xchg modrm unchecked", "b[29] == 0x87 && b[30] == 0xf4)", "b[29] == 0x87)"),
    ("cs ljmp unchecked", "return b[31] == 0x41 && b[32] == 0xff && b[33] == 0x2e;", "return 1;"),
    ("cs ljmp modrm unchecked", " && b[33] == 0x2e;", ";"),
    ("cs replacement opcode", "out[0] = 0xba;", "out[0] = 0xbb;"),
    ("cs replacement high byte", "out[2] = (unsigned char)(sel >> 8);", "out[2] = 0;"),
    ("cs replacement nop", "out[6] = 0x90;", "out[6] = 0x91;"),
    ("cs original byte", "{ 0x41, 0x8b, 0x95, 0xbc, 0x00, 0x00, 0x00 }", "{ 0x41, 0x8b, 0x95, 0xb8, 0x00, 0x00, 0x00 }"),
    ("cs load offset", "#define LKL_WP_CS_LOAD_OFF\t21u", "#define LKL_WP_CS_LOAD_OFF\t24u"),
    ("cs before", "#define LKL_WP_CS_BEFORE\t31u", "#define LKL_WP_CS_BEFORE\t30u"),
    ("fs before", "#define LKL_WP_FS_BEFORE\t13u", "#define LKL_WP_FS_BEFORE\t12u"),
]


def main():
    base = open(HDR).read()
    res, surv = [], 0
    for name, old, new in M:
        if base.count(old) != 1:
            res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"}); surv += 1; continue
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "wine_patch.h"), "w").write(base.replace(old, new, 1))
            exe = os.path.join(d, "t")
            b = subprocess.run(cc_cmd(hdr_dir=d, extra=["-w"]) + ["-o", exe], capture_output=True, text=True)
            if b.returncode != 0:
                res.append({"mutant": name, "status": "BUILD_FAILED", "stderr": b.stderr[-300:]}); surv += 1; continue
            try:
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                killed = r.returncode != 0
            except subprocess.TimeoutExpired:
                killed = True
            res.append({"mutant": name, "status": "killed" if killed else "SURVIVED"})
            surv += 0 if killed else 1
    os.makedirs(OUT, exist_ok=True)
    json.dump({"mutants": res, "survivors": surv}, open(os.path.join(OUT, "mutation.json"), "w"), indent=1)
    for r in res:
        print(r["status"], "-", r["mutant"])
    print("survivors:", surv)
    return 1 if surv else 0


if __name__ == "__main__":
    sys.exit(main())
