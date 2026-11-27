#!/usr/bin/env python3
"""Build and run the virtio-balloon host tests (core/dev/dev_balloon.c + LKL_CTL_BALLOON; docs/PS5_GPU_BALLOON.md).

The suite is core/dev/test/dev_balloon_host.inc (included by core/dev/test/dev_blk_host.c, built with -DBALLOON_ONLY here): the real device on the real virtio-mmio transport, a fake guest that behaves
like the stock Linux driver (follows the target, inflates <= 256 pages per buffer, deflates LIFO and waits for the host's acknowledgement before it frees, answers statistics requests) and a fake
gpud (shadow ownership, pattern in every lent page, verified before PUT).  It counts violations of the ownership rules: a deflate acknowledged while a window is lent, a window lent twice, a lent
window with a page the guest does not hold, a lent page overwritten, a touch of a window the controller does not own.

  tests/core_balloon_host.py                     the suite against the real source (exit 0 = all checks passed)
  tests/core_balloon_host.py --tsan | --asan     the same under a sanitizer
  tests/core_balloon_host.py --mutants           every MUTANT below must FAIL the suite (a mutant that passes = the suite does not guard that rule: exit 1)
  tests/core_balloon_host.py --mutants --only NAME

Writes build/core-balloon-host/result.json (real exit statuses, timed_out flags, the program's last line, the mutant verdicts).
"""
import argparse, glob, json, os, shutil, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-balloon-host")
DEV = os.path.join(ROOT, "core", "dev")

