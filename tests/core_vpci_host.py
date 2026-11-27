#!/usr/bin/env python3
"""Host tests of the virtio-PCI transport (core/dev/dev_vpci.c, the GPU's bus since B3b).

Runs, in order, and fails on the first failure:
  1. core/dev/test/run.sh (plain, then -fsanitize=address,undefined): the dev unit harness incl. dev_vpci_host.inc (fake device: setup/EBUSY/cleanup,
     capability chain, BAR sizing, notify, ISR, reset, bad rings, coexistence with virtio-mmio blk);
  2. tests/core_gpu_host.py --only pci_config|pci_virtio|pci_region|pci_hostile|pci_lifecycle (plain), then the same five with --tsan: the GPU on the
     PCI transport (pci_ops probe like arch/lkl/drivers/pci.c, BAR2 = identity window, shared memory capability, hostile config/BAR0 sweeps).
The whole GPU suite (every other test drives the device through the same PCI driver shim) is tests/core_gpu_host.py itself.

Prints one JSON summary line; exit status 0 only when every run passed.  Usage: tests/core_vpci_host.py [--skip-tsan]
"""
import argparse, json, os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vpci-host")
PCI_TESTS = ["pci_config", "pci_virtio", "pci_region", "pci_hostile", "pci_lifecycle"]


def run(cmd, env=None, timeout=900):
    e = dict(os.environ, **(env or {}))
    r = subprocess.run(cmd, cwd=ROOT, env=e, capture_output=True, text=True, timeout=timeout)
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-tsan", action="store_true")
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    runs, checks = [], 0
    for name, flags in (("dev-plain", []), ("dev-asan-ubsan", ["-fsanitize=address,undefined"])):
        r = run(["sh", "core/dev/test/run.sh"] + flags, env={"DEV_TEST_OUT": os.path.join(OUT, name)})
        m = re.search(r"(\d+) checks, (\d+) failed", r.stdout)
        ok = r.returncode == 0 and m is not None and m.group(2) == "0"
        if m:
            checks += int(m.group(1))
        runs.append({"run": name, "exit": r.returncode, "ok": ok, "summary": r.stdout.strip().splitlines()[-1:], "stderr_tail": r.stderr.strip().splitlines()[-8:]})
        if not ok:
            break
    else:
        for san in ([False] if a.skip_tsan else [False, True]):
            for t in PCI_TESTS:
                r = run([sys.executable, "tests/core_gpu_host.py", "--only", t] + (["--tsan"] if san else []))
                try:
                    rec = json.loads(r.stdout.strip().splitlines()[-1])
                    sub = rec["runs"][0]["stdout"][-1:] if rec.get("runs") else []
                    m = re.search(r'"checks":(\d+),"failures":(\d+)', sub[0]) if sub else None
                    ok = bool(rec.get("ok")) and m is not None and m.group(2) == "0"
                    if m:
                        checks += int(m.group(1))
                except Exception:
                    rec, ok = {"error": r.stderr[-400:]}, False
                runs.append({"run": "gpu-" + t + ("-tsan" if san else ""), "ok": ok})
                if not ok:
                    runs[-1]["detail"] = rec
                    break
            if not runs[-1]["ok"]:
                break
    summary = {"test": "core_vpci_host", "ok": all(x["ok"] for x in runs), "runs": runs, "checks_sum": checks}
    print(json.dumps(summary))
    return 0 if summary["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
