#!/usr/bin/env python3
"""Report of the PS5 profiling blob's ring lines (core/target/ps5/ps5_prof.c, ps5_ft_stats.c, ps5_mw_stats.c) from a compositor log.

  ps5-prof-report.py LOG [--elf build/ps5core-m3br-final/lkl-core.elf] [--out DIR] [--early W] [--late W]

Reads `ps5: prof`, `ps5: sys`, `ps5: slowsys`, `ps5: slowseg`, `ps5: ph*`, `ps5: ft`, `ps5: mw` lines (the compositor prefixes are stripped) and writes, into DIR:
  folded-W<n>.txt, folded-all.txt   folded stacks (flamegraph.pl input: `class;comm:key;phN;outer;...;inner count`), one per 60 s window and for the whole run
  flame-early.svg, flame-late.svg, flame-all.svg   minimal flame graphs (no external tool needed)
  report.md   per-window class split, top frames early vs late (% of samples), the per-syscall table, the slowest individual stalls with timestamps, function timers, missed wakes.
Addresses in `s=` are relative to lkl_cpu_get; they are resolved with `nm -n` of the ELF (static kernel functions included).  Without --elf raw offsets are printed.
"""
import argparse
import bisect
import collections
import html
import re
import subprocess
import sys
from pathlib import Path

SYSCALLS = {0: 'read', 1: 'write', 2: 'open', 3: 'close', 4: 'stat', 5: 'fstat', 6: 'lstat', 7: 'poll', 8: 'lseek', 9: 'mmap', 10: 'mprotect', 11: 'munmap', 12: 'brk', 13: 'rt_sigaction',
            14: 'rt_sigprocmask', 15: 'rt_sigreturn', 16: 'ioctl', 17: 'pread64', 18: 'pwrite64', 19: 'readv', 20: 'writev', 21: 'access', 22: 'pipe', 23: 'select', 24: 'sched_yield',
            25: 'mremap', 26: 'msync', 28: 'madvise', 32: 'dup', 33: 'dup2', 35: 'nanosleep', 39: 'getpid', 41: 'socket', 42: 'connect', 43: 'accept', 44: 'sendto', 45: 'recvfrom',
            46: 'sendmsg', 47: 'recvmsg', 56: 'clone', 57: 'fork', 58: 'vfork', 59: 'execve', 60: 'exit', 61: 'wait4', 62: 'kill', 72: 'fcntl', 73: 'flock', 74: 'fsync', 78: 'getdents',
            79: 'getcwd', 82: 'rename', 83: 'mkdir', 87: 'unlink', 89: 'readlink', 96: 'gettimeofday', 97: 'getrlimit', 102: 'getuid', 202: 'futex', 203: 'sched_setaffinity',
            204: 'sched_getaffinity', 217: 'getdents64', 218: 'set_tid_address', 228: 'clock_gettime', 230: 'clock_nanosleep', 231: 'exit_group', 232: 'epoll_wait', 233: 'epoll_ctl',
            257: 'openat', 262: 'newfstatat', 270: 'pselect6', 271: 'ppoll', 281: 'epoll_pwait', 288: 'accept4', 290: 'eventfd2', 291: 'epoll_create1', 293: 'pipe2', 302: 'prlimit64',
            318: 'getrandom', 332: 'statx', 334: 'rseq', 435: 'clone3', 439: 'faccessat2', 512: 'other/ia32', 513: 'FAULT', 514: 'other-entry'}
KEYS = {512: 'FAULT', 513: 'EXTOTHER', 514: 'KTHREAD', 515: 'IDLE', 516: 'BIND', 517: 'IMPORT', 518: 'EXPORT', 519: 'UNBIND'}
PREFIX = re.compile(r'^\[(\d+) ms\] ')


def clean(line):
    m = PREFIX.match(line)
    t = int(m.group(1)) / 1000.0 if m else 0.0
    i = line.find('ps5: ')
    return (t, line[i:].rstrip('\n')) if i >= 0 else (t, None)


