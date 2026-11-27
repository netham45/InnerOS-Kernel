#!/usr/bin/env python3
"""Mutation check of core/vec/vec_fast_calc.h: every mutant must be killed by tests/core_vec_fast_host.c (checks failed or the program
crashed); a surviving mutant means the equivalence test does not cover that line.  Needs build/core-vec-fast-host/core_vec_fast_ref.o
(run tests/core_vec_fast_host.py first).  Exit 0 only if all mutants die.  Writes build/core-vec-fast-host/mutation.json."""
import json, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-fast-host")
HDR = os.path.join(ROOT, "core", "vec", "vec_fast_calc.h")

MUTANTS = [
    ("hw counter shift off by one", "(lkl_u64)(p >> shift)", "(lkl_u64)(p >> (shift + 1))"),
    ("hw counter ignores tsc_base", "delta = now < base ? 0 : now - base;", "delta = now;"),
    ("ns_base ignored", "return FAST_LOAD64(&vd->ns_base) + (lkl_u64)(p >> shift);", "return (lkl_u64)(p >> shift);"),
    ("calc_ns drops the mask", "(cycles - last) & FAST_LOAD64(&vd->mask);", "(cycles - last);"),
    ("calc_ns drops basetime", "((delta * FAST_LOAD32(&vd->mult)) + base) >> FAST_LOAD32(&vd->shift)", "((delta * FAST_LOAD32(&vd->mult))) >> FAST_LOAD32(&vd->shift)"),
    ("calc_ns clamp removed", "    if (cycles < last)\n        return base >> FAST_LOAD32(&vd->shift);\n", ""),
    ("hw counter clamp removed", "delta = now < base ? 0 : now - base;", "delta = now - base;"),
    ("clock mode not checked (hres)", "    if (vd->clock_mode != LKL_VDSO_CLOCKMODE_LKL_TSC)\n        return -1;\n    cycles = fast_hw_counter(vd->clock_mode, vd);\n    if (cycles == ~0ull)\n        return -1;\n    ns = fast_calc_ns(vd, cycles, vdso_ts->nsec);\n    sec = vdso_ts->sec;\n    FAST_RMB();\n    if (FAST_LOAD32(&vd->seq) != seq)\n        return -1;\n    return fast_norm(sec, ns, ts);",
     "    cycles = fast_rdtsc();\n    ns = fast_calc_ns(vd, cycles, vdso_ts->nsec);\n    sec = vdso_ts->sec;\n    FAST_RMB();\n    if (FAST_LOAD32(&vd->seq) != seq)\n        return -1;\n    return fast_norm(sec, ns, ts);"),
    ("hres seq recheck dropped", "    sec = vdso_ts->sec;\n    FAST_RMB();\n    if (FAST_LOAD32(&vd->seq) != seq)\n        return -1;\n    return fast_norm(sec, ns, ts);",
     "    sec = vdso_ts->sec;\n    return fast_norm(sec, ns, ts);"),
    ("odd seq served (hres)", "    seq = FAST_LOAD32(&vd->seq);\n    if (seq & 1) {\n        if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)\n            return fast_do_hres_timens(vd, clk, real, ts);\n        return -1;",
     "    seq = FAST_LOAD32(&vd->seq);\n    if (seq & 1) {\n        if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)\n            return fast_do_hres_timens(vd, clk, real, ts);\n    }\n    if (0) {\n        return -1;"),
    ("timens offset sec ignored", "    sec += (lkl_s64)offs->sec;\n    ns += offs->nsec;\n    return fast_norm((lkl_u64)sec, ns, ts);", "    ns += offs->nsec;\n    return fast_norm((lkl_u64)sec, ns, ts);"),
    ("timens offset nsec ignored", "    sec += (lkl_s64)offs->sec;\n    ns += offs->nsec;", "    sec += (lkl_s64)offs->sec;"),
    ("timens raw reads record 0", "&real[clk == LKL_CLOCK_MONOTONIC_RAW ? LKL_VDSO_CS_RAW : LKL_VDSO_CS_HRES_COARSE]", "&real[LKL_VDSO_CS_HRES_COARSE]"),
    ("coarse timens offsets ignored", "    sec += (lkl_s64)offs->sec;\n    nsec += offs->nsec;", "    nsec += 0;"),
    ("clock id compared signed", "if ((lkl_u32)clock >= LKL_VDSO_MAX_CLOCKS)\n        return -1;\n    msk = 1u << clock;\n    if (msk & FAST_HRES_MASK)", "if (clock >= LKL_VDSO_MAX_CLOCKS)\n        return -1;\n    msk = 1u << clock;\n    if (msk & FAST_HRES_MASK)"),
    ("hres mask lacks TAI", "(1u << LKL_CLOCK_BOOTTIME) | (1u << LKL_CLOCK_TAI))", "(1u << LKL_CLOCK_BOOTTIME))"),
    ("raw uses record 0", "return fast_do_hres(&vd[LKL_VDSO_CS_RAW], clock, real, ts);", "return fast_do_hres(&vd[LKL_VDSO_CS_HRES_COARSE], clock, real, ts);"),
    ("coarse extrapolated", "    ts->sec = (lkl_s64)sec;\n    ts->nsec = (lkl_s64)nsec;\n    return 0;", "    ts->sec = (lkl_s64)sec;\n    ts->nsec = (lkl_s64)nsec + 1;\n    return 0;"),
    ("gettimeofday usec divisor", "(lkl_u32)ts.nsec / 1000u", "(lkl_u32)ts.nsec / 1001u"),
    ("gettimeofday tz not from real in timens", "        if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)\n            vd = real;\n        *minw", "        *minw"),
    ("time() not from real in timens", "    if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)\n        vd = real;\n    return (lkl_s64)FAST_LOAD64", "    return (lkl_s64)FAST_LOAD64"),
    ("getres coarse uses hrtimer", "*res_ns = low_res_nsec;", "*res_ns = FAST_LOAD32(&vd[LKL_VDSO_CS_HRES_COARSE].hrtimer_res);"),
    ("getres timens page not redirected", "    if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)\n        vd = real;\n    msk = 1u << clock;", "    msk = 1u << clock;"),
    ("nanosecond normalization dropped", "    while (ns >= FAST_NSEC_PER_SEC) {", "    while (0) {"),
    ("overflow bound removed", "    if (ns / FAST_NSEC_PER_SEC > FAST_DIV_MAX_ITER)\n        return -1;\n", ""),
    ("timens canonical seq ignored", "    seq = FAST_LOAD32(&vd->seq);\n    if (seq & 1)\n        return -1;                              /* vdso_read_begin would spin */", "    seq = FAST_LOAD32(&vd->seq);"),
]


