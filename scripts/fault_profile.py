#!/usr/bin/env python3
"""Per-phase accounting of the native page-fault path on an idle LKL guest.

For every configuration (mode x threads) it takes `lklctl snapshot ext-user` on the BSD host before and after running fixtures/shm_touch_mt in the guest
and prints, per fault: lease queueing wait, lease-held total, handle_mm_fault (Linux: page allocation + zeroing), project_fault_page (core/pmap), and the
remainder (entry/exit, mmap_lock, find_vma, signals), in microseconds, plus the wall us/page seen by the application.

usage: fault_profile.py SLOT [--guest-port PORT] [--tsc-mhz MHZ] [--mib 25] [--rounds 10] [--modes anon,shared,shared_rd] [--threads 1,2]
The counters are cumulative TSC cycles (kernel/arch/lkl/include/asm/ext_user.h struct lkl_ext_user_fault_profile); run it on an otherwise idle guest.
"""
import argparse
import json
import re
import subprocess
import sys

KEY = '/home/netham45/lkl-freebsd/vm/id_ed25519'
SSH = ['-o', 'BatchMode=yes', '-i', KEY, '-o', 'IdentitiesOnly=yes', '-J', 'kvmhost', '-o', 'StrictHostKeyChecking=no',
       '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR']


def bsd(slot, cmd):
    return subprocess.run(['ssh', '-p', f'23{slot}0', *SSH, 'root@127.0.0.1', cmd], capture_output=True, text=True, check=True).stdout


def guest(port, cmd):
    return subprocess.run(['ssh', '-T', '-p', str(port), *SSH, 'ubuntu@127.0.0.1', cmd], capture_output=True, text=True, check=True).stdout


def snap(slot):
    out = bsd(slot, 'cd /home/builder/lkl-kernel && ./tools/lklctl/lklctl snapshot ext-user /tmp/fp.json >/dev/null 2>&1; cat /tmp/fp.json')
    return json.loads(out.splitlines()[0])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('slot', type=int)
    ap.add_argument('--guest-port', type=int)
    ap.add_argument('--tsc-mhz', type=float)
    ap.add_argument('--mib', default='25')
    ap.add_argument('--rounds', default='10')
    ap.add_argument('--modes', default='anon,shared,shared_rd')
    ap.add_argument('--threads', default='1,2')
    ap.add_argument('--knob', default='', help='comma list of /proc/lkl_faultaround values to run the whole matrix under (blobs with fault-around/prefault only), e.g. 0,1,3')
    ap.add_argument('--custom', action='append', default=[], help="LABEL=guest shell command whose output ends with a SHM_TOUCH line per process (e.g. 'two-procs=/tmp/shm_touch_mt anon 25 1 10 & /tmp/shm_touch_mt anon 25 1 10 & wait'); replaces --modes/--threads")
    a = ap.parse_args()
    port = a.guest_port or int(f'23{a.slot}2')
    mhz = a.tsc_mhz
    if not mhz:
        m = re.search(r'cpu MHz\s*:\s*([0-9.]+)', guest(port, 'grep -m1 "cpu MHz" /proc/cpuinfo'))
        mhz = float(m.group(1)) if m else 0.0
    if mhz <= 0:
        sys.exit('cannot determine the TSC frequency; pass --tsc-mhz')
    us = lambda cycles: cycles / mhz
    print(f'# TSC {mhz:.1f} MHz; guest idle load: {guest(port, "cat /proc/loadavg").strip()}')
    print('mode threads | faults pages | app us/page | wait us | lease us (mm_fault | project | other) | write/file/retry | cycles/fault total')
    configs = [(label, cmd) for label, cmd in (c.split('=', 1) for c in a.custom)] or [(f'{m} {t}', f'/tmp/shm_touch_mt {m} {a.mib} {t} {a.rounds}') for m in a.modes.split(',') for t in a.threads.split(',')]
    knobs = a.knob.split(',') if a.knob else ['']
    for knob in knobs:
      if knob:
        guest(port, f'echo {knob} | sudo tee /proc/lkl_faultaround >/dev/null')
        print(f'## /proc/lkl_faultaround = {knob}')
      for label, cmd in configs:
        if True:
            before = snap(a.slot)
            outl = [l for l in guest(port, cmd).strip().splitlines() if l.startswith('SHM_TOUCH')]
            line = outl[-1]
            if len(outl) > 1:
                print('   per-process: ' + ' | '.join(re.search(r'us_per_page=([0-9.]+)', l).group(1) + ' us/page' for l in outl))
            mode, th = label, ''
            after = snap(a.slot)
            d = {k: after[k] - before[k] for k in after if isinstance(after[k], int) and k.startswith('fault_')}
            n = max(d['fault_calls'], 1)
            pages = sum(int(re.search(r'pages_touched=(\d+)', l).group(1)) for l in outl)
            app = sum(float(re.search(r'us_per_page=([0-9.]+)', l).group(1)) for l in outl) / len(outl)
            wait, lease = us(d['fault_wait_cycles']) / n, us(d['fault_lease_cycles']) / n
            mmf, prj = us(d['fault_mm_fault_cycles']) / n, us(d['fault_project_cycles']) / n
            print(f'{mode:24s} | {d["fault_calls"]:7d} {pages:7d} | {app:6.2f} | {wait:6.2f} | {lease:6.2f} ({mmf:5.2f} | {prj:5.2f} | {lease - mmf - prj:5.2f}) | '
                  f'{d["fault_write_calls"]}/{d["fault_file_calls"]}/{d["fault_retries"]} | {(d["fault_wait_cycles"] + d["fault_lease_cycles"]) / n:.0f}')
            if 'fault_class_calls' in after:
                dc = lambda k, i: after[k][i] - before[k][i]
                print(f'{"":24s}   around: {dc("fault_class_calls", 6)} calls {dc("fault_class_blocks", 6)} pages {us(dc("fault_class_cycles", 6)):.0f} us | prefault: {dc("fault_class_calls", 7)} runs {dc("fault_class_blocks", 7)} pages {us(dc("fault_class_cycles", 7)):.0f} us')


if __name__ == '__main__':
    main()