class Syms:
    def __init__(self, elf):
        self.addrs, self.names, self.base = [], [], 0
        if not elf:
            return
        out = subprocess.run(['nm', '-n', '--defined-only', str(elf)], capture_output=True, text=True).stdout
        for line in out.splitlines():
            p = line.split()
            if len(p) == 3 and p[1] in 'tTwWiI':
                self.addrs.append(int(p[0], 16))
                self.names.append(p[2])
                if p[2] == 'lkl_cpu_get':
                    self.base = int(p[0], 16)

    def name(self, rel):
        if rel == 0:
            return None
        if not self.addrs:
            return '%+x' % rel
        a = self.base + rel
        i = bisect.bisect_right(self.addrs, a) - 1
        if i < 0 or a - self.addrs[i] > 0x4000:
            return '?%+x' % rel
        return self.names[i]


def keyname(k):
    return KEYS.get(k) or SYSCALLS.get(k) or str(k)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log', type=Path)
    ap.add_argument('--elf', type=Path)
    ap.add_argument('--out', type=Path, default=Path('prof-report'))
    ap.add_argument('--early', type=int, default=None)
    ap.add_argument('--late', type=int, default=None)
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    syms = Syms(a.elf)
    windows = collections.OrderedDict()        # w -> {'end': dict, 'folded': Counter, 'frames': Counter, 'n': int}
    sysw, sysx, sysn = collections.Counter(), {}, collections.Counter()
    syswait, syslin = collections.Counter(), collections.Counter()
    slowsys, slowseg, ft, mw, ftmax = [], [], collections.defaultdict(lambda: [0, 0.0, 0.0]), {}, {}
    seen = set()
    for raw in a.log.open(errors='replace'):
        t, s = clean(raw)
        if not s or (t, s) in seen:
            continue
        seen.add((t, s))
        m = re.match(r'ps5: prof w=(\d+) end n=(\d+) free=(\d+) R=(\d+)\(stk=(\d+) nopoll=(\d+)\) Q=(\d+) B=(\d+) O=(\d+) qavg=([\d.]+) drop=(\d+) base=(\w+)', s)
        if m:
            w = int(m.group(1))
            d = windows.setdefault(w, {'folded': collections.Counter(), 'frames': collections.Counter(), 'n': 0})
            d['end'] = dict(n=int(m.group(2)), free=int(m.group(3)), R=int(m.group(4)), stk=int(m.group(5)), nopoll=int(m.group(6)), Q=int(m.group(7)), B=int(m.group(8)), O=int(m.group(9)), qavg=m.group(10), t=t)
            continue
        m = re.match(r'ps5: prof w=(\d+) #(\d+) (\w) n=(\d+) (\S+):(\d+) ph=(\d+) s=(.*)', s)
        if m:
            w, cls, n = int(m.group(1)), m.group(3), int(m.group(4))
            d = windows.setdefault(w, {'folded': collections.Counter(), 'frames': collections.Counter(), 'n': 0})
            rels = [int(x, 16) if not x.startswith('-') else -int(x[1:], 16) for x in m.group(8).split(',')]
            names = [syms.name(r) for r in rels]
            names = [x for x in names if x]
            stack = ['%s' % cls, '%s:%s' % (m.group(5), keyname(int(m.group(6)))), 'ph%s' % m.group(7)] + list(reversed(names))
            d['folded'][';'.join(stack)] += n
            d['n'] += n
            for x in set(names) or {'(no stack)'}:
                d['frames'][(cls, x)] += n
            continue
        m = re.match(r'ps5: sys (\w) (.*)', s)
        if m:
            for e in m.group(2).split(' '):
                f = re.match(r'(\d+):(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)$', e)
                if f:
                    nr = int(f.group(1))
                    if m.group(1) == 'w':
                        sysn[nr] += int(f.group(2)); sysw[nr] += int(f.group(3)); syswait[nr] += int(f.group(5)); syslin[nr] += int(f.group(6))
                    sysx[nr] = max(sysx.get(nr, 0), int(f.group(4)))
            continue
        m = re.match(r'ps5: slowsys row=(\d+) kind=(\d+) wall=(\d+)ms wait=(\d+)ms lease=(\d+)ms ext=(\d+)ms other=(\d+)ms at=(\d+)s', s)
        if m:
            slowsys.append((int(m.group(3)), t, 'sys %s kind=%s wall=%sms lease-wait=%sms in-Linux(incl blocked)=%sms ext=%sms other=%sms at=%ss' % (SYSCALLS.get(int(m.group(1)), m.group(1)), m.group(2), *m.groups()[2:])))
            continue
        m = re.match(r'ps5: slowseg key=(\d+) (\S+) ms=(\d+) host=ph(\d+)/(\d+)ms ip=(-?\w+) a=(\w+) b=(\w+) at=(\d+)s', s)
        if m:
            slowseg.append((int(m.group(3)), t, 'seg %s:%s %sms host-op ph%s %sms ip=%s a=%s b=%s at=%ss' % (m.group(2), keyname(int(m.group(1))), m.group(3), m.group(4), m.group(5), m.group(6), m.group(7), m.group(8), m.group(9))))
            continue
        m = re.match(r'ps5: ft (\S+) n=(\d+) ms=(\d+) max_ms=(\d+)', s)
        if m:
            e = ft[m.group(1)]
            e[0] += int(m.group(2)); e[1] += int(m.group(3)); e[2] = max(e[2], int(m.group(4)))
            continue
        m = re.match(r'ps5: mw (\S+) w=(\d+) to=(\d+) miss=(\d+) ms=(\d+)/(\d+)', s)
        if m:
            mw[m.group(1)] = tuple(int(x) for x in m.groups()[1:])      # cumulative counters: the last line wins
            continue
    ws = sorted(windows)
    early = a.early if a.early is not None else (ws[0] if ws else None)
    late = a.late if a.late is not None else (ws[-1] if ws else None)
    allf = collections.Counter()
    for w in ws:
        (a.out / ('folded-W%d.txt' % w)).write_text(''.join('%s %d\n' % (k, v) for k, v in windows[w]['folded'].most_common()))
        allf.update(windows[w]['folded'])
    (a.out / 'folded-all.txt').write_text(''.join('%s %d\n' % (k, v) for k, v in allf.most_common()))
    for name, f in (('all', allf), ('early', windows[early]['folded'] if early is not None else {}), ('late', windows[late]['folded'] if late is not None else {})):
        (a.out / ('flame-%s.svg' % name)).write_text(flame_svg(f, 'lease holder samples: %s' % name))
    out = ['# PS5 profile report: %s\n' % a.log.name, 'windows: %s\n' % (ws if ws else 'none')]
    out.append('\n## Windows (60 s): lease-holder sample classes\n\n| w | t(s) | samples | free | R run | R stack | R nopoll (window delta of a cumulative counter) | Q preempted | B host-blocked | O | avg waiters |\n|---|---|---|---|---|---|---|---|---|---|---|')
    prev_nopoll = 0
    for w in ws:
        e = windows[w].get('end')
        if e:
            out.append('| %d | %.0f | %d | %d | %d | %d | %d | %d | %d | %d | %s |' % (w, e['t'], e['n'], e['free'], e['R'], e['stk'], max(0, e['nopoll'] - prev_nopoll), e['Q'], e['B'], e['O'], e['qavg']))
            prev_nopoll = e['nopoll']
    for label, w in (('early', early), ('late', late)):
        if w is None:
            continue
        tot = sum(windows[w]['folded'].values()) or 1
        out.append('\n## Top frames, %s window %d (%% of the window\'s non-free samples that carry the frame)\n' % (label, w))
        for (cls, fr), n in windows[w]['frames'].most_common(15):
            out.append('- %5.1f%%  [%s] %s' % (100.0 * n / tot, cls, fr))
        top = windows[w]['folded'].most_common(8)
        out.append('\nTop stacks:\n')
        for k, v in top:
            out.append('- %5.1f%%  %s' % (100.0 * v / tot, k.replace(';', ' < ' if False else ';')))
    out.append('\n## Per-syscall (sum of the 15 s top-4 lists: a lower bound), by total wall ms.  `in-Linux ms` is acquire -> release of the entry INCLUDING the time a blocking call slept with the lease released (a 300 s futex wait shows 300 s): it is NOT lease hold time; the exact hold split is in the `ps5: steps` / lease tables below\n\n| syscall | n | wall ms | lease-wait ms | in-Linux ms (incl. blocked) | longest ms |\n|---|---|---|---|---|---|')
    for nr, ms in sysw.most_common(25):
        out.append('| %s | %d | %d | %d | %d | %d |' % (SYSCALLS.get(nr, nr), sysn[nr], ms, syswait[nr], syslin[nr], sysx.get(nr, 0)))
    out.append('\nLongest single entries by syscall (ms): ' + ', '.join('%s=%d' % (SYSCALLS.get(k, k), v) for k, v in sorted(sysx.items(), key=lambda kv: -kv[1])[:15]))
    out.append('\n## Slowest individual stalls (wall times; `in-Linux` includes blocked time, not lease hold)\n')
    for ms, t, line in sorted(slowsys, reverse=True)[:25]:
        out.append('- t=%.0fs %s' % (t, line))
    for ms, t, line in sorted(slowseg, reverse=True)[:25]:
        out.append('- t=%.0fs %s' % (t, line))
    if ft:
        out.append('\n## Function timers (ps5: ft, summed deltas)\n\n| site | n | ms | max ms |\n|---|---|---|---|')
        for k, (n, ms, mx) in sorted(ft.items(), key=lambda kv: -kv[1][1])[:30]:
            out.append('| %s | %d | %d | %d |' % (k, n, ms, mx))
    if mw:
        out.append('\n## Missed wakes (ps5: mw, cumulative at the end)\n\n| site | waits | timeouts | missed | missed ms (sum/max) |\n|---|---|---|---|---|')
        for k, v in sorted(mw.items(), key=lambda kv: -kv[1][2]):
            out.append('| %s | %d | %d | %d | %d/%d |' % (k, v[0], v[1], v[2], v[3], v[4]))
    out.extend(lease_sections(a.log, syms))
    (a.out / 'report.md').write_text('\n'.join(out) + '\n')
    print('wrote', a.out, 'windows', len(ws))


