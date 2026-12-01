#!/usr/bin/env python3
"""tools/lklctl/lklctl.c must parse.  lklctl is built only on FreeBSD (it includes <sys/sysctl.h>), so a syntax
error in it is invisible to every Linux host test and surfaces as a failed VM setup (04d2f873: an unescaped quote
in the usage() string).  This test syntax-checks the real source with minimal FreeBSD header stubs.
The second half proves the check detects the 04d2f873 defect by compiling a copy with a bare
double quote inside a string literal and requiring a diagnostic.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "tools", "lklctl", "lklctl.c")
INCLUDES = ["core/include", "include", "src/lkl", "host/freebsd", "core/host", "core/net", "core/mm", "tools/lklctl"]


def syntax_errors(source, stub_dir):
    cmd = ["gcc", "-fsyntax-only", "-std=gnu11", "-w", "-I" + stub_dir] + ["-I" + os.path.join(ROOT, i) for i in INCLUDES] + [source]
    done = subprocess.run(cmd, capture_output=True, text=True)
    return done.returncode, [l for l in done.stderr.splitlines() if "error" in l]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        os.makedirs(os.path.join(tmp, "sys"))
        open(os.path.join(tmp, "sys", "sysctl.h"), "w").close()
        with open(os.path.join(tmp, "sys", "disk.h"), "w") as disk:
            disk.write("#include <sys/ioctl.h>\n#include <sys/types.h>\n"
                       "#define DIOCGMEDIASIZE _IOR('d', 129, off_t)\n")
        rc, errors = syntax_errors(SRC, tmp)
        if rc != 0:
            print("FAIL: lklctl.c does not parse:\n" + "\n".join(errors[:10]))
            return 1
        text = open(SRC).read()
        marker = '"       lklctl spawn [--console] PATH [ARG ...]\\n"'
        if marker not in text:
            print("FAIL: self-test anchor (the usage() spawn line) is gone; update this test")
            return 1
        for code in ('else if (!strcmp(argv[n], "--tail")) observer.cursor = UINT64_MAX;',
                     'else if (!strcmp(argv[n], "--poll-us") && ++n < argc)',
                     'if (value < 100 || value > 1000000) usage();',
                     'unsigned poll_us = 100000;', 'usleep(poll_us);'):
            if code not in text:
                print("FAIL: log follower's tail cursor or bounded poll cadence missing: " + code)
                return 1
        damaged = os.path.join(tmp, "lklctl_damaged.c")
        # the 04d2f873 defect class: a bare quote inside a string literal
        open(damaged, "w").write(text.replace(marker, '"       lklctl spawn [--console] "PATH" [ARG ...]\\n"', 1))
        rc, errors = syntax_errors(damaged, tmp)
        if rc == 0 or not errors:
            print("FAIL: the check did not detect a bare quote inside a usage string")
            return 1
    print("OK: lklctl.c parses; the check detects an unescaped quote in a string literal")
    return 0


if __name__ == "__main__":
    sys.exit(main())
