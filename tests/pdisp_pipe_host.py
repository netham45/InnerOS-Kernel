#!/usr/bin/env python3
"""Build and run the display-pipeline tests and measurements of tests/core_gpu_host.c (core/dev/dev_gpu_pipe.inc) in a build directory of their own (build/pdisp-host/<tag>).

  tests/pdisp_pipe_host.py                  build with -DLKL_GPU_PIPE=1 and run the pipe_* tests (checks)
  tests/pdisp_pipe_host.py --measure        run the pipe_measure_* scenarios and print their per-stage tables (no checks beyond sanity)
  tests/pdisp_pipe_host.py --mutant NAME    build with -DPDISP_MUTANT_<NAME>=1 (a failing mutant of one fix: the test that guards the fix must fail)
  tests/pdisp_pipe_host.py --no-pipe        build the default (knob off) device and run the same selection: the knob-off build must still pass the functional tests

The device build flags are the PS5 values (zero-copy present, in-place backing, async status, coalescing, lanes, EDID), as in tests/core_gpu_host.py."""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = os.path.join(ROOT, "core", "host")
DEV = os.path.join(ROOT, "core", "dev")
HOST_SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
            "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]
DEV_SRC = ["dev_env.c", "dev_errno.c", "dev_iomem.c", "dev_virtio.c", "dev_vpci.c", "dev_balloon.c", "dev_blk.c", "dev_blk_file.c", "dev_net.c", "dev_net_nic.c", "dev_gpu.c", "dev_gpu_scanout.c", "dev_gpu_wl.c",
           "dev_gpu_vtest.c", "dev_input.c", "dev_rawhid.c", "dev_snd.c", "dev_snd_pa.c"]


# Failing mutants: one text substitution of the product source each, applied to a COPY of core/dev (the product tree is never touched).  The test that guards the fix must fail in the mutant build.
MUTANTS = {
    # F1: the old rule: the renderer mirror of a dumb framebuffer is made at the first visible flush whether or not a GL context imported it
    "f1_mirror": [("dev_gpu_scanout.c", "r->ctx_gen != g->virgl_anchor_gen && sc_res_imported(g, r))", "r->ctx_gen != g->virgl_anchor_gen)")],
    # F2: the worker does not serve the cursorq while it waits for a server reply (the old behaviour)
    "cursor_svc": [("dev_gpu_vtest.c", "gpu_wait_service(g);", "(void)g;")],
    # F3: the pointer sent to the compositor is the cursor plane's top-left position, without the image's hotspot (the old behaviour: the tip is drawn hot_x/hot_y up-left of the click)
    "hotspot": [("dev_gpu_wl.c", "u32 ux = w->gpos_x + hx, uy = w->gpos_y + hy;", "u32 ux = w->gpos_x + 0 * hx, uy = w->gpos_y + 0 * hy;")],
    # instrumentation: the zero-copy frame id is a local counter instead of the wire sequence
    "frameid": [("dev_gpu_pipe.inc", "    if (id == 0)\n        id = ++pl.next_id;", "    id = ++pl.next_id;")],
    # instrumentation: the compositor's share (present -> done) is measured from the first flush instead of from the present
    "flip_stage": [("dev_gpu_pipe.inc", "    flip = pp_sub(now, pl.pr1);", "    flip = pp_sub(now, pl.first_enq);")],
    # instrumentation: the frame is never closed (done hook of the zero-copy route removed)
    "no_done": [("dev_gpu_scanout.c", "    GTL(GTL_FRAME_DONE, 0);\n    GPIPE_DONE(g);\n    sc->infl_idx = -1;\n    list_complete(g, &sc->infl_head, &sc->infl_tail);", "    GTL(GTL_FRAME_DONE, 0);\n    sc->infl_idx = -1;\n    list_complete(g, &sc->infl_head, &sc->infl_tail);")],
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--measure", action="store_true")
    ap.add_argument("--mutant", default=None, choices=sorted(MUTANTS))
    ap.add_argument("--no-pipe", action="store_true")
    ap.add_argument("--all", action="store_true", help="run the whole core_gpu_host suite (every functional test) in this build")
    ap.add_argument("--only", default=None, help="test name (default: every pipe_* test, or every pipe_measure_* scenario with --measure)")
    ap.add_argument("--timeout", type=int, default=280)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--extra", action="append", default=[], help="extra -D flag")
    a = ap.parse_args()
    tag = ("nopipe" if a.no_pipe else "pipe") + ("_mut_" + a.mutant if a.mutant else "") + ("_tsan" if a.tsan else "")
    out = os.path.join(ROOT, "build", "pdisp-host", tag)
    os.makedirs(out, exist_ok=True)
    exe = os.path.join(out, "core_gpu_host")
    dev = DEV
    if a.mutant:
        import shutil
        dev = os.path.join(out, "dev")
        shutil.rmtree(dev, ignore_errors=True)
        shutil.copytree(DEV, dev, ignore=shutil.ignore_patterns("test"))
        for fname, old, new in MUTANTS[a.mutant]:
            fp = os.path.join(dev, fname)
            src = open(fp).read()
            if src.count(old) != 1:
                sys.stderr.write("mutant %s: the pattern occurs %d times in %s\n" % (a.mutant, src.count(old), fname))
                return 3
            open(fp, "w").write(src.replace(old, new))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_DEV_TEST", "-DLKL_CORE_TEST=1", "-DLKL_TARGET_GUEST_POINTER=1", "-std=gnu11",
          "-I" + os.path.join(ROOT, "core", "bridge"), "-I" + dev, "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include"),
          "-DLKL_TARGET_DMEM_POOL=1", "-DLKL_GPU_ASYNC_STATUS=1", "-DLKL_GPU_STAGING=0", "-DLKL_GPU_EDID=1", "-DLKL_PDISP_TESTS=1", "-DRAM_BYTES=(96ul<<20)"]
    if not a.no_pipe:
        cc.append("-DLKL_GPU_PIPE=1")
    if a.mutant:
        cc.append("-DPDISP_MUTANT_%s=1" % a.mutant.upper())
    for e in a.extra:
        cc.append("-D" + e)
    if a.tsan:
        cc.append("-fsanitize=thread")
    cc += [os.path.join(ROOT, "tests", "core_gpu_host.c")] + [os.path.join(HOST, s) for s in HOST_SRC] + [os.path.join(dev, s) for s in DEV_SRC]
    cc += [os.path.join(ROOT, "core", "bridge", "window.c"), "-o", exe, "-lm"]
    b = subprocess.run(cc, capture_output=True, text=True)
    if b.returncode != 0:
        sys.stderr.write(b.stderr[-6000:])
        return 2
    names = [a.only] if a.only else ([None] if a.all else (["pipe_measure"] if a.measure else ["pipe"]))
    rc = 0
    for n in names:
        t0 = time.time()
        cmd = (["setarch", "-R", exe] if a.tsan else [exe]) + ([n] if n else [])
        env = dict(os.environ)
        if a.measure:
            env["PDISP_MEASURE"] = "1"
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout, env=env)
        sys.stdout.write(r.stdout)
        sys.stderr.write("".join(l + "\n" for l in r.stderr.splitlines() if not l.startswith("[ ok ]") or a.measure))
        print(json.dumps({"tag": tag, "test": n or "all", "exit": r.returncode, "seconds": round(time.time() - t0, 2)}))
        rc = rc or r.returncode
    return rc


if __name__ == "__main__":
    sys.exit(main())