def lease_sections(log, syms):
    """Sections for the lease-hold ranking lines (ps5: runs / idle / sirq / wq, core/target/ps5/ps5_prof.c)."""
    runs, stage = collections.defaultdict(lambda: [0, 0]), collections.defaultdict(lambda: [0, 0])
    idle, sirq, wq = {}, {}, {}
    sclat, bindl, meml, gpul, sysfix = {}, {}, {}, [], []
    seen = set()
    for raw in log.open(errors='replace'):
        t, s = clean(raw)
        if not s or (t, s) in seen:
            continue
        seen.add((t, s))
        if s.startswith('ps5: runs n/ms by key') or s.startswith('ps5: runsb n/ms by key'):
            for k, n, ms in re.findall(r'(\d+):(\d+)/(\d+)', s.split(':', 2)[2] if False else s[s.index('):') + 2:]):
                if int(n):
                    runs[int(k)][0] += int(n)
                    runs[int(k)][1] += int(ms)
        elif s.startswith('ps5: runs2 ') or s.startswith('ps5: runs3 '):
            for k, n, ms in re.findall(r'(\w+)=(\d+)/(\d+)', s):
                stage[k][0] += int(n)
                stage[k][1] += int(ms)
        elif s.startswith('ps5: idle '):
            idle[s.split()[2]] = s
        elif s.startswith('ps5: sclat '):
            m = re.match(r'ps5: sclat (\S+) n=(\d+) (.*)', s)
            if m:
                sclat.setdefault((m.group(1), t), {'n': int(m.group(2))}).update({k: (int(x), int(y)) for k, x, y in re.findall(r'(\w+)=(\d+)/(\d+)', m.group(3))})
        elif s.startswith('ps5: sysfix '):
            m = re.match(r'ps5: sysfix (\d+) (.*)', s)
            if m:
                row = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', m.group(2))}
                if all(k in row for k in ('n', 'wall_ns', 'wait_ns', 'lin_ns', 'held_n', 'held_ns', 'blk_ns', 'max_wall_us', 'max_held_us')):   # a console-relayed line can be cut mid-field: skip it
                    sysfix.append((t, int(m.group(1)), row))
        elif s.startswith('ps5: bind ') or s.startswith('ps5: steps '):
            bindl[s.split(' ', 3)[2] if s.startswith('ps5: bind') else 'steps' + s.split()[2]] = s
        elif s.startswith('ps5: mem '):
            meml[' '.join(s.split()[2:4]) if False else s.split()[2] + ('b' if 'bytes=' in s else 'a')] = s
        elif s.startswith('ps5: gpu sc '):
            gpul.append((t, s))
        elif s.startswith('ps5: sirq n/ms/max_us'):
            for k, n, ms, mx in re.findall(r'(\w+)=(\d+)/(\d+)/(\d+)', s):
                sirq[k] = (int(n), int(ms), int(mx))
        elif s.startswith('ps5: wq '):
            m = re.match(r'ps5: wq ([0-9a-f]+) n=(\d+) wall_ms=(\d+) run_ms=(\d+) max_us=(\d+) sw=(\d+)', s)
            if m:
                rel = int(m.group(1), 16)
                rel = rel - (1 << 64) if rel >= (1 << 63) else rel
                wq[rel] = tuple(int(m.group(i)) for i in range(2, 7))
    out = []
    if runs or stage:
        bounded = {512: 'FAULT', 513: 'EXTOTHER', 514: 'KTHREAD', 515: 'IDLE', 516: 'BIND', 517: 'IMPORT', 518: 'EXPORT', 519: 'UNBIND'}
        tot = sum(v[1] for k, v in runs.items() if k in bounded) or 1
        out.append('\n## Lease time by entry stage / kernel slice (ps5: runs, summed 15 s windows; top 8 keys per window only: a lower bound).  These keys are bounded intervals of lease time\n\n| key | n | ms | % of listed |\n|---|---|---|---|')
        for k, (n, ms) in sorted(((k, v) for k, v in runs.items() if k in bounded), key=lambda kv: -kv[1][1]):
            out.append('| %s | %d | %d | %.1f |' % (keyname(k), n, ms, 100.0 * ms / tot))
        sysk = sorted(((k, v) for k, v in runs.items() if k not in bounded), key=lambda kv: -kv[1][1])[:20]
        if sysk:
            out.append('\n## Slice wall time by syscall number (ps5: runs): INCLUDES time the task was blocked inside Linux (can sum to more than the real held time); not lease hold time\n\n| syscall | n | ms |\n|---|---|---|')
            for k, (n, ms) in sysk:
                out.append('| %s | %d | %d |' % (keyname(k), n, ms))
        if stage:
            out.append('\nEntry stages and kernel/idle slices (exact sums over the dumps): ' + ', '.join('%s %d slices %d ms' % (k, v[0], v[1]) for k, v in stage.items()))
    for k in ('woken', 'other'):
        if k in idle:
            out.append('\n(lease free with a waiter queued, cumulative) ' + idle[k][len('ps5: idle '):])
    if sirq:
        out.append('\n## Softirq time per vector (ps5: sirq, cumulative at the end)\n\n| vector | n | ms | longest us |\n|---|---|---|---|')
        for k, (n, ms, mx) in sorted(sirq.items(), key=lambda kv: -kv[1][1]):
            out.append('| %s | %d | %d | %d |' % (k, n, ms, mx))
    if wq:
        out.append('\n## Workqueue time per work function (ps5: wq, cumulative at the end, top rows)\n\n| function | n | wall ms | run ms | longest us | switched |\n|---|---|---|---|---|---|')
        for rel, (n, wall, run, mx, sw) in sorted(wq.items(), key=lambda kv: -kv[1][1])[:30]:
            out.append('| %s | %d | %d | %d | %d | %d |' % (syms.name(rel) or '%+x' % rel, n, wall, run, mx, sw))
    if sysfix:
        names = {9: 'mmap', 11: 'munmap', 10: 'mprotect', 12: 'brk', 25: 'mremap', 28: 'madvise', 231: 'exit_group', 60: 'exit'}
        out.append('\n## Address-space syscalls, fixed rows (ps5: sysfix; per-call means in ns, n-weighted over the 15 s windows).  wall = dispatch -> user return; wait = lease wait; lin = in-Linux acquire -> release incl. sleeps; held = the task itself ran Linux code (excludes sleeps); blk = lin - held (queued behind other tasks or asleep); held/blk only over the entries with held_n\n\n| syscall | n | wall | wait | lin | held | blk | held_n | max wall us | max held us |\n|---|---|---|---|---|---|---|---|---|---|')
        for nr in sorted({x[1] for x in sysfix}, key=lambda k: list(names).index(k) if k in names else 99):
            rows = [x[2] for x in sysfix if x[1] == nr]
            n = sum(r['n'] for r in rows); hn = sum(r['held_n'] for r in rows)
            w = lambda key, den, tot: sum(r[key] * r[tot] for r in rows) // den if den else 0
            out.append('| %s (%d) | %d | %d | %d | %d | %d | %d | %d | %d | %d |' % (names.get(nr, nr), nr, n, w('wall_ns', n, 'n'), w('wait_ns', n, 'n'), w('lin_ns', n, 'n'), w('held_ns', hn, 'held_n'), w('blk_ns', hn, 'held_n'), hn, max(r['max_wall_us'] for r in rows), max(r['max_held_us'] for r in rows)))
    if sclat:
        ghz = 1.599
        out.append('\n## Per-stage latency of the `sclat` microbenchmark thread (ps5: sclat; p50/p99 in ns at a 1.599 GHz TSC; one row per 15 s window with entries)\n')
        for cls in sorted({k[0] for k in sclat}):
            out.append('\n### %s\n\n| t(s) | n | pre | gap | lease | bind | import | prebody | body | export | unbind | release | post | tot |\n|---|---|---|---|---|---|---|---|---|---|---|---|---|---|' % cls)
            for (c, t), d in sorted(((k, v) for k, v in sclat.items() if k[0] == cls), key=lambda kv: kv[0][1]):
                cells = []
                for st in ('pre', 'gap', 'lease', 'bind', 'import', 'prebody', 'body', 'export', 'unbind', 'release', 'post', 'tot'):
                    v = d.get(st)
                    cells.append('%d/%d' % (round(v[0] / ghz), round(v[1] / ghz)) if v else '-')
                out.append('| %.0f | %d | %s |' % (t, d['n'], ' | '.join(cells)))
    if bindl:
        out.append('\n## Bind decomposition and exact per-stage means (cumulative at the end; cycles at 1.599 GHz)\n')
        for k in sorted(bindl):
            out.append('- ' + bindl[k][len('ps5: '):])
    if meml:
        out.append('\n## Guest kernel mem ops by size class (calls, cumulative at the end)\n')
        for k in sorted(meml):
            out.append('- ' + meml[k][len('ps5: '):])
    if gpul:
        out.append('\n## GPU scanout per window (ps5: gpu sc)\n')
        for t, line in gpul[-12:]:
            out.append('- t=%.0fs %s' % (t, line[len('ps5: gpu sc '):]))
    return out


