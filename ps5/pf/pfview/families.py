"""Typed text-series families.

A *family* is one line shape of the compositor/core/guest text stream whose numbers are a time series.  Each field
has a kind (counter | gauge | interval_value | histogram_bucket) and a unit; each family has an emission rule
(how often the producer prints it, from the code) that the gap classifier in text.py uses.

Two origins, reported separately by ``coverage()``:
  checked    declared in ``CHECKED`` below; kinds, units, intervals, packed triples and emission rules were read from
             the producing code (the ``src=`` note on each entry names the site).
  generated  built from the printf formats harvested at the bundle commits (formats.py): a format whose body is
             ``name=%num`` tokens becomes a family; field kinds/units come from naming heuristics
             (``heuristic_field``) and the emission rule is ``unknown``.  A checked entry replaces the generated
             one with the same prefix.

DSL of a CHECKED line (``|``-separated):
    prefix | rule | options | fields
  prefix   literal words after the transport prefix ("ps5: stats: ptres")
  rule     key of RULES (emission rule)
  options  ``key=a,b`` (identity tokens, kept in the series key), ``label`` (first bare token after the prefix is the
           key), ``interval=ms`` (the field that is the window length, kind interval_value), ``bare=n1,n2,..:k:unit``
           (positional numeric tokens)
  fields   ``name:k[:unit]`` or packed ``name=[comp:k[:unit],comp:k[:unit],...]`` for slash-packed ``a/b/c`` values;
           ``*:k[:unit]`` any other ``name=value`` token.  k in c g i h; unit ``cyc`` is converted to seconds with the
           session TSC rate (unit becomes ``s``).
"""
import re
from dataclasses import dataclass, field

KINDS = {'c': 'counter', 'g': 'gauge', 'i': 'interval_value', 'h': 'histogram_bucket', '?': '?'}


@dataclass(frozen=True)
class Rule:
    id: str
    kind: str                # periodic | every_n | gated | none
    period_s: float = 0.0
    text: str = ''           # emission_rule column text
    sibling: str = ''        # gated: family prefix whose presence proves the producer tick ran
    n: int = 0
    except_multiple: int = 0
    first: int = 0           # every_n: first count that can be emitted when gated by a threshold
    jitter: float = 1.6      # a delta above jitter*period is a gap


RULES = {r.id: r for r in [
    Rule('unknown', 'none', 0, 'unknown'),
    Rule('once', 'none', 0, 'once-per-event'),
    Rule('event', 'none', 0, 'on-event'),
    Rule('core15', 'periodic', 15.0,
         'periodic 15 s from the guest tick programming (LKL_TARGET_STATS_PERIOD_NS=15e9, host_timer.c host_periodic_stats); a tickless idle guest emits nothing'),
    Rule('mgr15', 'periodic', 15.0,
         'fd_census_tick at most once per 15 s from the manager log relay thread (InnerOS-Launcher manager/src/fd_census.c, called by log.c serve_log); the first line comes at manager start'),
    Rule('prof15', 'periodic', 16.0,
         'sampler dump when now-last_dump >= LKL_TARGET_STATS_PERIOD_NS (ps5_prof.c); observed 16.0 s because the pf scan sleep quantises the loop'),
    Rule('wakewd10', 'periodic', 10.0, 'periodic 10 s (wakewd.c stats hook)'),
    Rule('radv10', 'periodic', 10.0, 'periodic 10 s window (radv/ps5 submissions window)'),
    Rule('hostmem15', 'periodic', 15.0,
         'host_memory_tick: at most once per 15 s (session_ps5.c host_memory_last_ns)'),
    Rule('fe5', 'periodic', 5.0,
         'every fifth beacon second (InnerOS-Frontend compositor/src/fe_beacon.c ps5wl_fe_beacon_tick, seq % 5 == 0, watchdog thread)'),
    Rule('prof15c', 'none', 16.0,
         'sampler dump (as prof15) but the line is printed only when the window had activity (dev_gpu_pipe.inc/dev_gpu_cmd_prof.inc/ps5_mw_stats.c/ps5_ft_stats.c); absence is by design'),
    Rule('rss1s', 'gated', 1.0,
         'host_memory_tick every >=1 s only while ru_maxrss >= 1.5 GiB and current RSS >= 1.5 GiB (session_ps5.c host_rss_last_ns); observed 1.0-2.25 s spacing',
         sibling='host-memory: allocator', jitter=2.5),
    Rule('pressure60', 'every_n', 0.0,
         'VideoOut flip count % 60 == 0 except multiples of 900 (those print flip complete), only while ru_maxrss >= 1.5 GiB (backend.c)',
         n=60, except_multiple=900),
    Rule('flip900', 'every_n', 0.0,
         'VideoOut flip count == 1 or % 900 == 0 (backend.c)', n=900, first=1),
    Rule('guestsample', 'periodic', 6.77,
         'every 10th guest-log poll (~0.68 s) while no sampler is running (session_ps5.c guest_log_polls % 10 and !sampler_pid)',
         jitter=1.9),
    Rule('softrender60', 'periodic', 60.0, 'every 60th guest-log poll (session_ps5.c guest_soft_renderer_sample)', jitter=1.5),
]}