# (name, what rule it breaks, [(old, new[, count])...], extra cc flags)
MUTANTS = [
    ("lend_lent_window", "one owner: GET may return a window that is already lent",
     [("        if (d->win[i].state == W_BALLOONED && !(d->win[i].flags & BL_WF_UNLENDABLE))\n            d->scratch[m++] = i;\n    bl_sort_seq(d, m, 1);",
       "        if (d->win[i].state >= W_BALLOONED && !(d->win[i].flags & BL_WF_UNLENDABLE))\n            d->scratch[m++] = i;\n    bl_sort_seq(d, m, 1);")], []),
    ("ack_deflate_before_put", "release before ack: a deflate buffer is completed while the controller still owns a window of it",
     [("    if (p == NULL)\n        bl_complete(&req, 1);\n}", "    bl_complete(&req, 1);\n}"),
      ("    bl_complete(done, ndone);                   /* the guest may free", "    (void)done; (void)ndone;                    /* the guest may free")], []),
    ("deflate_ack_after_timeout", "a deflate that waits for a lent window is acknowledged anyway after a while",
     [("    struct dev_vreq *st = NULL;\n    u64 avail, safe, keep_pages, idle_pages, cand, shrink;\n    int pressure = 0;\n",
       "    struct dev_vreq *st = NULL;\n    u64 avail, safe, keep_pages, idle_pages, cand, shrink;\n    int pressure = 0;\n    {\n        u32 s;\n\n        for (s = 0; s < BL_QUEUE_NUM; s++)\n            if (d->pend_used[s] && now - d->pend[s].t0_ms >= 30) {\n                struct dev_vreq *r = d->pend[s].req;\n\n                d->pend_used[s] = 0;\n                d->npend--;\n                lkl_host_hlock_unlock(d->lock);\n                bl_complete(&r, 1);\n                lkl_host_hlock_lock(d->lock);\n            }\n    }\n")], []),
    ("deflate_clears_lent_window", "nothing lent is cleared: a deflate of a lent window is applied at once",
     [("        if (x->state >= W_LENT) {\n            x->state = W_REVOKING;", "        if (0) {\n            x->state = W_REVOKING;")], []),
    ("put_of_unheld_window", "PUT of a window that is not lent is accepted",
     [("            if (d->win[w + b].state < W_LENT)\n                e = LKL_ENOENT;", "            if (0)\n                e = LKL_ENOENT;")], []),
    ("put_does_not_clear_deflated_pages", "PUT releases a revoked window but leaves its deflated pages in the books",
     [("                    bl_page_clear(d, v);        /* the window", "                    (void)v;                    /* the window")], []),
    ("floor_not_enforced", "GET raises the target below the guest's free-memory floor",
     [("            if (extra != 0 && (avail < bl_cfg.floor || avail - bl_cfg.floor < extra * BL_PAGE)) {", "            if (0) {")], []),
    ("pressure_not_detected", "availability below the floor is never noticed",
     [("    if (bl_avail_eff(d, &avail) && avail < bl_cfg.floor)\n        pressure = 1;\n    if (d->inflated == 0", "    if (bl_avail_eff(d, &avail) && avail < bl_cfg.floor)\n        pressure = 0;\n    if (d->inflated == 0")], []),
    ("stale_statistics_accepted", "an old statistics snapshot is trusted",
     [("    return !d->st_have || now - d->st_ts_ms > max_age;", "    return !d->st_have;")], []),
    ("lend_window_with_a_missing_page", "a window one page short of whole is treated as whole",
     [("                if (x->count == BL_WIN_PAGES)\n                    bl_win_whole(d, w);", "                if (x->count >= BL_WIN_PAGES - 1)\n                    bl_win_whole(d, w);")], []),
    ("relax_ignores_lent_windows", "the target is lowered by all idle pages although the guest's LIFO deflate would reach a lent window",
     [("    if (s->lent == 0)\n        return d->inflated;", "    if (1)\n        return d->inflated;")], []),
    ("relax_counts_old_dust_as_newest", "dust that is OLDER than a lent window is treated as the newest pages: the guest's LIFO deflate then reaches the lent window",
     [("d->win[i].count != 0 && d->win[i].first > newest)", "d->win[i].count != 0 && (d->win[i].first > newest || d->win[i].count < 512))")], []),
    ("lend_newest_first", "GET hands out the newest idle windows (the ones the guest deflates first)",
     [("    bl_sort_seq(d, m, 1);\n    n = m < nwant ? m : nwant;", "    bl_sort_seq(d, m, 0);\n    n = m < nwant ? m : nwant;")], []),
    ("inflate_pfn_unchecked", "a PFN outside guest RAM is used as an index",
     [("    if (pfn - d->base_pfn >= d->ram_pages)\n        return 0;\n", "")], []),
    ("double_inflate_counted", "a page inflated twice is counted twice",
     [("                if (bl_bit_get(x, b)) {\n                    d->stat[LKL_BALLOON_ST_BAD_INFLATE]++;", "                if (0) {\n                    d->stat[LKL_BALLOON_ST_BAD_INFLATE]++;")], []),
    ("page_cleared_twice_when_two_buffers_wait", "a page named by two waiting deflate buffers is cleared twice: the books drift",
     [("    if (!bl_bit_get(x, bl_bit_of(d, pfn))) {        /* named by two waiting buffers: cleared once */", "    if (0) {        /* named by two waiting buffers: cleared once */")], []),
    ("put_ignores_pins", "PUT releases a window an exported pool still maps",
     [("            else if (d->win[w + b].pin != 0 && e == 0)\n                e = LKL_EBUSY;", "            else if (0)\n                e = LKL_EBUSY;")], []),
    ("pin_of_unlent_window", "a pool pins a window that is not lent (the guest's own memory)",
     [("        if (d->win[w + i].state != W_LENT || (d->win[w + i].flags & BL_WF_ORPHAN) || d->win[w + i].pin == 0xffffu)", "        if ((d->win[w + i].flags & BL_WF_ORPHAN) || d->win[w + i].pin == 0xffffu)")], []),
    ("run_spans_a_physical_gap", "a run joins windows whose frames are not physically consecutive (the controller maps it as one extent)",
     [("bl_win_pa(d, idx[i]) == 0 || out[r - 1].pa + out[r - 1].len == bl_win_pa(d, idx[i])", "1")], []),
    ("epoch_not_bumped_at_halt", "HALT does not change the epoch: a controller keeps using its stale table",
     [("    bl_cfg.epoch++;\n    bl_shutdown(&d->dev);", "    bl_shutdown(&d->dev);")], []),
    ("epoch_not_bumped_at_boot", "BOOT does not change the epoch",
     [("    bl_cfg.epoch++;\n    __atomic_store_n(&bl_closing, 0, __ATOMIC_SEQ_CST);", "    __atomic_store_n(&bl_closing, 0, __ATOMIC_SEQ_CST);")], []),
    ("reset_forgets_lent_windows", "a device reset clears windows that are still lent",
     [("        if (x->state >= W_LENT) {\n            x->flags |= BL_WF_ORPHAN;", "        if (0) {\n            x->flags |= BL_WF_ORPHAN;")], []),
    ("halt_does_not_wake_waiters", "HALT does not wake a GET that waits for the guest",
     [("    __atomic_store_n(&d->stopping, 1, __ATOMIC_SEQ_CST);\n    bl_notify(d, 0);", "    __atomic_store_n(&d->stopping, 1, __ATOMIC_SEQ_CST);")], []),
    ("halt_does_not_wait_for_ctl_callers", "teardown frees the device under a ctl caller",
     [("    while (__atomic_load_n(&bl_users, __ATOMIC_SEQ_CST) != 0) {", "    while (0) {")], ["-fsanitize=address", "-fno-omit-frame-pointer"]),
]


