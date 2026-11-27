#!/usr/bin/env python3
"""Mutation gate for vec_segemu_decode.h; isolated headers, never edits source.
Runs the full host vector suite for each compiling mutant; writes
build/core-vec-segemu-decode-mutation.json. Compilation failures are NOT kills.
"""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from core_vec_segemu_decode_host import HEADER, OUT, ROOT, cc_cmd, prepare

# Each replacement must identify exactly one location, unless generated below
# as an individually numbered site. Deliberately include decode and EA faults.
CHANGES = [
    ("zero output", "*out = v;\n    /*", "out->kind = VSX_NONE;\n    /*"),
    ("66 recognition", "c == 0x66", "c == 0x68"),
    ("prefix order", "p66 || have_rex", "p66"),
    ("duplicate 66", "p66 || have_rex", "have_rex"),
    ("66 state", "p66 = 1;", "p66 = 0;"),
    ("REX lower bound", "c >= 0x40", "c > 0x40"),
    ("REX upper bound", "c <= 0x4f", "c < 0x4f"),
    ("duplicate REX", "if (have_rex) return -VSX_E_PREFIX;", "if (0) return -VSX_E_PREFIX;"),
    ("REX state", "have_rex = 1;", "have_rex = 0;"),
    ("REX extraction", "rex = c;", "rex = c ^ 1;"),
    ("iret opcode", "c == 0xcf", "c == 0xce"),
    ("iret 66", "if (p66) return -VSX_E_PREFIX;", "if (0) return -VSX_E_PREFIX;"),
    ("iret one byte", "if (avail < 2) return -VSX_E_TRUNC;", "if (0) return -VSX_E_TRUNC;"),
    ("iret W", "if (!(rex & 8))", "if (0)"),
    ("iret exact REX", "if (rex != 0x48)", "if (0)"),
    ("iret kind", "v.kind = VSX_IRETQ;", "v.kind = VSX_MOV_FS;"),
    ("unknown opcode", "c != 0xff && c != 0x8e", "c != 0xff && c != 0x8e && c != 0x8c"),
    ("far 66", "p66 || (rex & 4)", "(rex & 4)"),
    ("far REX.R", "p66 || (rex & 4)", "p66"),
    ("far REX.W", "if (rex & 8)", "if (0)"),
    ("far kind", "v.kind = VSX_FARJMP32;", "v.kind = VSX_MOV_FS;"),
    ("mov kind", "else v.kind = VSX_MOV_FS;", "else v.kind = VSX_FARJMP32;"),
    ("mod extraction", "mod = field >> 6", "mod = field >> 5"),
    ("rm extraction", "rm = field & 7", "rm = (field >> 3) & 7"),
    ("reg field shift", "((field >> 3) & 7)", "((field >> 2) & 7)"),
    ("reg field mask", "((field >> 3) & 7)", "((field >> 3) & 3)"),
    ("far group", "5u : 4u", "4u : 4u"),
    ("mov group", "5u : 4u", "5u : 5u"),
    ("mov REX.R", "(c == 0x8e && (rex & 4))", "(c == 0x8e && 0)"),
    ("far register form", "(c == 0xff && mod == 3)", "(c == 0xff && 0)"),
    ("register vs memory", "if (mod == 3)", "if (mod == 2)"),
    ("register op", "v.op = VSX_OP_REG;", "v.op = VSX_OP_MEM;"),
    ("register REX.B", "rm | ((rex & 1) << 3)", "rm | ((rex & 2) << 2)"),
    ("memory op", "v.op = VSX_OP_MEM;", "v.op = VSX_OP_REG;"),
    ("absent base", "v.mem.base = -1;", "v.mem.base = 0;"),
    ("absent index", "v.mem.index = -1;", "v.mem.index = 0;"),
    ("default scale", "v.mem.scale = 1;", "v.mem.scale = 2;"),
    ("SIB dispatch", "if (rm == 4)", "if (rm == 3)"),
    ("SIB index shift", "idx = (sib >> 3) & 7", "idx = (sib >> 2) & 7"),
    ("SIB base extraction", "base = sib & 7", "base = (sib >> 3) & 7"),
    ("SIB scale", "1u << (sib >> 6)", "1u << (sib >> 5)"),
    ("SIB no-index", "idx != 4 || (rex & 2)", "idx != 4"),
    ("SIB REX.X", "((rex & 2) << 2)", "((rex & 1) << 3)"),
    ("SIB no-base", "mod == 0 && base == 5", "mod == 0 && base == 4"),
    ("SIB base REX.B", "base | ((rex & 1) << 3)", "base | ((rex & 2) << 2)"),
    ("RIP dispatch", "mod == 0 && rm == 5", "mod == 0 && rm == 6"),
    ("RIP flag", "v.mem.rip_rel = 1", "v.mem.rip_rel = 0"),
    ("base REX.B", "rm | ((rex & 1) << 3)", "rm"),
    ("disp8 width", "if (mod == 1) count = 1;", "if (mod == 1) count = 4;"),
    ("disp32 width", "if (mod == 2) count = 4;", "if (mod == 2) count = 1;"),
    ("displacement truncation", "count > avail - n", "count > avail"),
    ("displacement equality", "count > avail - n", "count >= avail - n"),
    ("displacement endian", "<< (8 * i)", "<< (8 * (count - 1 - i))"),
    ("displacement OR", "d |= (vsx_u64)", "d = (vsx_u64)"),
    ("displacement sign", "(long long)(d & ((vsx_u64)1 << (8 * count - 1)))", "0"),
    ("EA disp", "vsx_u64 a = (vsx_u64)m->disp;", "vsx_u64 a = 0;"),
    ("EA RIP instruction length", "rip_of_this_insn + len + a", "rip_of_this_insn + a + 0 * len"),
    ("EA RIP sign", "rip_of_this_insn + len + a", "rip_of_this_insn + len - a"),
    ("EA RIP branch", "if (m->rip_rel)", "if (!m->rip_rel)"),
    ("EA base zero", "m->base >= 0", "m->base > 0"),
    ("EA index zero", "m->index >= 0", "m->index > 0"),
    ("EA base index swap", "gpr[m->base]", "gpr[m->index >= 0 ? m->index : 0]"),
    ("EA index base swap", "gpr[m->index]", "gpr[m->base >= 0 ? m->base : 0]"),
    ("EA scale", "gpr[m->index] * m->scale", "gpr[m->index] + m->scale"),
    ("EA base arithmetic", "a += gpr[m->base]", "a -= gpr[m->base]"),
    ("EA index arithmetic", "a += gpr[m->index]", "a -= gpr[m->index]"),
]


