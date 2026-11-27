#!/usr/bin/env python3
"""Append-only check of struct lkl_snap_ext_user (LKL_SNAP_EXT_USER, record version 1) across releases.

The record keeps LKL_SNAP_EXT_USER_VERSION 1 and grows only at the END; a consumer built against an older header must read every field it knows at the same
offset from a newer record (it learns the available length from the record's own `size`).  This test extracts the struct from each listed git revision plus
the working tree, compiles an offsetof()/sizeof table for it, and requires, for every older layout A and every newer layout B: sizeof(A) <= sizeof(B) and every
field of A (including array fields) at the SAME offset in B.  A field inserted before an existing one, a reorder, or a size shrink fails with the field name.
Exit 0 = pass.  Writes build/core-snap-ext-user-prefix-host/result.json."""
import json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REVS = ["b0011e75a", "d1e708fc1", "HEAD", "WORKTREE"]     # v15.2 seal, v16.1 seal, HEAD (v16.2), live tree
HDR = "core/include/lkl_core_abi.h"

def header(rev):
    if rev == "WORKTREE":
        return open(os.path.join(ROOT, HDR)).read()
    return subprocess.run(["git", "-C", ROOT, "show", f"{rev}:{HDR}"], capture_output=True, text=True, check=True).stdout

def struct_fields(text):
    m = re.search(r"struct lkl_snap_ext_user \{(.*?)\n\};", text, re.S)
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    names = []
    for decl in body.split(";"):
        decl = decl.strip()
        if not decl: continue
        decl = re.sub(r"^lkl_u(32|64)\s+", "", decl)
        for part in decl.split(","):
            n = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)", part)
            if n: names.append(n.group(1))
    return names

def layout(rev, mutate=None):
    text = header(rev)
    if mutate:
        text = mutate(text)
    names = struct_fields(text)
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, "h.h"), "w").write(text)
        src = '#include <stdio.h>\n#include <stddef.h>\n#include "h.h"\nint main(void){printf("__sizeof %zu\\n",sizeof(struct lkl_snap_ext_user));\n' + \
              "".join(f'printf("{n} %zu\\n",offsetof(struct lkl_snap_ext_user,{n}));\n' for n in names) + "return 0;}\n"
        open(os.path.join(d, "t.c"), "w").write(src)
        b = subprocess.run(["gcc", "-w", "-I" + d, os.path.join(d, "t.c"), "-o", os.path.join(d, "t")], capture_output=True, text=True)
        if b.returncode: raise SystemExit(f"{rev}: compile failed: {b.stderr[-400:]}")
        out = subprocess.run([os.path.join(d, "t")], capture_output=True, text=True).stdout.split("\n")
    lay = {}
    for line in out:
        if line.strip():
            k, v = line.split(); lay[k] = int(v)
    return lay

lays = {r: layout(r) for r in REVS}
# negative control: a field INSERTED before an existing one must be caught (the check itself has teeth)
mut = layout("WORKTREE", lambda t: t.replace("lkl_u64 lockless_maps, lockless_switch_violations;", "lkl_u64 inserted_field; lkl_u64 lockless_maps, lockless_switch_violations;", 1))
neg = [k for k, v in lays["HEAD"].items() if k != "__sizeof" and mut.get(k) != v]
if not neg:
    raise SystemExit("negative control failed: an inserted field was not detected")
print("negative control ok: an inserted field shifts", len(neg), "existing fields (first:", neg[0] + ")")
res = []
for i, a in enumerate(REVS):
    for b in REVS[i + 1:]:
        la, lb = lays[a], lays[b]
        bad = []
        if la["__sizeof"] > lb["__sizeof"]: bad.append(f"size shrank {la['__sizeof']} -> {lb['__sizeof']}")
        for k, v in la.items():
            if k != "__sizeof" and lb.get(k) != v: bad.append(f"{k}: {v} -> {lb.get(k)}")
        res.append({"older": a, "newer": b, "older_size": la["__sizeof"], "newer_size": lb["__sizeof"], "ok": not bad, "problems": bad[:8]})
os.makedirs(os.path.join(ROOT, "build", "core-snap-ext-user-prefix-host"), exist_ok=True)
json.dump({"sizes": {r: l["__sizeof"] for r, l in lays.items()}, "pairs": res}, open(os.path.join(ROOT, "build", "core-snap-ext-user-prefix-host", "result.json"), "w"), indent=1)
print("sizes:", {r: l["__sizeof"] for r, l in lays.items()})
for r in res:
    print(("ok   " if r["ok"] else "FAIL ") + f"{r['older']} ({r['older_size']} B) is a prefix of {r['newer']} ({r['newer_size']} B)" + ("" if r["ok"] else " " + "; ".join(r["problems"])))
sys.exit(0 if all(r["ok"] for r in res) else 1)
