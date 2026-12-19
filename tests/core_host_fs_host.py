#!/usr/bin/env python3
"""Build and run tests/core_host_fs_host.c: the host file tree / host program layer of the core (core/host/host_fs.c) against a temporary directory.

Writes build/core-host-fs/result[-smp][-tsan].json with the real exit status, timed_out and the program's JSON summary line.
Usage: tests/core_host_fs_host.py [--smp] [--tsan] [--asan] [--timeout N]   (run on kvmhost like the other tests/core_*_host.py)
"""
import argparse, json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-host-fs")


def real_linux_samples():
    """Real Linux ELFs the recognizer must never claim: a dynamic, a static and a static-pie program built here (those the toolchain can link), and some system binaries."""
    out = []
    src = os.path.join(OUT, "linux_sample.c")
    with open(src, "w") as f:
        f.write("#include <stdio.h>\nint main(void){puts(\"x\");return 0;}\n")
    for name, flags in (("dyn", []), ("static", ["-static"]), ("staticpie", ["-static-pie"]), ("dynpie", ["-pie"]), ("dynnopie", ["-no-pie"])):
        exe = os.path.join(OUT, "linux_sample_" + name)
        if subprocess.run(["gcc", "-O1", *flags, src, "-o", exe], capture_output=True).returncode == 0:
            out.append(exe)
    out += [p for p in ("/bin/ls", "/bin/true", "/usr/bin/python3", "/bin/sh") if os.path.exists(p)]
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--smp", action="store_true", help="compile with LKL_SMP=1 (the SMP kernel's host-op surface)")
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--ps5-elf", default=os.environ.get("HOSTFS_PS5_ELF_PATH"), help="a real PS5 payload ELF (e.g. ftpsrv-ps5.elf) that must be recognised; optional")
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    variant = ("-smp" if a.smp else "") + ("-tsan" if a.tsan else "") + ("-asan" if a.asan else "")
    exe = os.path.join(OUT, "core_host_fs_host" + variant.replace("-", "_"))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-Werror", "-DLKL_HOST_TEST", "-DLKL_CORE_TEST=1", "-std=gnu11",
          "-I" + os.path.join(ROOT, "core", "host"), "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "core", "dev"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.smp:
        cc.append("-DLKL_SMP=1")
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.asan:
        cc.append("-fsanitize=address")
    cc += [os.path.join(ROOT, "tests", "core_host_fs_host.c"), os.path.join(ROOT, "core", "host", "host_fs.c"), "-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    result = dict(variant=variant or "plain", build_exit=b.returncode, build_stderr=b.stderr[-4000:])
    if b.returncode == 0:
        try:
            env = dict(os.environ)
            samples = real_linux_samples()
            if samples:
                env["HOSTFS_LINUX_ELFS"] = ":".join(samples)
            if a.ps5_elf and os.path.exists(a.ps5_elf):
                env["HOSTFS_PS5_ELFS"] = a.ps5_elf
            r = subprocess.run([exe], capture_output=True, text=True, timeout=a.timeout, env=env)
            result.update(exit_status=r.returncode, timed_out=False, stdout=r.stdout, stderr=r.stderr[-4000:])
        except subprocess.TimeoutExpired as e:
            result.update(exit_status=None, timed_out=True, stdout=(e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or ""), stderr="")
    path = os.path.join(OUT, "result" + variant + ".json")
    with open(path, "w") as f:
        json.dump(result, f, indent=1)
    print(json.dumps(result))
    ok = result.get("build_exit") == 0 and result.get("exit_status") == 0
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
