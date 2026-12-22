#!/usr/bin/env python3
"""The clock reads the host makes without a CPU lease (kernel/arch/lkl/kernel/time.c), run while the timekeeper is being updated.

ktime_get() then spins with cpu_relax(), which on a thread that is not Linux's faults in the host kernel (a PS5 kernel crash).  The real functions are
compiled against a model of that moment: the spinning readers abort, the NMI-safe ones answer.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

SOURCE = (Path(__file__).resolve().parents[1] / 'kernel/arch/lkl/kernel/time.c').read_text()

MODEL = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint64_t u64;
#define READ_ONCE(x) (x)
enum { SYSTEM_BOOTING, SYSTEM_RUNNING };
static int system_state = SYSTEM_RUNNING;
static u64 clock_origin_ns;
static u64 host_now = 1000;
static u64 lkl_fast_time(void) { return host_now += 10; }
static u64 spins(const char *who) { fprintf(stderr, "%s spins on the update: cpu_relax() on a host thread\n", who); abort(); }
static u64 ktime_get_ns(void) { return spins("ktime_get_ns"); }
static u64 ktime_get_real_ns(void) { return spins("ktime_get_real_ns"); }
static u64 ktime_get_mono_fast_ns(void) { return 400; }
static u64 ktime_get_real_fast_ns(void) { return 900; }
'''

MAIN = r'''
int main(void)
{
    u64 out[2];

    if (lkl_guest_monotonic_ns() != 400)
        return 1;
    lkl_pf_guest_clocks(out);
    if (out[0] != 400 || out[1] != 900)
        return 2;
    if (lkl_guest_clock_origin_ns() != 1015 - 400)    /* the midpoint of the two host readings, minus the guest's */
        return 3;
    return 0;
}
'''


def function(name):
    match = re.search(r'^[\w ]*\b%s\([^;{]*\)\n\{\n.*?\n\}\n' % name, SOURCE, re.M | re.S)
    assert match, name + ' not found'
    return match.group(0)


def main():
    body = ''.join(function(n) for n in ('lkl_pf_guest_clocks', 'lkl_guest_clock_origin_ns', 'lkl_guest_monotonic_ns'))
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = Path(tmp) / 't.c', Path(tmp) / 't'
        src.write_text(MODEL + body + MAIN)
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-Wall', '-Werror', '-Wno-unused-function', '-o', str(exe), str(src)], check=True)
        rc = subprocess.run([str(exe)]).returncode
    print('PASS' if rc == 0 else 'FAIL rc=%d' % rc)
    return 1 if rc else 0


if __name__ == '__main__':
    sys.exit(main())
