#!/usr/bin/env python3
"""Pin of (LKL_KABI_VERSION, sizeof(struct lkl_kabi)) and (LKL_KIMPORTS_VERSION, sizeof(struct lkl_kimports)) against tests/core_kabi_pins.json.

A change of either table changes its size; the loader and the blob must then disagree on the VERSION (a refusal reported as a version mismatch), not only on
the size.  This test fails when a recorded version now has a different size (bump the version) and when the header version moved without a pin entry (add the
new pair).  Usage: core_kabi_pin_host.py [--self-test]  (the self-test proves the check detects an unbumped size change and a missing pin)."""
import json, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PINS = os.path.join(ROOT, "tests", "core_kabi_pins.json")
PROBE = r'''
#include <stdio.h>
#include "lkl_kabi.h"
#include "lkl_kimports.h"
int main(void) { printf("%u %u %u %u\n", (unsigned)LKL_KABI_VERSION, (unsigned)sizeof(struct lkl_kabi), (unsigned)LKL_KIMPORTS_VERSION, (unsigned)sizeof(struct lkl_kimports)); return 0; }
'''


def probe(include):
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "p.c")
        open(src, "w").write(PROBE)
        exe = os.path.join(d, "p")
        subprocess.run(["gcc", "-std=gnu11", "-I" + include, src, "-o", exe], check=True)
        kv, ks, iv, isz = map(int, subprocess.run([exe], capture_output=True, text=True, check=True).stdout.split())
    return {"kabi": [kv, ks], "kimports": [iv, isz]}


def check(cur, pins):
    errs = []
    for table in ("kabi", "kimports"):
        v, size = cur[table]
        known = {int(k): s for k, s in pins[table].items()}
        if v not in known:
            errs.append("%s: version %d has no pin (add \"%d\": %d to tests/core_kabi_pins.json)" % (table, v, v, size))
        elif known[v] != size:
            errs.append("%s: sizeof is %d but version %d was pinned at %d: the table changed, BUMP LKL_%s_VERSION" % (table, size, v, known[v], table.upper()))
    return errs


def main():
    pins = json.load(open(PINS))
    cur = probe(os.path.join(ROOT, "core", "include"))
    errs = check(cur, pins)
    if "--self-test" in sys.argv:
        bad = {"kabi": [cur["kabi"][0], cur["kabi"][1] + 8], "kimports": cur["kimports"]}      # the LDT_MAX incident: size grew, version did not
        assert check(bad, pins), "an unbumped size change was not detected"
        assert check({"kabi": [cur["kabi"][0] + 1, cur["kabi"][1]], "kimports": cur["kimports"]}, pins), "a missing pin was not detected"
        assert not check(cur, pins) or errs, "self-test inconsistent"
    print(json.dumps({"test": "core_kabi_pin_host", "current": cur, "errors": errs}))
    for e in errs:
        print("FAIL", e, file=sys.stderr)
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