@dataclass
class FieldSpec:
    name: str
    kind: str                # counter | gauge | interval_value | histogram_bucket
    unit: str = ''
    cyc: bool = False        # cycles, converted to seconds
    packed: tuple = ()       # tuple[FieldSpec] for slash-packed values


@dataclass
class Family:
    prefix: str
    rule: str = 'unknown'
    keys: tuple = ()
    label: bool = False
    interval: str = ''
    fields: dict = field(default_factory=dict)
    wildcard: FieldSpec = None
    bare: tuple = ()          # positional numeric tokens (FieldSpec per position)
    origin: str = 'generated'  # checked | partial (wildcard classified by heuristic) | generated
    scoped: bool = False       # fields after a bare token are qualified "token.name"
    src: str = ''
    id: str = ''

    @property
    def words(self):
        return self.prefix.split(' ')


# --- DSL ------------------------------------------------------------------------------------------------------------

def _spec(tok):
    name, _, rest = tok.partition(':')
    k, _, unit = rest.partition(':')
    cyc = unit == 'cyc'
    return FieldSpec(name, KINDS[k], 's' if cyc else unit, cyc)


def parse_line(line, src=''):
    prefix, rule, opts, fields = [x.strip() for x in line.split('|')[:4]]
    fam = Family(prefix=prefix, rule=rule, origin='checked', src=src)
    assert rule in RULES, (prefix, rule)
    for o in opts.split():
        k, _, v = o.partition('=')
        if k == 'key':
            fam.keys = tuple(v.split(','))
        elif k == 'scoped':
            fam.scoped = True
        elif k == 'label':
            fam.label = True
        elif k == 'interval':
            fam.interval = v
        elif k == 'bare':
            names, _, tail = v.partition(':')
            kk, _, unit = tail.partition(':') if tail else ('h', '', '')
            fam.bare = tuple(FieldSpec(n, KINDS[kk or 'h'], unit) for n in names.split(','))
    # fields: tokens separated by spaces, but packed groups contain no spaces
    for tok in fields.split():
        if tok.startswith('*=['):
            comps = tuple(_spec(c) for c in tok[3:-1].split(','))
            fam.wildcard = FieldSpec('*', 'counter', packed=comps)
        elif tok.startswith('*'):
            fam.wildcard = _spec('x' + tok[1:])
        elif '=[' in tok and tok.endswith(']'):
            name, _, rest = tok.partition('=[')
            comps = tuple(_spec(c) for c in rest[:-1].split(','))
            fam.fields[name] = FieldSpec(name, 'counter', packed=comps)
        else:
            fs = _spec(tok)
            if fam.interval == fs.name:
                fs = FieldSpec(fs.name, 'interval_value', fs.unit)
            fam.fields[fs.name] = fs
    if fam.interval and fam.interval not in fam.fields:
        fam.fields[fam.interval] = FieldSpec(fam.interval, 'interval_value', 'ms')
    if fam.wildcard is not None and fam.wildcard.kind == '?':
        fam.origin = 'partial'
    return fam


# --- generated families (heuristics) ----------------------------------------------------------------------------------

_COUNTER = re.compile(
    r'^(n|calls?|count|counts|total|waits?|wakes?|hits|misses|refused|errors?|errs?|fails?|failed|drop(?:ped|s)?|'
    r'overflow(?:_n)?|timeouts?|frames|flushes|jobs|events|submits|installs|checks|granted|sent|skipped|retries|'
    r'attempts|allocs|frees|completed|submitted|created|destroyed|gets|holds|handoffs|trips|walks|polls|'
    r'req|ok|err|malformed|conn|conn_err|io_err|io_to|stale_events|rc_fail)$|'
    r'(_n|_count|_calls|_total|_waits|_hits|_misses|_errors|_refused|_dropped|_fails|_tsc|_cycles|_events|_refusals)$')
_UNITS = [(re.compile(r'(^|_)ms$|_ms_|^ms$'), 'ms'), (re.compile(r'(^|_)us$|_us_'), 'us'), (re.compile(r'(^|_)ns$'), 'ns'),
          (re.compile(r'(^|_)kb$|_kb_'), 'KiB'), (re.compile(r'(^|_)mb$|_mib$|_mb_'), 'MiB'),
          (re.compile(r'bytes?$'), 'B'), (re.compile(r'(tsc|cycles)$'), 'cyc'), (re.compile(r'pct$|percent'), '%')]