def flame_svg(folded, title):
    root = {'n': 0, 'c': {}}
    for stack, n in folded.items():
        node = root
        node['n'] += n
        for fr in stack.split(';'):
            node = node['c'].setdefault(fr, {'n': 0, 'c': {}})
            node['n'] += n
    total = root['n'] or 1
    W, H, ROW = 1200, 16, 16
    depth = [0]
    rects = []

    def walk(node, x, d):
        depth[0] = max(depth[0], d)
        for name, ch in sorted(node['c'].items(), key=lambda kv: -kv[1]['n']):
            w = W * ch['n'] / total
            if w >= 0.5:
                rects.append((x, d, w, name, ch['n']))
                walk(ch, x, d + 1)
            x += w

    walk(root, 0.0, 0)
    height = (depth[0] + 2) * ROW + 24
    out = ['<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" font-family="monospace" font-size="11">' % (W, height),
           '<text x="4" y="14">%s (%d samples)</text>' % (html.escape(title), total)]
    for x, d, w, name, n in rects:
        h = (hash(name) & 0xffff) / 0xffff
        col = 'rgb(%d,%d,%d)' % (200 + int(55 * h), 90 + int(110 * h), 30 + int(40 * h))
        y = 24 + d * ROW
        out.append('<g><title>%s (%d, %.1f%%)</title><rect x="%.1f" y="%d" width="%.1f" height="%d" fill="%s" stroke="white"/>' % (html.escape(name), n, 100.0 * n / total, x, y, w, ROW - 1, col))
        if w > 40:
            out.append('<text x="%.1f" y="%d">%s</text>' % (x + 2, y + 11, html.escape(name[:int(w / 7)])))
        out.append('</g>')
    out.append('</svg>')
    return '\n'.join(out)


if __name__ == '__main__':
    sys.exit(main())
