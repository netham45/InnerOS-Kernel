#!/usr/bin/env python3
"""Build and run tests/core_gpu_host.c: the virtio-gpu device (core/dev/dev_gpu.c, dev_gpu_vtest.c on dev_virtio.c) with the window code
(core/bridge/window.c) and the real core/host layer against mocked FreeBSD imports, a guest virtio driver and an in-process mock vtest-4 server.

Writes build/core-gpu-host/result.json with the real exit status, timed_out and the program's JSON summary line.
Usage: tests/core_gpu_host.py [--repeat N] [--tsan | --asan] [--timeout S] [--only NAME]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-gpu-host")
HOST = os.path.join(ROOT, "core", "host")
DEV = os.path.join(ROOT, "core", "dev")
HOST_SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
            "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]
DEV_SRC = ["dev_env.c", "dev_errno.c", "dev_iomem.c", "dev_virtio.c", "dev_vpci.c", "dev_blk.c", "dev_blk_file.c", "dev_gpu.c", "dev_gpu_scanout.c", "dev_gpu_wl.c", "dev_gpu_vtest.c", "dev_input.c", "dev_rawhid.c", "dev_snd.c", "dev_snd_pa.c"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--asan", action="store_true", help="build with ASan and UBSan for context teardown stress")
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--blob-trace", action="store_true", help="build with LKL_GPU_BLOB_TRACE=1 (the refused-blob ring lines)")
    ap.add_argument("--region-stats", action="store_true", help="build with LKL_GPU_REGION_STATS=1 (the host-visible region occupancy ring lines)")
    ap.add_argument("--slow-job", action="store_true", help="build with LKL_GPU_SLOW_JOB=1 LKL_GPU_SLOW_JOB_MS=100 (the queued-job wait ring lines)")
    ap.add_argument("--staging", action="store_true", help="build with LKL_GPU_STAGING=1 (not the console's value: a resource whose server cannot map it in place is copied through staging)")
    ap.add_argument("--no-edid", action="store_true", help="build with LKL_GPU_EDID=0 (not the console's value: no VIRTIO_GPU_F_EDID, GET_EDID is ERR_UNSPEC)")
    ap.add_argument("--legacy-status", action="store_true", help="build with LKL_GPU_ASYNC_STATUS=0 (not the console's value: a virgl submit blocks the worker in the ordered SUBMIT_STATUS reply)")
    ap.add_argument("--ctx-trace", action="store_true", help="compile the opt-in PS5 context diagnostics into the host gate")
    ap.add_argument("--res-trace", action="store_true", help="compile -DLKL_GPU_RES_TRACE=1 (the resource create/attach/detach/unref ring, dumped at a context's first refused stream)")
    ap.add_argument("--fence-trace", action="store_true", help="compile -DLKL_TARGET_GPU_CTX_TRACE=1 -DLKL_GPU_FENCE_TRACE=1 (the per-window fence ledger and the receive -> answered latency histogram)")
    ap.add_argument("--no-lanes", action="store_true", help="build with LKL_GPU_SETTLE_TARGETED=0 LKL_GPU_CURSOR_LANE=0 (the FreeBSD values: today's blanket settle and FIFO inbox)")
    ap.add_argument("--donation", action="store_true", help="build with the PS5 values LKL_TARGET_RAM_DONATION=1 and LKL_TARGET_KMAP=1: the guest's RAM is a donation (tests/core_gpu_host_donation.inc), its pages and their ownership ledger (core/mm/pgown.c) are the PS5's")
    ap.add_argument("--arena", action="store_true", help="with --donation: the donation's arena view (two runs, a frame table) instead of the DMAP view")
    ap.add_argument("--timeout", type=int, default=None, help="seconds for one run; without it 280, and 900 with --tsan (test_blobs alone fills a table of 32768 resources three times over)")
    ap.add_argument("--only", default=None)
    a = ap.parse_args()
    if a.timeout is None:
        a.timeout = 900 if a.tsan else 280
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "core_gpu_host" + ("_tsan" if a.tsan else "") + ("_asan" if a.asan else "") + ("_ctx_trace" if a.ctx_trace else ""))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_DEV_TEST", "-DLKL_CORE_TEST=1", "-std=gnu11",
          "-I" + os.path.join(ROOT, "core", "bridge"), "-I" + DEV, "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    # The build takes the console's options (core/include/lkl_target.h) except zero-copy presentation: the mock server exports no scanout image, so virgl would be
    # refused (the zc tests turn gpu_zc_present on themselves).
    cc.append("-DLKL_GPU_ZC_PRESENT=0")
    # Each flag below replaces a console value, to test the path the console does not run.
    if a.legacy_status:
        cc.append("-DLKL_GPU_ASYNC_STATUS=0")           # the blocking SUBMIT_STATUS wait, for a server without the ordered reply
    if a.staging:
        cc.append("-DLKL_GPU_STAGING=1")                # the staging copy, for a server without RESOURCE_ATTACH_RUNS
        exe += "_staging"
    if a.no_edid:
        cc.append("-DLKL_GPU_EDID=0")
        exe += "_noedid"
    if a.legacy_status:
        exe += "_legacystatus"
    if a.blob_trace:
        cc.append("-DLKL_GPU_BLOB_TRACE=1")
        exe += "_btrace"
    if a.region_stats:
        cc.append("-DLKL_GPU_REGION_STATS=1")
        exe += "_region"
    if a.slow_job:
        cc += ["-DLKL_GPU_SLOW_JOB=1", "-DLKL_GPU_SLOW_JOB_MS=100"]
        exe += "_slowjob"
    if a.ctx_trace:
        cc.append("-DLKL_TARGET_GPU_CTX_TRACE=1")
    if a.no_lanes:
        cc += ["-DLKL_GPU_SETTLE_TARGETED=0", "-DLKL_GPU_CURSOR_LANE=0"]
        exe += "_nolanes"
    if a.fence_trace:
        cc += ["-DLKL_TARGET_GPU_CTX_TRACE=1", "-DLKL_GPU_FENCE_TRACE=1"]
        exe += "_fencetrace"
    if a.res_trace:
        cc.append("-DLKL_GPU_RES_TRACE=1")
        exe += "_restrace"
    extra = []
    if a.donation:
        cc += ["-DLKL_TARGET_RAM_DONATION=1", "-DLKL_TARGET_KMAP=1", "-I" + os.path.join(ROOT, "core", "mm")]
        extra.append(os.path.join(ROOT, "core", "mm", "pgown.c"))
        exe += "_donation"
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.asan:
        cc += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    cc += [os.path.join(ROOT, "tests", "core_gpu_host.c")] + [os.path.join(HOST, s) for s in HOST_SRC] + [os.path.join(DEV, s) for s in DEV_SRC]
    cc += [os.path.join(ROOT, "core", "bridge", "window.c")] + extra + ["-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        cmd = (["setarch", "-R", exe] if a.tsan else [exe]) + ([a.only] if a.only else [])
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout, env=dict(os.environ, LKL_GPU_TEST_ARENA="1") if a.arena else None)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or ""), \
                    (e.stderr or b"").decode() if isinstance(e.stderr, bytes) else (e.stderr or ""), True
            lines = err.strip().splitlines()
            # A failing CHECK (and any sanitizer report) is printed where it happens, long before the last test: keep every stderr line that is not a plain "[ ok ]" progress line
            # (capped, first ones first), or the exact failure is lost behind the last 12 successes.
            bad = [l for l in lines if not l.startswith("[ ok ]")]
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": lines[-12:], "stderr_failures": bad[:200], "stderr_failures_total": len(bad)})
            if rc != 0:
                break
    rec = {"test": "core_gpu_host", "build_exit": b.returncode, "build_stderr": b.stderr[-4000:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