def heuristic_field(name):
    """(kind, unit, cyc) guessed from a field name.  Only used for generated families; every use is reported."""
    unit = ''
    for rx, u in _UNITS:
        if rx.search(name):
            unit = u
            break
    kind = 'counter' if _COUNTER.search(name) else 'gauge'
    cyc = unit == 'cyc'
    return FieldSpec(name, kind, 's' if cyc else unit, cyc)


def generate(fmts):
    """Families from kv-shaped formats: ``<words> name=%num name=%num/%num ...`` (conversion tokens only)."""
    from . import formats as F
    out = {}
    for f in fmts:
        t = f.text.rstrip('\n')
        words = F.literal_prefix_words(t)
        if not words:
            continue
        rest = t[len(' '.join(words)):].strip()
        toks = rest.split(' ')
        fields = {}
        ok = len(toks) >= 1 and rest != ''
        keys = []
        for tok in toks:
            m = re.fullmatch(r'([A-Za-z_][\w.\[\]]*)=%(?:[-+ #0]*\d*(?:\.\d+)?(?:hh|h|ll|l|j|z|t)?)([diouxXcsfegG])(?:%%)?', tok)
            if m:
                if m.group(2) in 'cs':
                    keys.append(m.group(1))
                else:
                    fields[m.group(1)] = heuristic_field(m.group(1))
                continue
            m = re.fullmatch(r'([A-Za-z_][\w.\[\]]*)=((?:%[-+ #0]*\d*(?:ll|l|h|z)?[du](?:/)?)+)', tok)
            if m:
                n = m.group(2).count('%')
                comps = tuple(FieldSpec(f'{i}', 'counter') for i in range(n))
                fields[m.group(1)] = FieldSpec(m.group(1), 'counter', packed=comps)
                continue
            ok = False
            break
        if not ok or not fields:
            continue
        pref = ' '.join(words)
        fam = Family(prefix=pref, keys=tuple(keys), fields=fields, origin='generated', src=f'{f.repo}:{f.path}:{f.line}')
        # same prefix printed by several sites: keep the one with most fields, union the rest
        old = out.get(pref)
        if old is None:
            out[pref] = fam
        else:
            for k, v in fields.items():
                old.fields.setdefault(k, v)
            old.keys = tuple(dict.fromkeys(old.keys + tuple(keys)))
    return out


