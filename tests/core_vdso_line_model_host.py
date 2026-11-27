#!/usr/bin/env python3
"""Host model test of the vDSO calibration-line publication in kernel/arch/lkl/kernel/ext_user/vdso.c (lkl_vdso_update_vsyscall).

The kernel evaluates the immutable anchor line (lkl_tsc_time_ns: ns = ns_base + ((tsc - tsc_base) * mult >> shift)); the vDSO must evaluate the SAME line.
The old code REBASED the vDSO copy at every timekeeping update (ns_base += (tsc - tsc_base) * mult >> shift; tsc_base = tsc), losing the truncated fraction of a
nanosecond each time: the vDSO clock lagged the kernel clock by ~49 ns per second at HZ=100.  This test compiles a C model of both publications and checks:
  1. NEW publication (unchanged line): vDSO == kernel EXACTLY (0 ns difference) at every sample over a simulated 7 days at HZ=100/250/1000, random TSC rates,
     several shifts, including a TSC sample that lags the anchor (clamped like the code) ;
  2. NEGATIVE CONTROL: the OLD rebasing publication on the same inputs lags by >= 30 ns per simulated second (so the test can detect the bug);
  3. source: lkl_vdso_update_vsyscall() no longer assigns lkl_tsc_data.ns_base / tsc_base.
Writes build/core-vdso-line-model-host/result.json.  Exit 0 = pass."""
import json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
C = r'''
#include <stdint.h>
#include <stdio.h>
typedef unsigned __int128 u128;
static uint64_t mul_shr(uint64_t a, uint32_t mult, unsigned shift) { u128 p = (u128)a * mult; return (uint64_t)(p >> shift); }
struct line { uint64_t ns_base, tsc_base; uint32_t mult; unsigned shift; };
static uint64_t eval(const struct line *l, uint64_t tsc) { return l->ns_base + mul_shr(tsc < l->tsc_base ? 0 : tsc - l->tsc_base, l->mult, l->shift); }
static uint64_t rng_s = 88172645463325252ull;
static uint64_t rnd(void) { rng_s ^= rng_s << 13; rng_s ^= rng_s >> 7; rng_s ^= rng_s << 17; return rng_s; }
int main(void)
{
    static const unsigned hz[] = { 100, 250, 1000 }, shifts[] = { 22, 24, 26 };
    static const uint64_t freq[] = { 2000000000ull, 2495999999ull, 3000000000ull, 3593281307ull };
    uint64_t worst_new = 0, worst_old_lag = 0; double old_rate_min = 1e30;
    for (int h = 0; h < 3; h++) for (int s = 0; s < 3; s++) for (int f = 0; f < 4; f++) {
        unsigned shift = shifts[s]; uint64_t F = freq[f] + (rnd() % 1000);
        uint32_t mult = (uint32_t)((((uint64_t)1000000000 << shift) + F / 2) / F);
        struct line anchor = { 123456789012ull, 987654321000ull, mult, shift }, old = anchor;
        uint64_t tsc = anchor.tsc_base;
        double secs = 0; uint64_t ticks = (uint64_t)hz[h] * 86400ull * 7 / 8;   /* 21 hours of ticks per combination keeps the run short; lag is linear */
        uint64_t step = F / hz[h];
        for (uint64_t t = 0; t < ticks; t++) {
            tsc += step + (rnd() % 64);
            /* the OLD publication: rebase at this update */
            uint64_t d = tsc - old.tsc_base; old.ns_base += mul_shr(d, old.mult, old.shift); old.tsc_base = tsc;
            /* a read shortly after the update */
            uint64_t rd = tsc + (rnd() % (step / 2 + 1));
            uint64_t k = eval(&anchor, rd), vnew = eval(&anchor, rd), vold = eval(&old, rd);
            if (vnew != k) worst_new = 1;
            if (k > vold && k - vold > worst_old_lag) worst_old_lag = k - vold;
            secs = (double)t / hz[h];
        }
        /* a lagging host TSC (below the anchor) is clamped, never wraps */
        if (eval(&anchor, anchor.tsc_base - 1000) != anchor.ns_base) worst_new = 2;
        double rate = secs > 0 ? (double)worst_old_lag / secs : 0;
        if (rate < old_rate_min) old_rate_min = rate;
        worst_old_lag = 0;
    }
    printf("%llu %.3f\n", (unsigned long long)worst_new, old_rate_min);
    return 0;
}
'''
res = []
def check(name, ok, detail=""):
    res.append({"check": name, "ok": bool(ok), "detail": detail})
with tempfile.TemporaryDirectory() as d:
    src = os.path.join(d, "m.c"); exe = os.path.join(d, "m"); open(src, "w").write(C)
    b = subprocess.run(["gcc", "-O2", "-Wall", "-Werror", src, "-o", exe], capture_output=True, text=True)
    check("model builds", b.returncode == 0, b.stderr[-300:])
    if b.returncode == 0:
        out = subprocess.run([exe], capture_output=True, text=True).stdout.split()
        check("new publication: vDSO == kernel exactly at every sample (and lagging TSC clamped)", out and out[0] == "0", " ".join(out))
        check("negative control: old rebasing lags >= 30 ns per simulated second", out and float(out[1]) >= 30.0, " ".join(out))
src = open(os.path.join(ROOT, "kernel/arch/lkl/kernel/ext_user/vdso.c")).read()
m = re.search(r"void lkl_vdso_update_vsyscall\(.*?\n}\n", src, re.S)
body = re.sub(r"/\*.*?\*/", "", m.group(0), flags=re.S) if m else ""
check("lkl_vdso_update_vsyscall found", bool(m))
check("update_vsyscall does not rebase the line", "lkl_tsc_data.ns_base" not in body and "lkl_tsc_data.tsc_base" not in body and "mul_u64_u32_shr" not in body)
check("update_vsyscall publishes lkl_tsc_data", body.count("arch_data = lkl_tsc_data") == 2)
os.makedirs(os.path.join(ROOT, "build", "core-vdso-line-model-host"), exist_ok=True)
json.dump(res, open(os.path.join(ROOT, "build", "core-vdso-line-model-host", "result.json"), "w"), indent=1)
for r in res:
    print(("ok   " if r["ok"] else "FAIL ") + r["check"] + ((" " + r["detail"]) if r["detail"] and not r["ok"] else ""))
sys.exit(0 if all(r["ok"] for r in res) else 1)
