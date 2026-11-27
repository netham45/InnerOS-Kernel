#!/usr/bin/env python3
"""Mutation check of kernel/arch/lkl/kernel/ldt_desc.h against tests/core_vec_ldt_host.c.  Exit 0 only if every mutant dies.
Writes build/core-vec-ldt-host/mutation.json."""
import json, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-ldt-host")
HDR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel", "ldt_desc.h")
sys.path.insert(0, os.path.join(ROOT, "tests"))
from core_vec_ldt_host import cc_cmd  # noqa: E402

M = [
    ("default entries", "#define LKL_LDT_DEFAULT_ENTRIES\t512u", "#define LKL_LDT_DEFAULT_ENTRIES\t1024u"),
    ("max entries", "#define LKL_LDT_MAX_ENTRIES\t8192u", "#define LKL_LDT_MAX_ENTRIES\t16384u"),
    ("min entries", "#define LKL_LDT_MIN_ENTRIES\t4u", "#define LKL_LDT_MIN_ENTRIES\t1u"),
    ("clamp zero", "\tif (!v)\n\t\treturn LKL_LDT_DEFAULT_ENTRIES;", "\tif (!v)\n\t\treturn LKL_LDT_MIN_ENTRIES;"),
    ("clamp no upper", " : v > LKL_LDT_MAX_ENTRIES ? LKL_LDT_MAX_ENTRIES : v;", " : v;"),
    ("clamp no lower", "return v < LKL_LDT_MIN_ENTRIES ? LKL_LDT_MIN_ENTRIES : v >", "return v >"),
    ("entry range not checked", "\tif (ud->entry_number >= LKL_LDT_USER_ENTRIES)\n\t\treturn LKL_LDT_EINVAL;\n", ""),
    ("tls last", "#define LKL_LDT_ALIAS_TLS_LAST\t(lkl_ldt_entries - 2u)", "#define LKL_LDT_ALIAS_TLS_LAST\t(lkl_ldt_entries - 1u)"),
    ("guest entries stop before the code alias", "#define LKL_LDT_USER_ENTRIES\t(lkl_ldt_entries - 1u)", "#define LKL_LDT_USER_ENTRIES\tlkl_ldt_entries"),
    ("guest entries capped at 64", "#define LKL_LDT_USER_ENTRIES\t(lkl_ldt_entries - 1u)", "#define LKL_LDT_USER_ENTRIES\t(lkl_ldt_entries < 128u ? lkl_ldt_entries - 1u : 64u)"),
    ("tls entry min", "#define LKL_TLS_ENTRY_MIN\t12u", "#define LKL_TLS_ENTRY_MIN\t11u"),
    ("tls entries count", "#define LKL_TLS_ENTRIES\t\t3u", "#define LKL_TLS_ENTRIES\t\t4u"),
    ("tls -1 refused", "ud->entry_number != 0xffffffffu && (", "(" ),
    ("tls empty not reported", "*empty = lkl_ldt_user_desc_empty(ud) || (ud->base_addr == 0", "*empty = 0 || (ud->base_addr == 0"),
    ("tls zero form not clearing", " || (ud->base_addr == 0 && ud->limit == 0 && (ud->flags & ~(1u << 7)) == 0);", ";"),
    ("tls zero form ignores flags", "(ud->flags & ~(1u << 7)) == 0);", "1);"),
    ("tls 16-bit accepted", "if (!(ud->flags & LKL_UD_SEG32) || LKL_UD_CONTENTS(ud->flags) > 1", "if (0 || LKL_UD_CONTENTS(ud->flags) > 1"),
    ("tls code descriptor accepted", "LKL_UD_CONTENTS(ud->flags) > 1 || (ud->flags & LKL_UD_NOTPRES))", "LKL_UD_CONTENTS(ud->flags) > 2 || (ud->flags & LKL_UD_NOTPRES))"),
    ("tls not-present accepted", "LKL_UD_CONTENTS(ud->flags) > 1 || (ud->flags & LKL_UD_NOTPRES))", "LKL_UD_CONTENTS(ud->flags) > 1 || 0)"),
    ("tls slot of selector off", "sel >= LKL_LINUX_SEL_TLS0 && sel < LKL_LINUX_SEL_TLS0 + 8u * LKL_TLS_ENTRIES", "sel >= LKL_LINUX_SEL_TLS0 && sel <= LKL_LINUX_SEL_TLS0 + 8u * LKL_TLS_ENTRIES"),
    ("tls selector RPL ignored", "&& (sel & 7u) == 3u ? (int)", "? (int)"),
    ("tls flat ignores granularity", "(d >> 54 & 1u) && (d >> 55 & 1u)", "(d >> 54 & 1u)"),
    ("tls flat ignores D bit", "(d >> 54 & 1u) && (d >> 55 & 1u)", "(d >> 55 & 1u)"),
    ("tls flat ignores limit", "(d & 0xffffu) == 0xffffu && ((d >> 48) & 0xfu) == 0xfu", "1"),
    ("tls flat accepts read-only", "((d >> 40) & 0xeu) == 0x2u", "((d >> 40) & 0xcu) == 0x0u"),
    ("tls flat accepts expand-down", "((d >> 40) & 0xeu) == 0x2u", "((d >> 40) & 0xau) == 0x2u"),
    ("tls unfill base high byte", "(((d >> 56) & 0xffu) << 24)", "0"),
    ("tls unfill limit high nibble", "(((d >> 48) & 0xfu) << 16)", "0"),
    ("tls unfill present inverted", "(((d >> 47) & 1u) ? 0 : LKL_UD_NOTPRES)", "(((d >> 47) & 1u) ? LKL_UD_NOTPRES : 0)"),
    ("tls unfill read-only inverted", "((((type >> 1) & 1u) ^ 1u) << 3)", "(((type >> 1) & 1u) << 3)"),
    ("native selectors", "#define LKL_NATIVE_UGSSEL\t0x1bu", "#define LKL_NATIVE_UGSSEL\t0x13u"),
    ("tls upper bound off by one", "ud->entry_number >= LKL_TLS_ENTRY_MIN + LKL_TLS_ENTRIES))", "ud->entry_number > LKL_TLS_ENTRY_MIN + LKL_TLS_ENTRIES))"),
    ("iret flags mask", "#define LKL_IRET_FLAGS_USER\t0x00040dd5ULL", "#define LKL_IRET_FLAGS_USER\t0x00044dd5ULL"),
    ("iret flags mask narrower", "#define LKL_IRET_FLAGS_USER\t0x00040dd5ULL", "#define LKL_IRET_FLAGS_USER\t0x00000dd5ULL"),
    ("iret flags old bits dropped", "return (old & ~LKL_IRET_FLAGS_USER) | (popped", "return (popped"),
    ("iret flags popped unmasked", "| (popped & LKL_IRET_FLAGS_USER) | 2ULL;", "| popped | 2ULL;"),
    ("iret flags bit 1", "| (popped & LKL_IRET_FLAGS_USER) | 2ULL;", "| (popped & LKL_IRET_FLAGS_USER);"),
    ("iret flags old unmasked", "(old & ~LKL_IRET_FLAGS_USER)", "(old & ~0ULL)"),
    ("cs32 alias descriptor type", "0x00cffb000000ffffULL", "0x00cff3000000ffffULL"),
    ("cs32 alias index", "#define LKL_LDT_ALIAS_CS32\t(lkl_ldt_entries - 1u)", "#define LKL_LDT_ALIAS_CS32\t(lkl_ldt_entries - 2u)"),
    ("linux cs32 selector", "#define LKL_LINUX_SEL_CS32\t0x23u", "#define LKL_LINUX_SEL_CS32\t0x2bu"),
    ("linux tls selector", "#define LKL_LINUX_SEL_TLS0\t0x63u", "#define LKL_LINUX_SEL_TLS0\t0x6bu"),
    ("contents 3 allowed when present", "\t\tif (!(ud->flags & LKL_UD_NOTPRES))\n\t\t\treturn LKL_LDT_EINVAL;\n", ""),
    ("contents 3 allowed in oldmode", "\t\tif (oldmode)\n\t\t\treturn LKL_LDT_EINVAL;\n\t\tif (!(ud", "\t\tif (!(ud"),
    ("16-bit segments allowed", "\tif (!(ud->flags & LKL_UD_SEG32))\n\t\treturn LKL_LDT_EINVAL;\t/* no 16-bit segments */\n", ""),
    ("empty test ignores not-present", "(1u << 3 | LKL_UD_NOTPRES)", "(1u << 3)"),
    ("empty test ignores base", "return ud->base_addr == 0 && ud->limit == 0 && (ud->flags &", "return ud->limit == 0 && (ud->flags &"),
    ("empty test does not mask lm", "(ud->flags & ~(1u << 7)) == (1u << 3 | LKL_UD_NOTPRES)", "ud->flags == (1u << 3 | LKL_UD_NOTPRES)"),
    ("oldmode clear dropped (check)", "(oldmode && !ud->base_addr && !ud->limit) || lkl_ldt_user_desc_empty(ud))\n\t\treturn LKL_LDT_OK;", "lkl_ldt_user_desc_empty(ud))\n\t\treturn LKL_LDT_OK;"),
    ("accessed bit not set", "\ttype |= 1u;\t\t\t\t/* accessed, so the page can stay read-only */\n", ""),
    ("read_exec_only inverted", "type = (LKL_UD_RO(ud->flags) ^ 1u) << 1;", "type = LKL_UD_RO(ud->flags) << 1;"),
    ("contents misplaced", "type |= LKL_UD_CONTENTS(ud->flags) << 2;", "type |= LKL_UD_CONTENTS(ud->flags) << 1;"),
    ("DPL not 3", "d |= 3ull << 45;\t\t\t/* DPL 3 */", "d |= 0ull << 45;"),
    ("S bit missing", "d |= 1ull << 44;\t\t\t/* S: code/data */\n", ""),
    ("present inverted", "((ud->flags & LKL_UD_NOTPRES) ? 0 : 1) << 47", "((ud->flags & LKL_UD_NOTPRES) ? 1 : 0) << 47"),
    ("limit high bits lost", "d |= (unsigned long long)((ud->limit >> 16) & 0xfu) << 48;\n", ""),
    ("avl dropped", "d |= (unsigned long long)((ud->flags & LKL_UD_USEABLE) ? 1 : 0) << 52;\n", ""),
    ("D bit dropped", "d |= (unsigned long long)((ud->flags & LKL_UD_SEG32) ? 1 : 0) << 54;\n", ""),
    ("G bit dropped", "d |= (unsigned long long)((ud->flags & LKL_UD_PAGES) ? 1 : 0) << 55;\n", ""),
    ("base high byte dropped", "d |= (unsigned long long)((ud->base_addr >> 24) & 0xffu) << 56;\n", ""),
    ("oldmode avl kept", "\tif (oldmode)\n\t\td &= ~(1ull << 52);\n", ""),
    ("long mode bit set", "\t/* bit 53 (L) stays 0 */\n", "\td |= 1ull << 53;\n"),
    ("not-present projected as is", "return (d >> 47) & 1u ? d : 0ull;", "return d;"),
    ("base high byte lost (read)", "| (((d >> 56) & 0xffull) << 24));", ");"),
    ("DPL not checked", " || lkl_ldt_desc_dpl(d) != 3", ""),
    ("long not checked", " || lkl_ldt_desc_long(d))", ")"),
    ("present not checked", "if (!lkl_ldt_desc_present(d) || ", "if ("),
    ("S not checked", " || !lkl_ldt_desc_is_mem(d)", ""),
    ("cs allows data", "\t\treturn lkl_ldt_desc_is_code(d);\t\t\t\t\t\t/* executable (readable or not) */", "\t\treturn 1;"),
    ("ss allows code", "\t\treturn !lkl_ldt_desc_is_code(d) && ((d >> 41) & 1u);\t\t\t/* writable data */", "\t\treturn ((d >> 41) & 1u);"),
    ("ss allows read-only data", "\t\treturn !lkl_ldt_desc_is_code(d) && ((d >> 41) & 1u);\t\t\t/* writable data */", "\t\treturn !lkl_ldt_desc_is_code(d);"),
    ("data allows exec-only code", "\t\treturn !lkl_ldt_desc_is_code(d) || ((d >> 41) & 1u);\t\t\t/* data, or readable code */", "\t\treturn 1;"),
    ("selector RPL not checked", "return (sel & 7u) == 7u &&", "return (sel & 4u) == 4u &&"),
    ("selector TI not checked", "return (sel & 7u) == 7u &&", "return (sel & 3u) == 3u &&"),
    ("selector index unbounded", " && (sel >> 3) < LKL_LDT_ENTRIES;", ";"),
    ("selector index off by one", "return sel >> 3; }", "return (sel >> 3) + 1; }"),
    ("selector builder wrong", "return (index << 3) | 7u; }", "return (index << 3) | 3u; }"),
]


def main():
    base = open(HDR).read()
    res, surv = [], 0
    for name, old, new in M:
        if base.count(old) != 1:
            res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"}); surv += 1; continue
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "ldt_desc.h"), "w").write(base.replace(old, new, 1))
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
