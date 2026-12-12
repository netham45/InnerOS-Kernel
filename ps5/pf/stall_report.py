#!/usr/bin/env python3
"""Merge every stall-watchdog line of a 9530 log into one timeline and cluster it into stall episodes.

usage: stall_report.py <logs-9530.log> [--from-line N] [--since MS] [--until MS]

Every line of logs-9530.log carries a "[<ms> ms] " prefix (the compositor's clock, the "core timestamp" here).
Core and guest-kernel text arrives wrapped as "... guest-console: <text>" (the compositor drains the core console
and the guest kernel ring through the same relay, session_ps5.c:158), so the matchers search anywhere in the line.
The "[sec.usec]" kernel stamp inside a guest-console line is the guest clock; the outer ms is when the relay
delivered it (guest lines are batched, so their outer time is >= the true time).

Emitter formats (exact printf strings), file:line in ~/lkl-freebsd unless noted:
  wakewd       core/entry/wakewd.c:85   "ps5: wakewd %s l=%u tid=%u %.15s obj=%llx age=%llu a=%llx b=%llx sg=%llu/%u/%llx rs=%d"
               kinds word_lost timer_late mutex_lost sem_owed sem_granted (ww_kind, wakewd.c:75); age = ms.
               (the "ok" line :105 and "rq" line :144 are summaries, not events, and are ignored)
  runq_wait    core/entry/wakewd.c:194  "ps5: wakewd runq_wait l=%u tid=%u %.15s cpu=%u age=%llu tgid=%u"
               (kernel/arch/lkl wait_track.c feeds it through lkl_host_wd; wait_track has no printk of its own)
  irq-stuck    core/entry/lease.c:227   "ps5: irq-stuck cpu=%u age_ms=%llu owner=%llx ... irq_flags=%x held_ms=%llu pid=%d comm=%.16s"
               (no irq number in the format: irq = irq_flags is not an irq line; the report keeps cpu and leaves irq empty)
  frame-stall  core/dev/dev_gpu.c:987   "ps5: frame-stall fence=%llu img_seq=%u stage=%s age_ms=%llu total_ms=%llu"
               continuation lines "ps5: frame-stall fence=%llu blocked: ..." :992 :1000 :1007 (kind blocked; :1007 has irq=%d);
               core/dev/dev_gpu_wl.c:1403 "ps5: frame-stall  blocked: presenter is not the wayland one" (no fence; ignored)
  virtgpu      kernel/drivers/gpu/drm/virtio/virtgpu_fence.c (commit 03c036f57), pr_warn
               "virtgpu-fence-stall fence=%llu ctx=%llu age_ms=%llu ctrlq_work=%s ctrlq_run_ms=%llu" (+81 in that diff)
               and "virtgpu-fence-stall ctrlq dequeue worker %s/%d state=%u blocked at:" (kind worker).
               REACHES 9530: guest printk -> ttyLKL0 console -> compositor guest-console relay -> "guest-console: [   s.us] virtgpu-fence-stall ..."
               (also duplicated by the guest-process journald copy "bazzite kernel: ..."; those copies are skipped here).
  compositor   ~/ps5_wayland commit 7e308a9b6, ps5log():
               backend.c  "frame-stall videoout commit_seq=%u flip_seq=%llu index=%u stage=%s age_ms=%llu flip_deferred=%d ... waiting_on=%s"
               zc_scanout.c "frame-stall seq=%u handle=%llx stage=%s age_ms=%llu output_commit_seq=%u ... waiting_on=%s"
               (no "ps5: " prefix: that is how they differ from the core's frame-stall)
"""
import argparse
import collections
import re
import sys

TS = re.compile(r'^\[(\d+) ms\]')
KV = re.compile(r'(\w+)=(\S+)')
WW = re.compile(r'ps5: wakewd (word_lost|timer_late|mutex_lost|sem_owed|sem_granted|runq_wait) ')
CORE_FS = re.compile(r'ps5: frame-stall fence=(\d+) (blocked|img_seq=)')
COMP_FS = re.compile(r'(?<!ps5: )frame-stall (videoout|seq=)')
VG = re.compile(r'virtgpu-fence-stall (fence=|ctrlq dequeue worker (\S+)/(\d+) state=)')
EPISODE_GAP_MS = 1000


def kv(text):
    return dict(KV.findall(text))


def ival(d, key):
    try:
        return int(d[key], 0)
    except (KeyError, ValueError):
        return None