def main():
    ref_o = os.path.join(OUT, "core_vec_fast_ref.o")
    if not os.path.exists(ref_o):
        sys.exit("run tests/core_vec_fast_host.py first")
    src = open(HDR).read()
    results = []
    survived = 0
    for name, old, new in MUTANTS:
        if src.count(old) < 1:
            results.append({"mutant": name, "status": "PATTERN_NOT_FOUND"})
            survived += 1
            continue
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "vec_fast_calc.h"), "w").write(src.replace(old, new, 1))
            exe = os.path.join(d, "t")
            cc = ["gcc", "-std=gnu11", "-O1", "-w", "-I" + d, "-I" + os.path.join(ROOT, "core", "include"),
                  os.path.join(ROOT, "tests", "core_vec_fast_host.c"), ref_o, "-o", exe]
            b = subprocess.run(cc, capture_output=True, text=True)
            if b.returncode != 0:
                results.append({"mutant": name, "status": "BUILD_FAILED", "stderr": b.stderr[-300:]})
                survived += 1
                continue
            try:
                r = subprocess.run([exe], capture_output=True, text=True, timeout=300)
                killed = r.returncode != 0
                results.append({"mutant": name, "status": "killed" if killed else "SURVIVED", "exit": r.returncode})
                survived += 0 if killed else 1
            except subprocess.TimeoutExpired:
                results.append({"mutant": name, "status": "killed", "exit": "timeout"})
    json.dump({"mutants": results, "survivors": survived}, open(os.path.join(OUT, "mutation.json"), "w"), indent=1)
    for r in results:
        print(r["status"], "-", r["mutant"])
    print("survivors:", survived)
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