# --- the declared table ---------------------------------------------------------------------------------------------
CHECKED_TEXT = """
# core/target/ps5/ps5_ptpool.c lkl_target_stats_line (host_timer.c 15 s hook)
ps5: stats: ptpool | core15 | | last_free:g:pages min_free:g:pages checks:c refused:c granted:c:pages walks:c
ps5: stats: ptguard | core15 | | domain0_fallback:c unreadable:c reserve_eagain:c
ps5: stats: mm | core15 | | attached:c live:g map_rw:c map_ro:c unmap=[calls:c,pages:c:pages] prot:c shortage:c naps:c err:c
ps5: stats: leaf | core15 | | map2m:c ineligible:c
# dirty_only was printed until the D-bit-only shootdown was removed (sessions before that); the fan/chg/skip lines are ps5_ownpt.c inval() by popcount(pm_active), by what the rewrite did, and the rewrites answered without a shootdown
ps5: stats: inval | core15 | | calls:c pages:c:pages dirty_only:c cyc:c:cyc max_cyc:g:cyc
ps5: stats: inval-op | core15 | | map:c slots:c unmap:c prot:c other:c
ps5: stats: inval-span | core15 | | span:c:pages max_span:g:pages
ps5: stats: inval-fan | core15 | | f1=[n:c,cyc:c:cyc,max:g:cyc] f2_3=[n:c,cyc:c:cyc,max:g:cyc] f4_7=[n:c,cyc:c:cyc,max:g:cyc]
ps5: stats: inval-fanhi | core15 | | f8_11=[n:c,cyc:c:cyc,max:g:cyc] f12p=[n:c,cyc:c:cyc,max:g:cyc]
ps5: stats: inval-chg | core15 | | widen=[n:c,cyc:c:cyc] narrow=[n:c,cyc:c:cyc] frame=[n:c,cyc:c:cyc]
ps5: stats: inval-chg2 | core15 | | donly=[n:c,cyc:c:cyc] clear=[n:c,cyc:c:cyc] other=[n:c,cyc:c:cyc]
ps5: stats: inval-skip | core15 | | widen:c donly:c local:c
# core/mm/mm_proj.c lkl_mm_vplock_line: vmproj lock acquires by caller class (silent until the lock was taken)
ps5: stats: vplock | core15 | key=cls | n:c cont:c wait:c:cyc max:g:cyc
ps5: stats: kmap-unmap | core15 | | calls:c pages:c:pages cleared:c:pages single:c cyc:c:cyc max_cyc:g:cyc if_off:c lazy:c
# core/host/host_mem.c + ps5_kmap.c: the guest's flush_tlb_kernel_range (host op tlb_flush_kernel) after lazy unmaps; stale = pages that still owed an invalidation, ext/span/cyc = the invalidations made for them, forced must stay 0 (a pending page about to be mapped again)
ps5: stats: kmap-flush | core15 | | ops:c hits:c stale:c:pages ext:c span:c:pages cyc:c:cyc max_cyc:g:cyc forced:c if_off:c
ps5: stats: ptres | core15 | | pages:g:pages free:g:pages min_free:g:pages in_use:g:pages room_checks:c room_refused:c installs:c
# core/net/net_sock.c, net_icmp.inc (silent until a counter moved)
ps5: stats: host-sockets | core15 | | live:g peak:g limit:g slot_full:c native_fd_full:c opened:c closed:c
# core/dev/dev_blk_file.c lkl_dev_file_line (silent until a part file was opened): kproc-table descriptors of the disk part files, and the BOOT fget references they came from; open-close and ref-unref are what is held
ps5: stats: host-files | core15 | | part_open:c part_close:c part_ref:c part_unref:c
ps5: stats: net-icmp | core15 | | req:c sent:c rep:c rep_drop:c expired:c unmatched:c wake:c
ps5: stats: net-icmp-sock | core15 | | state:g open:c fail:c errno:g send_errno:g
ps5: stats: net-icmp-drop | core15 | | ring:c table:c nosock:c send:c down:c dst:c frag:c ttl:c size:c
# core/target/ps5/ps5_lease_stats.c ps5_lease_stats_line: raw monotonic counters since boot, TSC cycles
ps5: lease: native spin | core15 | | waits:c unsafe:c max_tsc:g:cyc total_tsc:c:cyc
ps5: lease: control | core15 | key=site,wait_site,phase_site | locks:c contended:c wait_tsc:c:cyc wait_max_tsc:g:cyc exit_borrows:c holds:c hold_tsc:c:cyc hold_max_tsc:g:cyc waits:c acquire_tsc:c:cyc acquire_max_tsc:g:cyc body_max_tsc:g:cyc
ps5: lease: wait-kind | core15 | | any=[n:c,cyc:c:cyc] targeted=[n:c,cyc:c:cyc]
ps5: lease: load | core15 | | running:g uninterruptible:g parked:g
ps5: lease: held n/cyc | core15 | | sys=[n:c,cyc:c:cyc] fault=[n:c,cyc:c:cyc] ext=[n:c,cyc:c:cyc]
ps5: lease: held2 n/cyc | core15 | | irq=[n:c,cyc:c:cyc] kth=[n:c,cyc:c:cyc] idle=[n:c,cyc:c:cyc]
ps5: lease: waiters | core15 | | *:h:waits
ps5: lease: phases | core15 | | exec=[n:c,cyc:c:cyc] image=[n:c,cyc:c:cyc] exit=[n:c,cyc:c:cyc] mmteardown=[n:c,cyc:c:cyc]
ps5: lease: fault | core15 | | calls:c wait:c:cyc lease:c:cyc mmfault:c:cyc
ps5: lease: fault2 | core15 | | project=[n:c,cyc:c:cyc] maxlease:g:cyc retries:c major=[n:c,cyc:c:cyc]
ps5: lease: fault3 | core15 | | write:c file:c
ps5: lease: fclass | core15 | | a_w=[n:c,cyc:c:cyc] a_r=[n:c,cyc:c:cyc] f_x=[n:c,cyc:c:cyc]
ps5: lease: fclass2 | core15 | | f_r=[n:c,cyc:c:cyc] f_w=[n:c,cyc:c:cyc] shared=[n:c,cyc:c:cyc]
ps5: lease: fclass3 | core15 | | around=[calls:c,granules:c,cyc:c:cyc] prefault=[calls:c,pages:c,cyc:c:cyc]
ps5: lease: irqmax | core15 | | defer_ms:g:ms exit_ms:g:ms
ps5: lease: holdhist b22..b31 | core15 | bare=b22,b23,b24,b25,b26,b27,b28,b29,b30,b31:h:holds |
ps5: lease: holdhist b32..b41 | core15 | bare=b32,b33,b34,b35,b36,b37,b38,b39,b40,b41:h:holds | max:g:cyc kind:g key:g sw:g
ps5: lease: ops n/cyc/max | core15 | | map=[n:c,cyc:c:cyc,max:g:cyc] unmap=[n:c,cyc:c:cyc,max:g:cyc] prot=[n:c,cyc:c:cyc,max:g:cyc]
ps5: lease: long | core15 | | n=[long:c,all:c] ms=[long:c:ms,all:c:ms]
ps5: stats: win | core15 | scoped | slots=[live:g,max:g] MiB:g:MiB imp:c rel:c ref:c stuck:c objs=[live:g,created:c] chunks:c live=[live:g,max:g] maps:c unmaps:c refused:c
ps5: blkdiag | prof15 | key=disk scoped | *:?
ps5: lease: | core15 | key=cpu | tsc:c:tsc gets:c waits:c wait:c:cyc maxw:g watchdog_trips:c borrowed_schedule_refusals:c holds:c held_tsc:c:cyc wait_tsc:c:cyc rq_switches:c rq_tsc:c:cyc rq_max_tsc:g:cyc held_ms:g:ms handoffs:c sleepers:g owner:g st:g pid:g irq=[n:c,cyc:c:cyc] softirq=[n:c,cyc:c:cyc] irq_exit=[n:c,cyc:c:cyc] defer=[n:c,cyc:c:cyc]
# core/dev/dev_blk_file.c file_error_report: one line per distinct host file error (part, op, block, errno), at most 256 per disk and boot; n is the disk's running error count.
# sector/bsector are guest sectors by the stripe formula (printed as - for an fsync, which has no offset and parses as no point); `summary` lines carry lines/suppressed instead.
ps5: blk hosterr | event | key=disk,op | n:c part:g off:g len:g errno:g blk:g sector:g bsector:g lines:c suppressed:c
# core/dev/dev_blk_file.c file_probe: after a failed read, at most 16 per disk and boot; retry/nb (-2,-1,+1,+2 blocks of the part) are ok|e<errno>|- words and failparts is p+p+.. (declared only so they are not
# counted undeclared; they have no numeric value and make no point), row=fail/probed over the other parts of the set
ps5: blk hostprobe | event | key=disk | n:c part:g blk:g off:g rowerr:g row=[fail:g,probed:g] retry:g nb:g failparts:g
# core/dev/dev_blk_file.c file_wlog_*: one line per up to 32 host write/fsync calls of a disk, the calls packed as base64 (decoded by pfview/blkwlog.py into a per-(part,block) write timeline; the
# line is never a series).  s = sequence number of the line's first call (a jump = lost lines), t = its completion time in ms of the lkl_mw_now clock, n = calls in the line.  Printed when 32 calls are
# pending, the packed bytes are full, or the oldest is 1 s old (the profile sampler's tick), and at teardown
ps5: blk wlog | event | key=d | s:g t:g n:g
# core/dev/dev_blk.c blk_dur_line, from the sampler dump: per disk the oldest completed write no successful fsync has covered yet (unsynced_ms, 0 = none; dirty part files), the last successful fsync
# (fsync_ok_ms on the lkl_mw_now clock of the wlog lines, fsync_ago_ms its age), and the host fsync calls, the write-back ring state that the shutdown DATA LOSS line reports at the end, and the write log totals
ps5: blkdiag dur | prof15 | key=disk | now_ms:g parts:g dirty:g unsynced_ms:g:ms fsync_ok_ms:g fsync_ago_ms:g:ms
ps5: blkdiag dur2 | prof15 | key=disk | fsync=[n:c,err:c,avg_us:g:us,max_us:g:us] wb=[live:g,errs:c,err:g,sync_failed:g] cached=[n:c,kib:c:KiB] written_kib:c:KiB wlog=[records:c,lines:c,holes:c]
ps5: blkdiag durs | prof15 | | rd=[ops:c,kib:c:KiB] wr=[ops:c,kib:c:KiB] fl:c err:c partial:c errno:g dev:g workers:g
# core/target/ps5/ps5_hostwait.c hw_emit (pf=core_hostwait), once per pf window that had host calls: up to 12 histogram entries (one sample = one 250 us tick that found a blk worker in a host call; n/pct are
# the window's samples of that key; wchan is hex, the f0..f4 frames are +0x text offsets, so they are identity tokens), a states line and a total line whose calls/us are per op (calls that finished in the window and
# their host microseconds)
ps5: blk hostwait states | event | | run:g sleep:g lock:g rej:g td:g stk:g pcb:g rip:g race:g full:g lost:g
ps5: blk hostwait total | event | | win:g ticks:g busy:g samples:g cov:g host_us:g:us tick_us:g:us calls=[r:g,w:g,f:g] us=[r:g,w:g,f:g]
ps5: blk hostwait | event | key=op,state,wmesg,lock,f0,f1,f2,f3,f4 | wchan:g n:g pct:g inh:g cpu:g
# core/dev/dev_gpu.c, dev_gpu_pipe.inc
ps5: gpu ctrlq | core15 | | outstanding:g avail:g last_avail:g used:g dq:g status_pending:g vs_jobs:g ring_jobs:g inbox:g retire_pending:g held_retirements:g retire_parked:g anchor_parked:g tl0:g sc:g
# core/dev/dev_gpu_cmd_prof.inc gpc_dump / dev_gpu_pipe.inc: per-window histograms (swapped and zeroed each dump), printed only when n > 0
ps5: gpipe cmd-phase | prof15c | key=type,stage | n:i avg_us:i:us p50_us<=:i:us p99_us<=:i:us max_us:i:us
ps5: gpipe cmd-hist | prof15c | key=type,stage,b | counts:h:calls
ps5: gpipe cmd-slow | prof15c | key=rank | type:g ctx:g bytes:i:B fence:g tsc:g us=[total:i:us,queue:i:us,exec:i:us,other:i:us,fence:i:us]
ps5: gpipe cmd | prof15c | key=type | n:i q_avg=[avg:i:us,p99:i:us] occ_avg=[avg:i,p99:i,top:i] tot_avg=[avg:i:us,p99:i:us]
ps5: gpipe ctx | prof15c | key=slot,id,name | submits:i kb:i:KiB q_avg:i:us work_avg:i:us status_avg=[avg:i:us,p99:i:us] fence_avg=[avg:i:us,p99:i:us,top:i:us]
host-memory: radv | hostmem15 | scoped | devices:g age:g:s vram:g:MiB gtt:g:MiB bos:g win32:g:MiB gpuonly:g:MiB cpu:g:MiB allocs:g *=[n:g,size:g:MiB]
host-memory: own-vmmap anon-spans | hostmem15 | | no_access=[regions:g,resident:g:KiB] *=[regions:g,resident:g:MiB]
# core/target/ps5/ps5_prof.c ps5_prof_dump (sampler thread; window lines are deltas since the previous dump)
ps5: gpipe win | prof15c | interval=ms | ms:i:ms frames:i flushes:i busy:i:% job:i:% ev:i:% rb:i:% tick:i:% idle:i:% jobs:i events:i inq_avg_x10:i inq_max:g
ps5: gpipe frames | prof15c | | copy2d:i blob:i rb3d:i zc3d:i zcdumb:i zcblob:i merged_x100:g
ps5: gpipe cmd-clock | prof15 | | tsc_khz:g:kHz
ps5: gpu sc window | prof15c | interval=ms | ms:i:ms flush=[2d:i,blob:i,3d:i,rejected:i] readback_bytes:i:B readback_ms:i:ms readback_avg_ms:g:ms readback_errors:i mirror_fallbacks:i flushes:i frames:i copy_mb:i:MiB avg_kb_frame:g:KiB blob_binds:i
ps5: ft summary | prof15 | | sites:g active:g n:i ms:i:ms overflow_n:i
ps5: ft | prof15c | label | n:i ms:i:ms max_ms:g:ms at:g:s avg_us:g:us p99_us<=:g:us avg:g max:g p99<=:g
ps5: mw total | prof15 | | sites:g to:c miss:c sig:c
ps5: mw | prof15c | label | w:c to:c miss:c ms=[sum:c:ms,max:g:ms] wait_ms:c:ms sig:c
ps5: mem | prof15 | label | bytes:c:B *:h:calls
ps5: sirq n/ms/max_us | prof15 | | *=[n:c,ms:c:ms,max_us:g:us]
ps5: runs2 n/ms | prof15 | | fault=[n:i,ms:i:ms] extother=[n:i,ms:i:ms] kthread=[n:i,ms:i:ms] idle=[n:i,ms:i:ms]
ps5: runs3 n/ms | prof15 | | bind=[n:i,ms:i:ms] import=[n:i,ms:i:ms] export=[n:i,ms:i:ms] unbind=[n:i,ms:i:ms]
ps5: wq overflow | prof15 | | run:g rows:g
# core/target/ps5/ps5_prof.c dump_sysprof (always-on per-syscall stage profile, kernel asm/sysprof.h): window means in TSC cycles per call, key nr = the syscall number (480 = all calls); printed when the window had calls
ps5: sysprof window | prof15c | interval=ms | seq:g ms:i:ms calls:i
ps5: sysprof call | prof15c | key=nr | n:i share:i
ps5: sysprof stage | prof15c | key=nr | acq:i:cyc bind:i:cyc import:i:cyc prebody:i:cyc
ps5: sysprof stage2 | prof15c | key=nr | body:i:cyc export:i:cyc unbind:i:cyc release:i:cyc park:i:cyc put:i:cyc
ps5: sysprof bind | prof15c | key=nr | sw:i:cyc post:i:cyc pre:i:cyc get:i:cyc beg:i:cyc
ps5: sysprof tail | prof15c | key=nr | transport:i:cyc wall:i:cyc p50:i:cyc p99:i:cyc max:g:cyc
ps5: sysprof hist | prof15c | key=b | n=[b0:h:calls,b1:h:calls,b2:h:calls,b3:h:calls,b4:h:calls,b5:h:calls]
# core/target/ps5/ps5_pri.c ceiling_cycles_print: cycles of the thread-locked part of the real-time lend decision and of the lend's end (cumulative since BOOT)
ps5: pri ceiling cycles | prof15 | | lock_n:c lock_avg:g:cyc lock_max:g:cyc end_n:c end_avg:g:cyc end_max:g:cyc
ps5: wakewd ok | wakewd10 | | scans:c passes:c armed:g max_age_ms:g:ms ev:c deferred:c word:c timer:c mutex:c owed:c granted:c
# core/target/ps5/ps5_prof.c dump_futex / dump_fastfutex (guest futex counters, cumulative since BOOT; group lines printed once the group has calls, cells are n/avg_us/max_us)
ps5: fx wake | prof15c | | n:c *=[n:c,avg_us:g:us,max_us:g:us]
ps5: fx wait | prof15c | | n:c *=[n:c,avg_us:g:us,max_us:g:us]
ps5: fx requeue | prof15c | | n:c *=[n:c,avg_us:g:us,max_us:g:us]
ps5: fx pi | prof15c | | n:c *=[n:c,avg_us:g:us,max_us:g:us]
ps5: fx other | prof15c | | n:c *=[n:c,avg_us:g:us,max_us:g:us]
ps5: fx flags | prof15 | | private:c shared:c who_over:c
ps5: fx who | prof15c | label | calls:c wake0:c wait:c eagain:c nonblock_avg_us:g:us all_avg_us:g:us
ps5: fx row202 | prof15c | | n:c avg_wall_us:g:us avg_lease_wait_us:g:us avg_linux_us:g:us max_wait_us:g:us
ps5: fastfx | prof15c | | attempts:c hits:c bitset_hits:c refused:c nonempty:c policy:c acct:c args:c
ps5: fastfx wait | prof15c | | attempts:c hits:c equal:c fault:c refused:c
ps5: fastfx yield | prof15c | | attempts:c hits:c busy:c refused:c
ps5: fsplit mm | prof15c | | mf=[n:c,ms:c:ms] ms=[n:c,ms:c:ms] rf=[n:c,ms:c:ms] rs=[n:c,ms:c:ms] vma=[ok:c,retry:c,other:c]
ps5: fsplit io | prof15c | | jf=[n:c,ms:c:ms] js=[n:c,ms:c:ms] lf=[n:c,ms:c:ms] ls=[n:c,ms:c:ms] ff=[n:c,ms:c:ms] fs=[n:c,ms:c:ms] thr_us:g:us
ps5: wakewd rq | wakewd10 | | calls:c tracked:g over:g over_seen:c max_age_ms:g:ms dropped:c ev:c
# compositor/src/backend/ps5/backend.c
VideoOut pressure | pressure60 | | count:c rss_peak_kb:g:KiB
VideoOut flip complete | flip900 | | count:c elapsed:g:s rate:g:Hz rss_rc:g rss_peak_kb:g:KiB gpu_mem_rc:g anon_live:g blob_shm_live:g backing_live:g virgl_ctx_created:c virgl_ctx_destroyed:c virgl_ctx_live:g
VideoOut GetFlipStatus | flip900 | | rc:g displayed_marker:c expected:c
# compositor/src/session_ps5.c host_memory_tick / host_memory_sample
host-memory: own-rss | rss1s | | pid:g current_kb:g:KiB peak_kb:g:KiB pages:g:pages source:g
# gpu-server/core/venus_metrics.c: one line per ring every ~15 s (wall_us is that ring's window) and a final=1 line at ring close
gpud venus ring | event | key=ctx,ring | final:g end_mono_ns:g wall_us:i:us cpu_us:i:us vcsw:i ivcsw:i cap:g bytes:i:B max_bytes:g:B near_full:i top:i nested:i max_batch_cmds:g
# compositor/src/session_ps5.c host_fd_census_sample (parse/format: compositor/src/fd_census.c): the compositor process's own descriptors by kind (kern.proc.filedesc); special = cwd/root/text vnode references (no descriptor number)
host-memory: own-fds vnode-top | hostmem15 | key=rank | count:g path:g
host-memory: own-fds | hostmem15 | | status:g total:g vnode:g socket:g pipe:g kqueue:g shm:g other:g special:g vnode_paths:g nofile_soft:g required:g
# InnerOS-Launcher manager/src/fd_census.c: the same lines from the manager process (ring source "manager"; legacy streams read "manager info: manager: own-fds ...")
manager: own-fds vnode-top | mgr15 | key=rank | count:g path:g
manager: own-fds | mgr15 | | status:g total:g vnode:g socket:g pipe:g kqueue:g shm:g other:g special:g vnode_paths:g nofile_soft:g required:g
host-memory: own-threads | hostmem15 | | status:g pid:g live:g returned:g
host-memory: own-vmmap | hostmem15 | | status:g regions:g page_size:g:B default_virtual:g:B default_resident:g:B shm_virtual:g:B shm_resident:g:B direct_virtual:g:B direct_resident:g:B file_virtual:g:B file_resident:g:B other_virtual:g:B other_resident:g:B
host-memory: | hostmem15 | | mallctl_rc:g allocated:g:B active:g:B resident:g:B mapped:g:B venus_direct_bytes:g:B registrations:g mapped:g direct_pool_bytes:g:B direct_largest_free:g:B direct_largest_start:g direct_query_rc:g direct_free_sample_bytes:g:B direct_free_sample_complete:g
# gpu-server/core/venus_metrics.c
gpud venus backing | hostmem15 | | direct_blob_bytes:g:B fd_blob_bytes:g:B direct_refusals:c retained_bos:g flexible_available:g:B
gpud venus linear | hostmem15 | | shared_live:g pending:g refused:c
# InnerOS-Frontend common/census/ps5wl_heap_account.c: host heap by owner/thread/module.  Bytes are malloc_usable_size of the hooked blocks (the executable and the
# Mesa DSOs built with the allocation wrappers); ctx = the gpud/Venus/virgl context id a thread works for (0 = the process); the 5 s beacon line is census-only
# (no allocator call on the watchdog thread), the 15 s memory sample adds Sony libc's in-use total.  src=ps5wl_heap_account.c text_locked / ps5wl_heap_account_summary
fe: heap | fe5 | | live:g:B peak:g:B top_ctx:g top_live:g:B owners:g drops:c
heap: | hostmem15 | | live:g:B peak:g:B blocks:g libc_inuse:g:B threads=[used:g,cap:g] missed_lock:c table_full:c unmatched_free:c site_full:c
heap-owner: | hostmem15 | key=ctx | live:g:B peak:g:B threads:g allocs:c
heap-module: | hostmem15 | label | live:g:B blocks:g allocs:c
heap-thread: | hostmem15 | key=slot | owner:g role:g live:g:B peak:g:B allocs:c xfree:c:B
heap-site: | hostmem15 | key=rank | live:g:B blocks:g
# common/bigheap (large blocks of the process heap in direct memory): chunks mapped, bytes mapped / live, fallbacks to the SDK allocator by reason
heap-big: | hostmem15 | | chunks:g peak_chunks:g mapped:g:B live:g:B live_peak:g:B allocs:c frees:c maps:c unmaps:c map_failed:c fb_cap:c fb_headroom:c fb_busy:c fb_full:c cap:g:B reserve:g:B
stderr: radv/ps5 submissions: window | radv10 | | count:i kwords:i claim_ms:i:ms copy_ms:i:ms flush_ms:i:ms agc_ms:i:ms suspend_ms:i:ms
"""