def parse(line):
    """Return an event dict for a watchdog line, else None."""
    if 'wakewd' in line:
        m = WW.search(line)
        if not m:
            return None
        d = kv(line[m.end():])
        # "l=.. tid=.. COMM obj=.." : comm is the token after tid (may contain spaces; stop at the next key=)
        rest = line[m.end():]
        cm = re.search(r'tid=\d+ (.*?) (?:obj|cpu)=', rest)
        return dict(source='runq_wait' if m.group(1) == 'runq_wait' else 'wakewd', kind=m.group(1),
                    tid=ival(d, 'tid'), comm=cm.group(1) if cm else None, age_ms=ival(d, 'age'), cpu=ival(d, 'cpu'))
    if 'irq-stuck' in line:
        i = line.find('ps5: irq-stuck ')
        if i < 0:
            return None
        d = kv(line[i:])
        cm = re.search(r'comm=(.*)$', line[i:])
        return dict(source='irq-stuck', kind='irq_stuck', tid=ival(d, 'pid'), comm=cm.group(1).strip() if cm else None,
                    age_ms=ival(d, 'age_ms'), cpu=ival(d, 'cpu'), irq=None)
    if 'frame-stall' in line:
        m = CORE_FS.search(line)
        if m:
            d = kv(line[m.start():])
            if m.group(2) == 'blocked':
                return dict(source='frame-stall', kind='blocked', frame=ival(d, 'fence'), irq=ival(d, 'irq'),
                            stage=' '.join(line[line.find('blocked:') + 9:].split(' ')[:2]))
            return dict(source='frame-stall', kind='stall', frame=ival(d, 'img_seq'), fence=ival(d, 'fence'),
                        stage=d.get('stage'), age_ms=ival(d, 'age_ms'))
        m = COMP_FS.search(line)
        if m:
            d = kv(line[m.start():])
            if m.group(1) == 'videoout':
                return dict(source='compositor', kind='videoout', frame=ival(d, 'commit_seq'), stage=d.get('stage'),
                            age_ms=ival(d, 'age_ms'))
            return dict(source='compositor', kind='present', frame=ival(d, 'seq'), stage=d.get('stage'),
                        age_ms=ival(d, 'age_ms'))
        return None
    if 'virtgpu-fence-stall' in line and 'bazzite kernel' not in line and 'guest-process' not in line:
        m = VG.search(line)
        if not m:
            return None
        if m.group(2):
            return dict(source='virtgpu', kind='worker', comm=m.group(2), tid=int(m.group(3)))
        d = kv(line[m.start():])
        return dict(source='virtgpu', kind='stall', frame=ival(d, 'fence'), stage=d.get('ctrlq_work'), age_ms=ival(d, 'age_ms'))
    return None


PREFILTER = ('wakewd', 'irq-stuck', 'frame-stall', 'virtgpu-fence-stall')


def scan(path, from_line=1, since=None, until=None):
    """Yield (line_no, ts_ms, event) streaming the file."""
    with open(path, 'rb') as f:
        for n, raw in enumerate(f, 1):
            if n < from_line:
                continue
            if not (b'wakewd' in raw or b'irq-stuck' in raw or b'frame-stall' in raw or b'virtgpu-fence-stall' in raw):
                continue
            line = raw.decode('utf-8', 'replace').rstrip('\n')
            m = TS.match(line)
            if not m:
                continue
            ts = int(m.group(1))
            if (since is not None and ts < since) or (until is not None and ts > until):
                continue
            ev = parse(line)
            if ev:
                ev.update(line_no=n, ts=ts)
                yield ev


def who(e):
    if e.get('comm') is not None or e.get('tid') is not None:
        return '%s/%s' % (e.get('comm') or '?', e.get('tid') if e.get('tid') is not None else '?')
    return ''


def fmt_event(e):
    parts = ['%10d ms' % e['ts'], 'L%-9d' % e['line_no'], '%-11s' % e['source'], '%-13s' % e['kind']]
    if who(e):
        parts.append('thr=' + who(e))
    if e.get('age_ms') is not None:
        parts.append('age_ms=%d' % e['age_ms'])
    if e.get('frame') is not None:
        parts.append('frame=%d' % e['frame'])
    if e.get('stage'):
        parts.append('stage=%s' % e['stage'])
    if e.get('irq') is not None:
        parts.append('irq=%d' % e['irq'])
    if e.get('cpu') is not None:
        parts.append('cpu=%d' % e['cpu'])
    return ' '.join(parts)


def episodes(events):
    cur = []
    for e in events:
        if cur and e['ts'] - cur[-1]['ts'] > EPISODE_GAP_MS:
            yield cur
            cur = []
        cur.append(e)
    if cur:
        yield cur


def describe(ep):
    first = min(ep, key=lambda e: (e['ts'], e['line_no']))
    aged = [e for e in ep if e.get('age_ms') is not None]
    stuck = max(aged, key=lambda e: e['age_ms']) if aged else first
    what = who(stuck) or stuck.get('stage') or '?'
    if who(stuck) and stuck.get('stage'):
        what += ' stage=' + stuck['stage']
    return dict(start=ep[0]['ts'], end=ep[-1]['ts'], n=len(ep), first=first, stuck=what,
                max_age=max((e['age_ms'] for e in aged), default=None),
                sources=sorted({e['source'] for e in ep}))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('log')
    ap.add_argument('--from-line', type=int, default=1)
    ap.add_argument('--since', type=int, help='core timestamp, ms')
    ap.add_argument('--until', type=int, help='core timestamp, ms')
    a = ap.parse_args(argv)
    events = list(scan(a.log, a.from_line, a.since, a.until))
    events.sort(key=lambda e: (e['ts'], e['line_no']))
    print('== timeline (%d events)' % len(events))
    for e in events:
        print(fmt_event(e))
    eps = [describe(ep) for ep in episodes(events)]
    print('== episodes (%d; events within %d ms of each other)' % (len(eps), EPISODE_GAP_MS))
    for i, d in enumerate(eps, 1):
        f = d['first']
        print('episode %d: %d..%d ms, %d events, earliest=%s/%s@%d ms, stuck=%s, max_age_ms=%s, sources=%s'
              % (i, d['start'], d['end'], d['n'], f['source'], f['kind'], f['ts'], d['stuck'],
                 d['max_age'] if d['max_age'] is not None else '-', ','.join(d['sources'])))
    print('== per-kind counts')
    for (s, k), c in sorted(collections.Counter((e['source'], e['kind']) for e in events).items()):
        print('%-11s %-13s %d' % (s, k, c))
    return 0


if __name__ == '__main__':
    sys.exit(main())
