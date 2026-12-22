#!/usr/bin/env python3
"""Build and run tests/core_snd_host.c: the virtio-snd device (core/dev/dev_snd.c, dev_snd_pa.c on dev_virtio.c) with the real core/host layer
against mocked FreeBSD imports, a guest virtio driver and an in-process fake PulseAudio server.

Writes build/core-snd-host/result.json with the real exit status, timed_out and the program's JSON summary line.
Failed runs also write complete stdout and stderr to build/core-snd-host/failure.log.
Usage: tests/core_snd_host.py [--repeat N] [--tsan] [--asan] [--trace] [--timeout S] [--only NAME]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-snd-host")
HOST = os.path.join(ROOT, "core", "host")
DEV = os.path.join(ROOT, "core", "dev")
HOST_SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
            "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]
DEV_SRC = ["dev_env.c", "dev_errno.c", "dev_iomem.c", "dev_virtio.c", "dev_vpci.c", "dev_balloon.c", "dev_blk.c", "dev_blk_file.c", "dev_net.c", "dev_net_nic.c", "dev_gpu.c", "dev_gpu_scanout.c", "dev_gpu_wl.c", "dev_gpu_vtest.c", "dev_input.c", "dev_rawhid.c", "dev_snd.c", "dev_snd_pa.c"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--trace", action="store_true", help="build with -DLKL_SND_TRACE and run the trace test")
    ap.add_argument("--ctx-trace", action="store_true", help="build with -DLKL_TARGET_GPU_CTX_TRACE=1 and run the input window line test")
    ap.add_argument("--timeout", type=int, default=280)
    ap.add_argument("--only", default=None)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    suffix = ("_tsan" if a.tsan else "_asan" if a.asan else "") + ("_trace" if a.trace else "") + ("_ctxtrace" if a.ctx_trace else "")
    exe = os.path.join(OUT, "core_snd_host" + suffix)
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_DEV_TEST", "-DLKL_CORE_TEST=1", "-std=gnu11",
          "-I" + os.path.join(ROOT, "core", "bridge"), "-I" + DEV, "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
          "-I" + os.path.join(ROOT, "tests"), "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.trace:
        cc.append("-DLKL_SND_TRACE")
    if a.ctx_trace:
        cc.append("-DLKL_TARGET_GPU_CTX_TRACE=1")
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.asan:
        cc += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    cc += [os.path.join(ROOT, "tests", "core_snd_host.c")] + [os.path.join(HOST, s) for s in HOST_SRC] + [os.path.join(DEV, s) for s in DEV_SRC]
    cc += [os.path.join(ROOT, "core", "bridge", "window.c"), "-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        cmd = (["setarch", "-R", exe] if a.tsan else [exe]) + ([a.only] if a.only else [])
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or ""), \
                    (e.stderr or b"").decode() if isinstance(e.stderr, bytes) else (e.stderr or ""), True
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-12:]})
            if rc != 0:
                with open(os.path.join(OUT, "failure.log"), "w") as f:
                    f.write(f"--- stdout ---\n{out}\n--- stderr ---\n{err}")
                break
    rec = {"test": "core_snd_host", "build_exit": b.returncode, "build_stderr": b.stderr[-4000:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
