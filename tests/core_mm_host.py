#!/usr/bin/env python3
"""Build and run tests/core_mm_host.c (core/mm/ (+ the real core/host) against mocked kernel imports).

Writes build/core-mm-host/result.json with the real exit status, timed_out and
the program's JSON summary line.  Usage: tests/core_mm_host.py [--repeat N] [--tsan]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-mm-host")
HOST = os.path.join(ROOT, "core", "host")
SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
       "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--timeout", type=int, default=150)
    ap.add_argument("--ps5", action="store_true", help="MOCK_PS5 build: the PS5 projector (core/target/ps5) over a scripted Sony pmap model")
    ap.add_argument("--dmem", action="store_true", help="run only the PS5 Direct registration fixture")
    ap.add_argument("--rammap-quiesce", action="store_true", help="run only the PS5 RAMMAP HALT fixture")
    ap.add_argument("--map-slots", action="store_true", help="run only the independent 4 KiB frame PS5 projector fixture (scattered frames, one-page MAPs)")
    ap.add_argument("--donation", action="store_true", help="run only the PS5 donor/SDK offset registry fixture")
    ap.add_argument("--host-mem-dmap", action="store_true", help="PS5: donated host RAM release with pinned GPU loan")
    ap.add_argument("--rammap", action="store_true", help="run only the PS5 RAMMAP owned-page-table fixtures (windows, mapping, budget, teardown, HALT barrier); with --smp the production core's variants")
    ap.add_argument("--smp", action="store_true", help="PS5: build with -DLKL_SMP=1 (the production core's SMP variants of the projector, reserve guard and RAMMAP)")
    ap.add_argument("--pt-pressure", action="store_true", help="PS5: page-table reserve, pool and projection pressure cases")
    a = ap.parse_args()
    if a.rammap and (not a.ps5 or a.dmem or a.rammap_quiesce):
        ap.error("--rammap requires --ps5 without --dmem / --rammap-quiesce")
    if a.dmem and not a.ps5:
        ap.error("--dmem requires --ps5")
    if a.rammap_quiesce and (not a.ps5 or a.dmem):
        ap.error("--rammap-quiesce requires --ps5 without --dmem")
    if a.map_slots and (not a.ps5 or a.dmem or a.rammap_quiesce):
        ap.error("--map-slots requires --ps5 without another fixture selection")
    if a.donation and (not a.ps5 or a.dmem or a.rammap_quiesce or a.map_slots):
        ap.error("--donation requires --ps5 without another fixture selection")
    if a.host_mem_dmap and (not a.ps5 or a.dmem or a.rammap_quiesce or a.map_slots or a.donation):
        ap.error("--host-mem-dmap requires --ps5 without another fixture selection")
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "core_mm_host" + ("_ps5" if a.ps5 else "") + ("_smp" if a.smp else "") + ("_tsan" if a.tsan else ""))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-std=gnu11", "-I" + os.path.join(ROOT, "core", "mm"),
          "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "core", "bridge"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.smp:
        if not a.ps5:
            ap.error("--smp requires --ps5")
        cc.append("-DLKL_SMP=1")
    extra = []
    if a.ps5:
        ps5 = os.path.join(ROOT, "core", "target", "ps5")
        cc += ["-DMOCK_PS5=1", "-DLKL_PS5_MAP2M=1", '-DROOT_DIR="' + ROOT + '"', "-DLKL_TARGET_PS5=1", "-DLKL_CORE_TEST=1", "-DPS5_HOST_TEST=1", "-ffunction-sections", "-Wl,--gc-sections", "-I" + ps5, "-I" + os.path.join(ROOT, "core", "entry"), "-I" + os.path.join(ROOT, "core", "dev"), "-I" + os.path.join(ROOT, "tests")]
        table = os.path.join(OUT, "fw-golden.bin")
        subprocess.run(["python3", os.path.join(ROOT, "tools", "ps5-fw-table-gen.py"),
                        "--registry", os.path.join(ROOT, "ps5", "fw", "registry.json"),
                        "--golden-table", table], check=True)
        cc.append('-DPS5_TEST_FW_TABLE="' + table + '"')
        extra = [os.path.join(ps5, "ps5_fw.c"), os.path.join(ps5, "ps5_mm_adapt.c"), os.path.join(ps5, "mm_pte.c"), os.path.join(ps5, "ps5_adapt.c"), os.path.join(ps5, "ps5_mm_selftest.c"), os.path.join(ps5, "ps5_ram.c"), os.path.join(ps5, "ps5_ptpool.c"), os.path.join(ps5, "ps5_ownpt.c"), os.path.join(ps5, "ps5_ram_selftest.c"), os.path.join(ps5, "ps5_mem.c"), os.path.join(ps5, "ps5_exit.c")]
        extra.append(os.path.join(ps5, "ps5_kmap.c"))
    cc += [os.path.join(ROOT, "tests", "core_mm_host.c")] + [os.path.join(HOST, s) for s in SRC] + [os.path.join(ROOT, "core", "mm", "mm_proj.c"), os.path.join(ROOT, "core", "mm", "pgown.c"), os.path.join(ROOT, "core", "bridge", "window.c")] + extra + ["-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        cmd = ["setarch", "-R", exe] if a.tsan else [exe]
        if a.dmem:
            cmd.append("--dmem")
        if a.rammap:
            cmd.append("--rammap")
        if a.rammap_quiesce:
            cmd.append("--rammap-quiesce")
        if a.map_slots:
            cmd.append("--map-slots")
        if a.donation:
            cmd.append("--donation")
        if a.host_mem_dmap:
            cmd.append("--host-mem-dmap")
        if a.pt_pressure:
            cmd.append("--pt-pressure")
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-80:]})
    rec = {"test": "core_mm_host" + ("_ps5" if a.ps5 else ""), "build_exit": b.returncode, "build_stderr": b.stderr[-12000:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result_ps5.json" if a.ps5 else "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