def mutants(base):
    # Ambiguous patterns intentionally become separate per-location mutants.
    for name, old, new in CHANGES:
        positions = [match.start() for match in re.finditer(re.escape(old), base)]
        if not positions:
            raise AssertionError("mutation pattern missing: " + name)
        for number, pos in enumerate(positions):
            yield name + (" site %d" % number if len(positions) > 1 else ""), base[:pos] + new + base[pos + len(old):]
    # Drop every individual forbidden-prefix rejection alternative.
    for literal in ("0x67", "0x26", "0x2e", "0x36", "0x3e", "0x64", "0x65", "0xf0", "0xf2", "0xf3"):
        old = "c == " + literal
        assert base.count(old) == 1
        yield "allow prefix " + literal, base.replace(old, "0", 1)
    # Every error return and every length publication is independently mutated.
    for number, match in enumerate(re.finditer(r"return -VSX_E_[A-Z]+;", base)):
        old = match.group()
        new = "return -VSX_E_FORM;" if old != "return -VSX_E_FORM;" else "return -VSX_E_OPCODE;"
        yield "error class site %d" % number, base[:match.start()] + new + base[match.end():]
    for number, match in enumerate(re.finditer(r"v.len = n;", base)):
        yield "length site %d" % number, base[:match.start()] + "v.len = n + 1;" + base[match.end():]


def main():
    start = time.monotonic()
    vector_path, _ = prepare()
    base = (HEADER / "vec_segemu_decode.h").read_text()
    results = []
    for name, source in mutants(base):
        with tempfile.TemporaryDirectory(prefix="vsx-mutant-") as directory:
            (Path(directory) / "vec_segemu_decode.h").write_text(source)
            exe = Path(directory) / "test"
            build = subprocess.run(cc_cmd(directory) + ["-o", str(exe)], capture_output=True, text=True)
            if build.returncode:
                result = dict(mutant=name, status="BUILD_FAILED", build_exit=build.returncode, stderr=build.stderr[-1500:])
            else:
                try:
                    run = subprocess.run([str(exe), str(vector_path)], capture_output=True, text=True, timeout=60)
                    result = dict(mutant=name, status="KILLED" if run.returncode else "SURVIVED", exit=run.returncode, evidence=run.stderr[-1000:])
                except subprocess.TimeoutExpired:
                    result = dict(mutant=name, status="KILLED", evidence="60 second timeout")
            results.append(result)
            print(result["status"], name, flush=True)
    survivors = sum(r["status"] != "KILLED" for r in results)
    report = dict(mutants=results, total=len(results), survivors=survivors, equivalent=[], seconds=round(time.monotonic() - start, 2))
    (ROOT / "build/core-vec-segemu-decode-mutation.json").write_text(json.dumps(report, indent=2))
    print(json.dumps({k: v for k, v in report.items() if k != "mutants"}))
    return int(survivors != 0)


if __name__ == "__main__":
    sys.exit(main())