def checked_families():
    out = {}
    src = ''
    for raw in CHECKED_TEXT.split('\n'):
        raw = raw.strip()
        if not raw:
            continue
        if raw.startswith('#'):
            src = raw[1:].strip()
            continue
        fam = parse_line(raw, src)
        out[fam.prefix] = fam
    return out


class FamilyTable:
    """Checked + generated families with prefix dispatch."""

    def __init__(self, fmts=None):
        self.by_prefix = {}
        gen = generate(fmts) if fmts else {}
        self.generated_prefixes = set(gen)
        self.by_prefix.update(gen)
        chk = checked_families()
        self.checked_prefixes = set(chk)
        self.by_prefix.update(chk)
        self.index = {}
        for i, fam in enumerate(sorted(self.by_prefix.values(), key=lambda f: -len(f.words))):
            fam.id = fam.prefix
            self.index.setdefault(tuple(fam.words[:2]) if len(fam.words) > 1 else (fam.words[0],), []).append(fam)

    def lookup(self, text):
        """Family whose prefix starts the text (longest wins), or None."""
        w = text.split(' ', 3)
        cands = self.index.get((w[0], w[1]) if len(w) > 1 else (w[0],))
        if cands:
            for fam in cands:
                p = fam.prefix
                if text.startswith(p) and (len(text) == len(p) or text[len(p)] == ' '):
                    return fam
        cands = self.index.get((w[0],))
        if cands:
            for fam in cands:
                p = fam.prefix
                if text.startswith(p) and (len(text) == len(p) or text[len(p)] == ' '):
                    return fam
        return None

    def coverage(self):
        return dict(checked=len(self.checked_prefixes),
                    generated=len(self.generated_prefixes - self.checked_prefixes),
                    typed=len(self.by_prefix))
