#!/usr/bin/env python3
"""Core-side split of the native page-fault path. Requires a blob built with
LKL_FAULT_SPLIT and native fault aggregates (profile mask bit 2 or BOOT --perf).

Per configuration: us per fault of the kernel's queue (lease acquire), bind (switch_to_host_task, lease held), lease-held body, release (park + lease put),
the native hook phases (entry -> Linux call, the Linux call, after it -> before return to user mode), the contended share and the sleeping hand-off latency,
the queue histogram, and the application's us/page; "outside" = app us/page minus the native hook (pre + the whole Linux call + post; the Linux call = queue + bind + lease body + release + resume tail) (hardware trap, trap() prologue, iret, scheduler).

usage: fault_split.py SLOT [--guest-port P] [--tsc-mhz M] [--mib 25] [--rounds 10] --cfg LABEL='/tmp/shm_touch_mt anon 25 2 10' ...
"""
import argparse
import re
import sys
sys.path.insert(0, __file__.rsplit('/', 1)[0])
from fault_profile import guest, snap  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('slot', type=int)
    ap.add_argument('--guest-port', type=int)
    ap.add_argument('--tsc-mhz', type=float)
    ap.add_argument('--mib', default='25')
    ap.add_argument('--rounds', default='10')
    ap.add_argument('--modes', default='anon,shared')
    ap.add_argument('--threads', default='1,2,4')
    ap.add_argument('--cfg', action='append', default=[])
    a = ap.parse_args()
    port = a.guest_port or int(f'23{a.slot}2')
    mhz = a.tsc_mhz or float(re.search(r'cpu MHz\s*:\s*([0-9.]+)', guest(port, 'grep -m1 "cpu MHz" /proc/cpuinfo')).group(1))
    us = lambda c: c / mhz
    cfgs = [tuple(c.split('=', 1)) for c in a.cfg] or [(f'{m} {t}thr', f'/tmp/shm_touch_mt {m} {a.mib} {t} {a.rounds}') for m in a.modes.split(',') for t in a.threads.split(',')]
    print(f'# TSC {mhz:.1f} MHz; us per fault unless noted')
    print('config | faults | app/page | queue | bind | lease body | release | tail | kernel total | nat pre | nat ext | nat post | outside | contended% | handoff us (per contended) | queue hist (log2 cycles: count)')
    for label, cmd in cfgs:
        b = snap(a.slot)
        outl = [l for l in guest(port, cmd).strip().splitlines() if l.startswith('SHM_TOUCH')]
        e = snap(a.slot)
        d = {k: e[k] - b[k] for k in e if isinstance(e[k], int) and k.startswith('fault_')}
        h = [x - y for x, y in zip(e['fault_queue_hist'], b['fault_queue_hist'])]
        n = max(d['fault_calls'], 1)
        pages = sum(int(re.search(r'pages_touched=(\d+)', l).group(1)) for l in outl)
        app = sum(float(re.search(r'us_per_page=([0-9.]+)', l).group(1)) for l in outl) / len(outl)
        q, bi, rel, body = (us(d[k]) / n for k in ('fault_queue_cycles', 'fault_bind_cycles', 'fault_release_cycles', 'fault_lease_cycles'))
        tail, ktot = us(d['fault_tail_cycles']) / n, us(d['fault_total_cycles']) / n
        nn = max(d['fault_native_calls'], 1)
        pre, ext, post = (us(d[k]) / nn for k in ('fault_native_pre_cycles', 'fault_native_ext_cycles', 'fault_native_post_cycles'))
        per_page = n / max(pages, 1)
        outside = app - per_page * (pre + ext + post) if d['fault_native_calls'] else float('nan')
        cont = 100.0 * d['fault_contended_calls'] / n
        ho = us(d['fault_handoff_cycles']) / max(d['fault_handoff_calls'], 1)
        hist = ' '.join(f'{i}:{c}' for i, c in enumerate(h) if c)
        print(f'{label} | {d["fault_calls"]} | {app:.2f} | {q:.2f} | {bi:.2f} | {body:.2f} | {rel:.2f} | {tail:.2f} | {ktot:.2f} | {pre:.2f} | {ext:.2f} | {post:.2f} | {outside:.2f} | {cont:.1f} | {ho:.2f} | {hist}')


if __name__ == '__main__':
    main()
