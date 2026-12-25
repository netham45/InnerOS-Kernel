#!/usr/bin/env python3
"""Failing mutants of the snapshot retirement path of the virtio-gpu device (core/dev/dev_gpu_virgl.inc): each one breaks one rule in a private tree and the retirement
tests of tests/core_gpu_host.py MUST then fail on a check (a build error or a timeout does not count).  The unmodified tree must pass these tests first.

  submits_parked       the context's later submits park behind a pending detach proof again (the old order: a context that detaches and submits never overlaps)
  pending_as_done      a PENDING proof reply is taken for the proof: the guest is answered while the renderer still has work that reads the resource
  list_pending_as_done the same for an entry of a detach list
  importer_skipped     the owner's final release does not ask an importing context for its reference before it goes ahead

Usage: tests/core_gpu_retire_mutants.py [-j N] [name ...]"""
import argparse, concurrent.futures, json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VIRGL = "core/dev/dev_gpu_virgl.inc"
TESTS = ["retire_snapshot_later_submits", "retire_snapshot_unref_in_place", "retire_snapshot_many_while_submitting", "retire_detach_list", "retire_stage_timers"]

MUTANTS = {
    "submits_parked": [(VIRGL, "           qr != NULL && qr->kind == GRK_3D && !qr->virgl_blob;\n}", "           0 && qr != NULL && qr->kind == GRK_3D && !qr->virgl_blob;\n}")],
    "pending_as_done": [(VIRGL, "        if (status == VT_PROOF_PENDING) {\n            u32 shift", "        if (status == VT_PROOF_PENDING && 0) {\n            u32 shift")],
    "list_pending_as_done": [(VIRGL, "const u64 done = r[4] | (u64)r[5] << 32, refused = r[6]", "const u64 done = ~0ull, refused = r[6]")],
    "importer_skipped": [(VIRGL, "                have_import = 1;\n                retire_send(g, j, c, VT_RET_REF, r->srv_id != 0 ? r->srv_id : r->id, now, budget);",
                          "                (void)budget;")],
}


def run(tree):
    """Returns (verdict, detail) over the retirement tests: pass / fail / build / timeout / error."""
    for t in TESTS:                  # the first check that fails is enough: a later test may wait for ever on a broken tree
        r = subprocess.run([sys.executable, "tests/core_gpu_host.py", "--only", t, "--timeout", "120"], cwd=tree, capture_output=True, text=True)
        try:
            rec = json.loads(r.stdout.strip().splitlines()[-1])
        except Exception:
            return "error", r.stdout[-300:] + r.stderr[-300:]
        if rec["build_exit"] != 0:
            return "build", rec["build_stderr"][-600:]
        run = rec["runs"][0]
        if run["timed_out"]:
            return "timeout", t
        if run["exit"] != 0:
            return "fail", t + ": " + "; ".join(x for x in run["stderr_failures"] if x.startswith("FAIL"))[:200]
    return "pass", ""


def one(name):
    with tempfile.TemporaryDirectory(prefix="gpu-retire-mut-", dir=os.path.join(ROOT, "build")) as tree:
        for d in ("core", "tests", os.path.join("kernel", "arch", "lkl", "include")):
            shutil.copytree(os.path.join(ROOT, d), os.path.join(tree, d), symlinks=True)
        os.makedirs(os.path.join(tree, "build"), exist_ok=True)
        for f, old, new in MUTANTS[name]:
            p = os.path.join(tree, f)
            s = open(p).read()
            if s.count(old) != 1:
                return name, "BAD-MUTANT", "%s: anchor found %d times" % (f, s.count(old))
            open(p, "w").write(s.replace(old, new))
        verdict, detail = run(tree)
    return name, verdict, detail


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-j", type=int, default=1)
    ap.add_argument("names", nargs="*")
    a = ap.parse_args()
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    names = a.names or list(MUTANTS)
    v, d = run(ROOT)
    print("baseline %s" % v, flush=True)
    if v != "pass":
        print(d)
        return 2
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        for name, verdict, detail in ex.map(one, names):
            ok = verdict == "fail"
            bad += 0 if ok else 1
            print("%-20s %s%s" % (name, "KILLED" if ok else "SURVIVED(" + verdict + ")", "" if not detail else "\n    " + detail.replace("\n", "\n    ")), flush=True)
    print("%d mutants, %d not killed" % (len(names), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