def cc_base(args, extra):
    cc = ["gcc", "-std=gnu11", "-O1", "-g", "-DLKL_DEV_TEST", "-DBALLOON_ONLY", "-Wno-unused-function", "-w",
          "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "core", "host"), "-I" + DEV,
          "-I" + os.path.join(ROOT, "core", "bridge"), "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if args.tsan:
        cc.append("-fsanitize=thread")
    if args.asan:
        cc += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    return cc + extra


def compile_obj(cc, src, obj):
    r = subprocess.run(cc + ["-c", src, "-o", obj], capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stderr[-4000:])
        raise SystemExit("compile failed: " + src)


def build(args, tag, balloon_src, extra, objs_cache):
    work = os.path.join(OUT, tag)
    os.makedirs(work, exist_ok=True)
    cc = cc_base(args, extra)
    objs = []
    for name, src in objs_cache["srcs"]:
        o = os.path.join(objs_cache["dir"], os.path.basename(src) + ".o")
        objs.append(o)
    bo = os.path.join(work, "dev_balloon.o")
    compile_obj(cc, balloon_src, bo)
    exe = os.path.join(work, "suite")
    r = subprocess.run(cc + objs + [bo, "-lpthread", "-o", exe], capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stderr[-4000:])
        raise SystemExit("link failed: " + tag)
    return exe


def run(exe, args, timeout):
    cmd = (["setarch", "-R", exe] if args.tsan else [exe])
    t0 = time.time()
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        rc, out, err, to = r.returncode, r.stdout, r.stderr, False
    except subprocess.TimeoutExpired as e:
        rc, out, err, to = -9, "", "", True
    fails = [l for l in err.splitlines() if l.startswith("FAIL")]
    return dict(exit=rc, timed_out=to, seconds=round(time.time() - t0, 2), last=out.strip().splitlines()[-1:], fail_lines=fails[:6], nfail=len(fails))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--mutants", action="store_true")
    ap.add_argument("--only", default=None)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--jobs", type=int, default=6)
    args = ap.parse_args()
    suffix = "_tsan" if args.tsan else "_asan" if args.asan else ""
    global OUT
    OUT = OUT + suffix
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    # everything but dev_balloon.c is compiled once
    srcs = [("host_ft", os.path.join(ROOT, "core", "host", "host_ft.c"))]
    srcs += [(os.path.basename(p), p) for p in sorted(glob.glob(os.path.join(DEV, "dev_*.c"))) if not p.endswith("dev_balloon.c")]
    srcs += [("host_mw", os.path.join(ROOT, "core", "host", "host_mw.c")), ("harness", os.path.join(DEV, "test", "dev_blk_host.c"))]
    objdir = os.path.join(OUT, "obj")
    os.makedirs(objdir)
    cc = cc_base(args, [])
    with ThreadPoolExecutor(args.jobs) as ex:
        list(ex.map(lambda s: compile_obj(cc, s[1], os.path.join(objdir, os.path.basename(s[1]) + ".o")), srcs))
    cache = dict(srcs=srcs, dir=objdir)
    real_src = os.path.join(DEV, "dev_balloon.c")
    result = dict(real=None, mutants={})
    exe = build(args, "real", real_src, [], cache)
    result["real"] = run(exe, args, args.timeout)
    ok = result["real"]["exit"] == 0 and not result["real"]["timed_out"]
    print("real source: exit %d%s %s" % (result["real"]["exit"], " TIMEOUT" if result["real"]["timed_out"] else "", " ".join(result["real"]["last"])))
    for l in result["real"]["fail_lines"]:
        print("   " + l)
    survived = []
    if args.mutants:
        text = open(real_src).read()
        todo = [m for m in MUTANTS if args.only in (None, m[0])]
        if not todo:
            raise SystemExit("no such mutant: " + str(args.only))

        def one(m):
            name, rule, edits, extra = m
            t = text
            for e in edits:
                old, new = e[0], e[1]
                if t.count(old) != 1:
                    return name, dict(error="pattern does not match exactly once: %r (%d)" % (old[:70], t.count(old)))
                t = t.replace(old, new)
            work = os.path.join(OUT, "m_" + name)
            os.makedirs(work, exist_ok=True)
            src = os.path.join(work, "dev_balloon.c")
            open(src, "w").write(t)
            a2 = argparse.Namespace(**vars(args))
            try:
                exe = build(a2, "m_" + name, src, extra, cache)
            except SystemExit as e:
                return name, dict(error=str(e))
            r = run(exe, a2, args.timeout)
            r["rule"] = rule
            r["killed"] = r["exit"] != 0 or r["timed_out"]
            return name, r

        with ThreadPoolExecutor(max(1, args.jobs // 2)) as ex:
            for name, r in ex.map(one, todo):
                result["mutants"][name] = r
                if "error" in r:
                    print("MUTANT %-38s ERROR %s" % (name, r["error"]))
                    survived.append(name)
                else:
                    print("MUTANT %-38s %s (exit %d, %d failing checks) %s" % (name, "killed" if r["killed"] else "SURVIVED", r["exit"], r["nfail"], r["fail_lines"][:1]))
                    if not r["killed"]:
                        survived.append(name)
        print("%d mutants, %d survived" % (len(todo), len(survived)))
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(result, f, indent=1)
    sys.exit(0 if ok and not survived else 1)


if __name__ == "__main__":
    main()
