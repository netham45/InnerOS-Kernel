#!/usr/bin/env python3
"""Symbolize the "core: LEAK" lines that lkl_host_fini() writes into the log ring of a test blob (LKL_CORE_TEST=1).

    lklctl logs ... | scripts/core-leak-symbolize.py --elf build/core-test/lkl-core.elf [LOGFILE]

Each line:  core: LEAK p=<ptr> n=<size> k=<kind> a=<addr> b=<addr> ref=<addr of host_kmalloc_at>
  a    call site inside the host layer that allocated (the function calling host_kmalloc, or host_obj_alloc_at)
  b    the return address of that function: for host ops (sem/mutex/tls/mem) the Linux or core code that called the op
  ref  runtime address of host_kmalloc_at; the difference to the ELF symbol undoes the load relocation
Kinds: 0 plain host_kmalloc, 2 sem, 3 mutex, 4 tls key, 5 mem_alloc (host_obj kinds are 1 + HOST_OBJ_*).
"""
import argparse
import bisect
import re
import subprocess
import sys

KINDS = {0: "kmalloc", 2: "sem", 3: "mutex", 4: "tlskey", 5: "mem_alloc"}
LINE = re.compile(r"core: LEAK p=(0x[0-9a-fA-F]+) n=(\d+) k=(\d+) a=(0x[0-9a-fA-F]+) b=(0x[0-9a-fA-F]+) ref=(0x[0-9a-fA-F]+)")


def load_symbols(elf):
    out = subprocess.run(["nm", "-n", "--defined-only", elf], check=True, capture_output=True, text=True).stdout
    addrs, names = [], []
    for ln in out.splitlines():
        parts = ln.split()
        if len(parts) == 3 and parts[1] in "tTwW":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def sym(addrs, names, a):
    i = bisect.bisect_right(addrs, a) - 1
    if i < 0:
        return hex(a)
    return "%s+0x%x" % (names[i], a - addrs[i])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--elf", required=True, help="lkl-core.elf of the blob that produced the log")
    ap.add_argument("log", nargs="?", help="log text (default stdin)")
    args = ap.parse_args()
    addrs, names = load_symbols(args.elf)
    if "host_kmalloc_at" not in names:
        sys.exit("host_kmalloc_at not in the ELF: not a test blob (LKL_CORE_TEST=1)?")
    ref_elf = addrs[names.index("host_kmalloc_at")]
    text = open(args.log).read() if args.log else sys.stdin.read()
    n = 0
    for m in LINE.finditer(text):
        p, size, kind, a, b, ref = m.groups()
        delta = int(ref, 16) - ref_elf
        kind = int(kind)
        print("leak %s size=%s kind=%s alloc_site=%s caller=%s" % (
            p, size, KINDS.get(kind, kind), sym(addrs, names, int(a, 16) - delta), sym(addrs, names, int(b, 16) - delta)))
        n += 1
    print("%d leaked allocation(s)" % n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
