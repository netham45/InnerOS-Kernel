#!/usr/bin/env python3
"""Mutation check of kernel/arch/lkl/kernel/ident_gate.h against tests/core_vec_ident_host.c: every step of the protocol (open/close
bumps, the stamp, the odd/gen checks, want, the number table) is removed or weakened in turn; each mutant must be killed.  Exit 0 only
if all die.  Writes build/core-vec-ident-host/mutation.json."""
import json, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-ident-host")
HDR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel", "ident_gate.h")
sys.path.insert(0, os.path.join(ROOT, "tests"))
from core_vec_ident_host import cc_cmd  # noqa: E402

OPEN = "static inline void lkl_ident_gate_open(unsigned long long *gate)\n{\n\t__atomic_store_n(gate, *gate + 1, __ATOMIC_SEQ_CST);\n}"
CLOSE = "static inline void lkl_ident_gate_close(unsigned long long *gate)\n{\n\t__atomic_store_n(gate, *gate + 1, __ATOMIC_SEQ_CST);\n}"
M = [
    ("open does not bump the gate", OPEN, "static inline void lkl_ident_gate_open(unsigned long long *gate)\n{\n\t(void)gate;\n}"),
    ("close does not bump the gate", CLOSE, "static inline void lkl_ident_gate_close(unsigned long long *gate)\n{\n\t(void)gate;\n}"),
    ("open bumps by 2 (stays even: never BUSY, snapshots of the previous gen stay equal-parity)", "static inline void lkl_ident_gate_open(unsigned long long *gate)\n{\n\t__atomic_store_n(gate, *gate + 1,", "static inline void lkl_ident_gate_open(unsigned long long *gate)\n{\n\t__atomic_store_n(gate, *gate + 2,"),
    ("close bumps by 2 (the stamp is then wrong)", "static inline void lkl_ident_gate_close(unsigned long long *gate)\n{\n\t__atomic_store_n(gate, *gate + 1,", "static inline void lkl_ident_gate_close(unsigned long long *gate)\n{\n\t__atomic_store_n(gate, *gate + 2,"),
    ("stamp is the current (odd) value", "\treturn *gate + 1;\n}\n\nstatic inline void lkl_ident_publish", "\treturn *gate;\n}\n\nstatic inline void lkl_ident_publish"),
    ("stamp is two ahead", "\treturn *gate + 1;\n}\n\nstatic inline void lkl_ident_publish", "\treturn *gate + 2;\n}\n\nstatic inline void lkl_ident_publish"),
    ("odd gate not refused", "\tif (g & 1) {\n\t\t__atomic_store_n(&s->want, 1, __ATOMIC_RELAXED);\n\t\treturn LKL_IDENT_BUSY;\n\t}\n", ""),
    ("gen mismatch not refused", "\tif (__atomic_load_n(&s->gen, __ATOMIC_ACQUIRE) != g) {", "\tif (0) {"),
    ("gen compared to the wrong value", "\tif (__atomic_load_n(&s->gen, __ATOMIC_ACQUIRE) != g) {", "\tif (__atomic_load_n(&s->gen, __ATOMIC_ACQUIRE) + 2 < g) {"),
    ("BUSY does not ask for a snapshot", "\tif (g & 1) {\n\t\t__atomic_store_n(&s->want, 1, __ATOMIC_RELAXED);", "\tif (g & 1) {"),
    ("STALE does not ask for a snapshot", "\t\t__atomic_store_n(&s->want, 1, __ATOMIC_RELAXED);\n\t\treturn LKL_IDENT_STALE;", "\t\treturn LKL_IDENT_STALE;"),
    ("publish does not clear want", "\t__atomic_store_n(&s->want, 0, __ATOMIC_RELAXED);\n", ""),
    ("publish skips a value", "\tfor (i = 0; i < LKL_IDENT_N; i++)\n\t\ts->v[i] = v[i];", "\tfor (i = 0; i < LKL_IDENT_N - 1; i++)\n\t\ts->v[i] = v[i];"),
    ("publish never sets the gen", "\t__atomic_store_n(&s->gen, stamp, __ATOMIC_RELEASE);\n", ""),
    ("read returns the wrong slot", "\t*val = s->v[idx];", "\t*val = s->v[(idx + 1) % LKL_IDENT_N];"),
    ("geteuid and getegid swapped", "\tcase 107: return 4;\t/* geteuid */\n\tcase 104: return 5;\t/* getgid */\n\tcase 108: return 6;\t/* getegid */", "\tcase 107: return 6;\t/* geteuid */\n\tcase 104: return 5;\t/* getgid */\n\tcase 108: return 4;\t/* getegid */"),
    ("an extra number served", "\tcase 108: return 6;\t/* getegid */", "\tcase 108: return 6;\t/* getegid */\n\tcase 121: return 0;"),
    ("a number dropped", "\tcase 110: return 2;\t/* getppid: real_parent TGID in the caller's pid namespace (0 is valid) */\n", ""),
    ("reverse map wrong", "{ 39, 186, 110, 102, 107, 104, 108 }", "{ 39, 186, 110, 102, 104, 107, 108 }"),
    ("gate starts at 0 (a zeroed snapshot matches)", "#define LKL_IDENT_GATE_INIT 2ull", "#define LKL_IDENT_GATE_INIT 0ull"),
]


def main():
    base = open(HDR).read()
    res, surv = [], 0
    for name, old, new in M:
        if base.count(old) != 1:
            res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"}); surv += 1; continue
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "ident_gate.h"), "w").write(base.replace(old, new, 1))
            exe = os.path.join(d, "t")
            b = subprocess.run(cc_cmd(hdr_dir=d, extra=["-w"]) + ["-o", exe], capture_output=True, text=True)
            if b.returncode != 0:
                res.append({"mutant": name, "status": "BUILD_FAILED", "stderr": b.stderr[-300:]}); surv += 1; continue
            try:
                r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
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
