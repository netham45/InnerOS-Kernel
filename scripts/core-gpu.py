#!/usr/bin/env python3
"""virtio-gpu gates (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.9, 3.14, 5.5) on the in-kernel core, on a kvmhost slot VM.

    core-gpu.py gpu       BOOT with `--gpu DIR NAME` and a FreeBSD-side fake vtest-4 peer (fixtures/vtest_peer.c) running; native control first (the same peer
                          driven by fixtures/vtest_client.c), then the Linux fixture fixtures/gpu_probe.c through /dev/dri/renderD*: capset equality, context
                          create/destroy x50, blob create/map/coherence both ways/unmap/unref, fenced submits in order across rings (also with a delaying peer),
                          out syncobj, exec refusal (L2), quota error, 64 MiB and many small blobs, capset mismatch, refused server, absent server after BOOT.
    core-gpu.py hotplug   native lost-server control, then >= HOTPLUG_CYCLES (default 20) cycles of `kill -9` of the peer while: an idle context exists / a fence
                          is outstanding / a blob is mapped / a submit is in flight; restart; new contexts must work, old ones fail cleanly, mapped blobs stay
                          readable (stale) and unmap cleanly, no guest hang, no core DEAD, counters back to baseline; SIGTERM cycles; a SIGSTOPped peer.
    core-gpu.py absent    BOOT without any server: clean bounded failures, no hang, no leak, a late peer.
    core-gpu.py selfcheck no VM: checks that every planned step name of every gate is asserted by the code and the other way round.

Every gate keeps its assertions in the ledger (artifacts/core-gpu-<gate>.jsonl or --output); the summary record's `qualified` is authoritative.  Counters:
`lklctl status` (kthreads, upcalls, wired bytes), `lklctl gpu stats` (every counter of the device), the kproc's descriptors (procstat), and the peer's own
statistics (SIGUSR1 -> JSON line in its log).  Knobs (environment): GPU_CONTEXTS (gate explicitly BOOTs with `--gpu-contexts 8` by default; the core's ordinary BOOT default is 32), HOTPLUG_CYCLES (20), GPU_REGION_MIB,
GPU_REQUIRE_SERVER=1.  The tree this runs from is synced to the VM: run it from a frozen copy.
"""
import ast
import importlib.util
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)

# Only this gate's fixtures (the shared builder takes its lists from these module globals for an unknown stage name).
common.ASM_FIXTURES = ()
common.C_FIXTURES = ('kmod_init', 'gpu_probe')

sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
try:
    from k6_probes import default_key   # noqa: E402
except ImportError:                      # selfcheck needs no VM
    default_key = None

GUEST = common.GUEST
OWNER = os.environ.get('SLOT_OWNER_NAME', 'WaylandBridge.GpuGuest')
SERVER_DIR = '/var/run/lkl-desktop'
SOCK = 'gpu-0'
SOCK_PATH = f'{SERVER_DIR}/{SOCK}'
PEER = '/tmp/vtest_peer'
CLIENT = '/tmp/vtest_client'
PEER_LOG = '/tmp/vtest_peer.log'
PEER_PID = '/tmp/vtest_peer.pid'
PEER_OUT = '/tmp/vtest_peer.out'
CAPSET_FILE = '/tmp/vtest_capset.bin'
CONTEXTS = int(os.environ.get('GPU_CONTEXTS', 8))
CYCLES = int(os.environ.get('HOTPLUG_CYCLES', 20))
REGION_MIB = os.environ.get('GPU_REGION_MIB')
# GPU_TOLERATE_LOST_SLOTS=1: diagnostic runs only (a failed context init leaves a LOST slot in the device until a fix lands); such a run is never qualifying.
TOLERATE_LOST = os.environ.get('GPU_TOLERATE_LOST_SLOTS') == '1'
LEAK_FIELDS = tuple(f for f in ('native_fds', 'fences_pending', 'ctx_live', 'ctx_lost_live', 'blobs_live', 'blobs_mapped_live', 'blob_bytes_live', 'nthreads')
                    if not (TOLERATE_LOST and f == 'ctx_lost_live'))
HOT_KINDS = ('idle', 'fence', 'blob', 'inflight')
ENODEV, ENOSPC = 19, 28

# The steps each gate asserts.  `selfcheck` (and the planned list of the summary record) compare them with the literal names used by q.check() in FUNCS.
PLAN = {
    'gpu': dict(funcs=('control_phase', 'gpu_gate'), steps=[
        'peer-up', 'control-selftest', 'control-ctx-50', 'control-blob-64m', 'control-blob-many', 'control-fence', 'control-maxctx', 'control-no-violations',
        'gpu-caps', 'gpu-capset-cached', 'gpu-ctx-50', 'gpu-ctx-counters', 'gpu-blob-coherence', 'gpu-blob-peer-view', 'gpu-blob-counters', 'gpu-fence-order',
        'gpu-fence-peer-order', 'gpu-fence-counters', 'gpu-fence-delayed', 'gpu-syncobj', 'gpu-exec-refused', 'gpu-quota', 'gpu-quota-counters', 'gpu-blob-64m',
        'gpu-blob-many', 'gpu-blob-many-counters', 'gpu-capset-mismatch', 'gpu-capset-mismatch-counted', 'gpu-capset-restored', 'gpu-refused-accept',
        'gpu-refused-create', 'gpu-refused-counted', 'gpu-server-absent', 'gpu-server-absent-counted', 'gpu-peer-no-violations', 'gpu-peer-clean',
        'end-gpu-baseline', 'end-kthreads-baseline', 'end-upcalls-baseline', 'end-wired-unchanged', 'end-kproc-fds', 'end-core-alive']),
    'hotplug': dict(funcs=('hot_cycle', 'hotplug_gate'), steps=[
        'peer-up', 'hot-control-idle', 'hot-control-fence', 'hot-control-blob', 'hot-control-inflight',
        'hot-ready', 'hot-probe-ok', 'hot-new-ctx-refused', 'hot-fence-completed', 'hot-stale-blob', 'hot-core-alive', 'hot-recovered', 'hot-counters',
        'hot-cycles', 'hot-idle', 'hot-fence', 'hot-blob', 'hot-inflight', 'hot-term-cycles', 'hot-stopped-peer', 'hot-stopped-recovers',
        'end-gpu-baseline', 'end-kthreads-baseline', 'end-upcalls-baseline', 'end-wired-unchanged', 'end-kproc-fds', 'end-core-alive']),
    'absent': dict(funcs=('absent_gate',), steps=[
        'absent-ctx-fails', 'absent-counted', 'absent-caps-recorded', 'absent-late-peer-bounded', 'absent-no-leak', 'end-kthreads-baseline', 'end-upcalls-baseline',
        'end-wired-unchanged', 'end-kproc-fds', 'end-core-alive']),
}


def parse_rows(text, fixture):
    rows = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('{') and line.endswith('}'):
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if row.get('fixture') == fixture:
                rows.append(row)
    return rows


def json_lines(text):
    out = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('{') and line.endswith('}'):
            try:
                out.append(json.loads(line))
            except ValueError:
                continue
    return out


def signal_order_violations(events):
    """events: the peer log's `signal` records in log order.  Per (connection, sync object) the values must never go backwards."""
    last, bad = {}, []
    for e in events:
        if e.get('ev') != 'signal' or e.get('sync') is None:
            continue
        key = (e['conn'], e['sync'])
        if key in last and e['value'] < last[key]:
            bad.append(e)
        last[key] = max(e['value'], last.get(key, 0))
    return bad


class Gpu(common.Qualification):
    boot_peer = True

    # ---- plumbing ------------------------------------------------------------------------------------------------------------------------------------

    def setup(self):
        extra = f'--gpu {SERVER_DIR} {SOCK} --gpu-contexts {CONTEXTS}'
        if REGION_MIB:
            extra += f' --gpu-region-mib {REGION_MIB}'
        if os.environ.get('GPU_REQUIRE_SERVER') == '1' and self.boot_peer:
            extra += ' --gpu-require-server'
        os.environ['K2_BOOT_EXTRA'] = (os.environ.get('K2_BOOT_EXTRA', '') + ' ' + extra).strip()
        self.consumed = set()
        super().setup()

    def control(self, step, *arguments, required=True):
        if step == 'boot':
            self.prepare_native()
        return super().control(step, *arguments, required=required)

    def prepare_native(self):
        """Before BOOT: the server directory, the native peer and control client built in the VM from the same sources, and (unless the gate boots without a
        server) the peer itself: Linux's virtio-gpu driver reads the capset at probe time, so the server must be there when the core boots."""
        self.run('gpu-server-dir', f'kill -9 $(cat {PEER_PID}) 2>/dev/null; rm -rf {SERVER_DIR} && mkdir -p {SERVER_DIR} && chmod 755 {SERVER_DIR}', required=False)
        self.invoke('sync-gpu-fixtures', 'sync', 'fixtures/vtest_peer.c', 'fixtures/vtest_client.c', 'fixtures/gpu_proto.h')
        build = self.run('build-gpu-native', f'cd {GUEST}/fixtures && cc -O2 -pthread -Wall -Wextra -o {PEER} vtest_peer.c && cc -O2 -Wall -Wextra -o {CLIENT} vtest_client.c', 180)
        self.emit(dict(kind='diagnostic', step='native-build-warnings', stderr=build.get('stderr', '')[-3000:], stdout=build.get('stdout', '')[-3000:]))
        if self.boot_peer:
            self.start_peer('peer-boot')

    def mgmt(self, step, remote, timeout=60):
        """A command in its own management ssh session (background servers: `run` waits for every descendant of its script)."""
        key = default_key()
        command = ['ssh', '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                   '-o', 'ConnectTimeout=15', '-o', f'ProxyCommand=ssh -o BatchMode=yes {shlex.quote(self.args.host)} -W %h:%p', '-p', str(2300 + self.args.slot * 10),
                   'root@127.0.0.1', '/bin/sh -c ' + shlex.quote(remote)]
        started = time.monotonic()
        result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
        self.emit(dict(kind='command', step=step, command=['mgmt', remote], exit_status=result.returncode, timed_out=False,
                       stdout=result.stdout, stderr=result.stderr[-2000:], elapsed_seconds=time.monotonic() - started))
        if result.returncode != 0:
            raise common.Failure(step + ': ' + (result.stdout + result.stderr)[-1500:])
        return result.stdout

    def start_peer(self, step, *extra):
        """(Re)start the peer; its previous log is kept as PEER_LOG.old.  Returns its pid."""
        self.mgmt(step, f'kill -9 $(cat {PEER_PID}) 2>/dev/null; sleep 0.2; mv -f {PEER_LOG} {PEER_LOG}.old 2>/dev/null; rm -f {SOCK_PATH}; '
                        f'nohup {PEER} {SERVER_DIR} {SOCK} --log {PEER_LOG} {" ".join(extra)} </dev/null >{PEER_OUT} 2>&1 & echo $! > {PEER_PID}; '
                        f'sleep 0.5; test -S {SOCK_PATH}')
        return int(self.mgmt(step + '-pid', f'cat {PEER_PID}').strip())

    def kill_peer(self, step, sig='KILL'):
        self.run(step, f'kill -{sig} $(cat {PEER_PID}) 2>/dev/null; sleep 0.3; true', required=False)

    def peer_count(self, step, pattern):
        out = self.run(step, f"grep -c {shlex.quote(pattern)} {PEER_LOG}; true", required=False).get('stdout', '').strip().splitlines()
        return int(out[-1]) if out and out[-1].isdigit() else 0

    def peer_count_until(self, step, pattern, want, timeout=15):
        """peer_count until it reaches `want` (the guest's UNREF/close reaches the peer asynchronously)."""
        deadline = time.monotonic() + timeout
        while True:
            n = self.peer_count(step, pattern)
            if n >= want or time.monotonic() >= deadline:
                return n
            time.sleep(0.5)

    def peer_events(self, step, ev, limit=4000):
        out = self.run(step, f"grep {shlex.quote(chr(34) + 'ev' + chr(34) + ':' + chr(34) + ev + chr(34))} {PEER_LOG} | tail -n {limit}; true", required=False)
        return json_lines(out.get('stdout', ''))

    def peer_stats(self, step):
        """SIGUSR1: the peer appends a `stats` line to its log."""
        self.run(step + '-signal', f'kill -USR1 $(cat {PEER_PID}); sleep 0.4', required=False)
        rows = self.peer_events(step, 'stats', 20)
        self.check(step + '-schema', bool(rows), rows, blocked=True)
        return rows[-1]

    def status(self, step):
        rows = self.control(step, 'status')
        row = next((r for r in rows if r.get('operation') == 'status'), None)
        self.check(step + '-schema', row is not None, rows, blocked=True)
        return row

    def gpu(self, step):
        rows = self.control(step, 'gpu', 'stats')
        row = next((r for r in rows if r.get('operation') == 'gpu' and r.get('action') == 'stats'), None)
        self.check(step + '-schema', row is not None, rows, blocked=True)
        return row

    def gpu_settled(self, step, base, fields=LEAK_FIELDS, timeout=20):
        """`lklctl gpu stats` until every field in `fields` is back at `base` (teardown is asynchronous), or the timeout; returns the last sample."""
        deadline = time.monotonic() + timeout
        while True:
            g = self.gpu(step)
            if all(g.get(f) == base.get(f) for f in fields) or time.monotonic() >= deadline:
                return g
            time.sleep(0.5)

    def core_alive(self, step):
        rows = self.control(step, 'state')
        return any(r.get('operation') == 'state' and r.get('state') == 2 for r in rows)

    def kproc_fds(self, step):
        out = self.run(step, "p=$(ps -axo pid,comm | awk '$2==\"lkl\"{print $1; exit}'); procstat -f $p | wc -l").get('stdout', '').strip()
        self.check(step + '-count', out.isdigit() and int(out) > 0, out)
        return int(out)

    def probe(self, step, *args):
        """Run gpu_probe in the guest to completion; its JSON row (the row of THIS mode: a controller `go` may print while a `hot` probe ends)."""
        pid = self.spawn(step, self.fixture_dir_linux + '/gpu_probe-linux', *args, console=True)
        self.wait(step, pid, expected_status=None)
        return self.collect(step, 1, pred=lambda r: r.get('mode') == args[0] and r.get('event') != 'ready')[0]

    def probe_spawn(self, step, *args):
        return self.spawn(step, self.fixture_dir_linux + '/gpu_probe-linux', *args, console=True)

    def collect(self, step, expected=1, timeout=45, pred=None, fixture='gpu_probe', soft=False):
        """The next `expected` not yet consumed rows of `fixture` that satisfy `pred` (rows are consumed by position in the console log)."""
        deadline = time.monotonic() + timeout
        while True:
            text = self.logs(step + '-out')
            fresh = [(i, r) for i, r in enumerate(parse_rows(text, fixture)) if (fixture, i) not in self.consumed and (pred is None or pred(r))]
            if len(fresh) >= expected:
                for i, _ in fresh[:expected]:
                    self.consumed.add((fixture, i))
                return [r for _, r in fresh[:expected]]
            if time.monotonic() >= deadline:
                if soft:
                    return []
                self.check(step + '-output', False, dict(have=len(fresh), want=expected, tail=text[-1500:]))
            time.sleep(0.3)

    def native(self, step, *args, limit=180):
        """vtest_client against the peer, natively in the VM; its JSON row (None when it printed none)."""
        out = self.run(step, f'{CLIENT} {SOCK_PATH} {shlex.join(map(str, args))}', limit, required=False)
        rows = parse_rows(out.get('stdout', ''), 'vtest_client')
        return rows[-1] if rows else dict(ok=False, raw=out)


# ---- shared phases -------------------------------------------------------------------------------------------------------------------------------------

def control_phase(q):
    """The control: the same peer, driven natively by the tiny vtest client (what the core's FreeBSD-side client does, no Linux, no DRM)."""
    q.check('peer-up', q.run('peer-socket', f'test -S {SOCK_PATH}', required=False).get('exit_status') == 0)
    r = q.native('control-selftest-run', 'selftest')
    q.check('control-selftest', r.get('ok') is True, r)
    q.emit(dict(kind='control', step='native-selftest', result=r))
    r = q.native('control-ctx-run', 'ctx', 50)
    q.check('control-ctx-50', r.get('ok') is True and r.get('failed_contexts') == 0, r)
    r = q.native('control-blob-64m-run', 'blob', 64 << 20, 1)
    q.check('control-blob-64m', r.get('ok') is True, r)
    r = q.native('control-blob-many-run', 'blob', 4096, 300)
    q.check('control-blob-many', r.get('ok') is True and r.get('blobs') == 300, r)
    q.start_peer('control-peer-delay', '--delay-ms', '25')
    r = q.native('control-fence-run', 'fence', 4, 12)
    q.check('control-fence', r.get('ok') is True and r.get('order_violations') == 0 and r.get('completed') == 48, r)
    q.start_peer('control-peer-maxctx', '--max-ctx', '4')
    r = q.native('control-maxctx-run', 'maxctx', 4)
    q.check('control-maxctx', r.get('ok') is True, r)
    stats = q.peer_stats('control-peer-stats')
    q.check('control-no-violations', stats.get('violations') == 0 and stats.get('blobs_live') == 0, stats)
    q.start_peer('control-peer-restore')


# ---- gate: gpu -----------------------------------------------------------------------------------------------------------------------------------------

def gpu_gate(q):
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    gb = q.gpu('baseline-gpu')
    q.emit(dict(kind='baseline', status=base, gpu=gb, kproc_fds=base_fds))
    control_phase(q)

    # --- capset equality: the guest's GET_CAPS bytes are the peer's ---
    r = q.probe('caps', 'caps', '--expect-builtin')
    q.check('gpu-caps', r.get('ok') is True, r)
    g = q.gpu('after-caps')
    q.check('gpu-capset-cached', g.get('capset_size') == 160, g)

    # --- contexts x50 ---
    before = q.gpu('before-ctx')
    r = q.probe('ctx50', 'ctx', 50)
    q.check('gpu-ctx-50', r.get('ok') is True and r.get('failed_contexts') == 0, r)
    after = q.gpu_settled('after-ctx', gb)
    q.check('gpu-ctx-counters', after['ctx_created'] - before['ctx_created'] >= 50 and after['ctx_destroyed'] - before['ctx_destroyed'] >= 50 and
            after['ctx_live'] == gb['ctx_live'] and after['ctx_lost_live'] == gb['ctx_lost_live'], dict(before=before, after=after))

    # --- blobs: both directions without a copy ---
    before = q.gpu('before-blob')
    checks_before = q.peer_count('peer-blobcheck-before', '"ev":"blobcheck"')
    r = q.probe('blob4', 'blob', 4096, 4)
    q.check('gpu-blob-coherence', r.get('ok') is True and r.get('pattern_a_ok') == 4 and r.get('pattern_c_ok') == 4, r)
    ok_checks = q.peer_count('peer-blobcheck-ok', '"ev":"blobcheck".*"ok":1')
    bad_checks = q.peer_count('peer-blobcheck-bad', '"ev":"blobcheck".*"ok":0')
    # state C: the blob was unref'ed, or dropped with its connection (the guest's last UNREF can follow CTX_DESTROY)
    c_unrefs = q.peer_count_until('peer-unref-C', '"state":"C"', 4)
    q.check('gpu-blob-peer-view', ok_checks >= 4 and bad_checks == 0 and c_unrefs >= 4, dict(ok_checks=ok_checks, bad_checks=bad_checks, unref_C=c_unrefs, before=checks_before,
                                                                           unrefs=q.peer_events('peer-unrefs', 'unref', 40), drops=q.peer_events('peer-drops', 'blob_drop', 40)))
    after = q.gpu_settled('after-blob', gb)
    q.check('gpu-blob-counters', all(after[k] - before[k] == 4 for k in ('blobs_created', 'blobs_mapped', 'blobs_unmapped', 'blobs_unref')) and
            after['blobs_live'] == 0 and after['blobs_mapped_live'] == 0 and after['blob_bytes_live'] == gb['blob_bytes_live'], dict(before=before, after=after))

    # --- fences: in order per ring, across rings ---
    before = q.gpu('before-fence')
    r = q.probe('fence', 'fence', 4, 8)
    q.check('gpu-fence-order', r.get('ok') is True and r.get('order_violations') == 0 and r.get('completed') == 32, r)
    sig = q.peer_events('peer-signals', 'signal')
    q.check('gpu-fence-peer-order', len(sig) >= 32 and not signal_order_violations(sig), dict(n=len(sig), bad=signal_order_violations(sig)[:5]))
    after = q.gpu_settled('after-fence', gb)
    q.check('gpu-fence-counters', after['fences_submitted'] - before['fences_submitted'] >= 32 and
            after['fences_completed'] - before['fences_completed'] == after['fences_submitted'] - before['fences_submitted'] and
            after['fences_failed'] == before['fences_failed'] and after['fences_pending'] == 0, dict(before=before, after=after))
    q.start_peer('peer-delay', '--delay-ms', '25')
    r = q.probe('fence-delayed', 'fence', 3, 6)
    q.check('gpu-fence-delayed', r.get('ok') is True and r.get('order_violations') == 0 and r.get('completed') == 18, r)
    q.start_peer('peer-plain')
    r = q.probe('syncobj', 'syncobj')
    q.check('gpu-syncobj', r.get('ok') is True, r)

    # --- exec refusal (L2) ---
    r = q.probe('exec', 'exec')
    q.check('gpu-exec-refused', r.get('ok') is True, r)

    # --- quota: CONTEXTS live contexts, the next fails with ENOSPC (L1) ---
    before = q.gpu('before-quota')
    r = q.probe('quota', 'quota', CONTEXTS)
    q.check('gpu-quota', r.get('ok') is True and r.get('opened') == CONTEXTS and r.get('first_errno') == ENOSPC, r)
    after = q.gpu_settled('after-quota', gb)
    q.check('gpu-quota-counters', after['ctx_rejected'] > before['ctx_rejected'] and after['ctx_live'] == gb['ctx_live'] and (TOLERATE_LOST or after['ctx_lost_live'] == gb['ctx_lost_live']),
            dict(before=before, after=after))

    # --- big and many ---
    r = q.probe('blob64m', 'blob', 64 << 20, 1)
    q.check('gpu-blob-64m', r.get('ok') is True and r.get('pattern_c_ok') == 1, r)
    before = q.gpu('before-many')
    r = q.probe('many', 'many', 1000)
    q.check('gpu-blob-many', r.get('ok') is True and r.get('created') == 1000, r)
    after = q.gpu_settled('after-many', gb)
    q.check('gpu-blob-many-counters', after['blobs_created'] - before['blobs_created'] >= 1000 and after['blobs_unref'] - before['blobs_unref'] >= 1000 and
            after['blobs_live'] == 0 and after['blobs_mapped_live'] == 0 and after['blob_bytes_live'] == gb['blob_bytes_live'], dict(before=before, after=after))

    stats = q.peer_stats('peer-stats-final')
    q.check('gpu-peer-no-violations', stats.get('violations') == 0, stats)
    q.check('gpu-peer-clean', stats.get('blobs_live') == 0 and stats.get('conns_live') == 0, stats)

    # --- a server with another capset: every new context is refused (the capset is compared on each), and back to normal with the right one ---
    q.run('make-capset', f'head -c 200 /dev/urandom > {CAPSET_FILE}')
    before = q.gpu('before-mismatch')
    q.start_peer('peer-other-capset', '--capset-file', CAPSET_FILE)
    r = q.probe('capset-mismatch', 'ctxfail', 2000, 'ENODEV')
    q.check('gpu-capset-mismatch', r.get('ok') is True, r)
    after = q.gpu('after-mismatch')
    q.check('gpu-capset-mismatch-counted', after['capset_mismatch'] > before['capset_mismatch'], dict(before=before, after=after))
    q.start_peer('peer-capset-restored')
    r = q.probe('capset-restored', 'ctx', 3)
    q.check('gpu-capset-restored', r.get('ok') is True, r)

    # --- refused server: accepts then closes before / during CREATE_RENDERER = capacity refusal (guest ENOSPC, handshake_refused); an absent server stays ENODEV ---
    before = q.gpu('before-refused')
    q.start_peer('peer-refuse-accept', '--refuse-context')
    r = q.probe('refused-accept', 'ctxfail', 2000, 'ENOSPC')
    q.check('gpu-refused-accept', r.get('ok') is True, r)
    q.start_peer('peer-refuse-create', '--refuse-context=create')
    r = q.probe('refused-create', 'ctxfail', 2000, 'ENOSPC')
    q.check('gpu-refused-create', r.get('ok') is True, r)
    after = q.gpu('after-refused')
    q.check('gpu-refused-counted', after['ctx_lost'] - before['ctx_lost'] >= 2, dict(before=before, after=after))

    # --- no server at all (killed after BOOT, socket file left behind: ECONNREFUSED; then removed: ENOENT) ---
    before = q.gpu('before-absent')
    q.start_peer('peer-for-absent')
    q.kill_peer('peer-kill-absent', 'KILL')
    r = q.probe('absent-refused', 'ctxfail', 1000, 'ENODEV')
    q.run('absent-unlink', f'rm -f {SOCK_PATH}')
    r2 = q.probe('absent-enoent', 'ctxfail', 1000, 'ENODEV')
    q.check('gpu-server-absent', r.get('ok') is True and r2.get('ok') is True, [r, r2])
    after = q.gpu('after-absent')
    q.check('gpu-server-absent-counted', after['connect_failures'] - before['connect_failures'] >= 2, dict(before=before, after=after))

    # --- leaks ---
    time.sleep(3.0)
    end = q.status('end-state')
    endg = q.gpu_settled('end-gpu', gb)
    q.check('end-gpu-baseline', all(endg.get(f) == gb.get(f) for f in LEAK_FIELDS), dict(base=gb, end=endg))
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-baseline', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds, dict(base=base_fds))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---- gate: hotplug -------------------------------------------------------------------------------------------------------------------------------------

def hot_cycle(q, index, kind, sig, base):
    q.start_peer(f'hot-peer-{index}')
    pid = q.probe_spawn(f'hot-probe-{index}', 'hot', kind)
    ready = q.collect(f'hot-ready-{index}', 1, 60, pred=lambda r: r.get('event') == 'ready')[0]
    q.check('hot-ready', ready.get('event') == 'ready' and ready.get('kind') == kind, ready)
    if kind != 'inflight':                      # the in-flight submit kills the peer itself
        q.kill_peer(f'hot-kill-{index}', sig)
        time.sleep(0.6)
        q.probe(f'hot-go-{index}', 'go')
    deadline = time.monotonic() + 150
    row = None
    while row is None:
        got = q.collect(f'hot-result-{index}', 1, 10, pred=lambda r: r.get('mode') == 'hot' and r.get('event') != 'ready', soft=True)
        if got:
            row = got[0]
        elif time.monotonic() > deadline:
            q.any_timeout = True
            q.check('hot-probe-ok', False, dict(kind=kind, cycle=index, error='no result row: the probe did not exit (guest hang)'))
    q.wait(f'hot-reap-{index}', pid, expected_status=None)
    q.check('hot-probe-ok', row.get('ok') is True, dict(kind=kind, cycle=index, row=row))
    q.check('hot-new-ctx-refused', row.get('new_ctx_errno') == ENODEV and row.get('new_ctx_ms', 99999) < 2500, row)
    if kind in ('fence', 'inflight'):
        q.check('hot-fence-completed', row.get('fence_signalled') == 1, row)
    if kind == 'blob':
        q.check('hot-stale-blob', row.get('stale_mismatch') == 0 and row.get('gem_close_errno') == 0, row)
    q.check('hot-core-alive', q.core_alive(f'hot-core-{index}'))
    q.kill_peer(f'hot-ensure-dead-{index}', 'KILL')
    q.start_peer(f'hot-peer-restart-{index}')
    r = q.probe(f'hot-recover-{index}', 'ctx', 3)
    q.check('hot-recovered', r.get('ok') is True, r)
    g = q.gpu_settled(f'hot-settle-{index}', base)
    q.check('hot-counters', all(g.get(f) == base.get(f) for f in LEAK_FIELDS), dict(cycle=index, kind=kind, base=base, now=g))
    return row


def hotplug_gate(q):
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    gb = q.gpu('baseline-gpu')
    q.emit(dict(kind='baseline', status=base, gpu=gb, kproc_fds=base_fds))
    q.check('peer-up', q.run('peer-socket', f'test -S {SOCK_PATH}', required=False).get('exit_status') == 0)
    # native control: the same four situations without Linux
    for kind in HOT_KINDS:
        pid = q.start_peer(f'control-peer-{kind}')
        r = q.native(f'control-lost-{kind}-run', 'lost', kind, pid)
        q.check('hot-control-' + kind, r.get('ok') is True, r)
    q.start_peer('control-restore')
    # the cycles
    done = dict.fromkeys(HOT_KINDS, 0)
    for i in range(CYCLES):
        kind = HOT_KINDS[i % len(HOT_KINDS)]
        hot_cycle(q, i, kind, 'KILL', gb)
        done[kind] += 1
    q.check('hot-cycles', sum(done.values()) >= 20 and sum(done.values()) == CYCLES, done)
    for kind in HOT_KINDS:
        q.check('hot-' + kind, done[kind] >= 1 if CYCLES < 20 else done[kind] >= 5, done)
    # graceful end of the server (SIGTERM unlinks the socket): the same situations
    terms = 0
    for i, kind in enumerate(HOT_KINDS):
        if kind != 'inflight':
            hot_cycle(q, 1000 + i, kind, 'TERM', gb)
            terms += 1
    q.check('hot-term-cycles', terms == 3, terms)
    # a peer that never answers: SIGSTOP; new contexts fail within a bounded time (a step times out at 10 s), then everything recovers
    pid = q.start_peer('stop-peer')
    q.run('stop-peer-stop', f'kill -STOP {pid}', required=False)
    r = q.probe('stopped-ctx', 'ctxfail', 20000, 'ENODEV', 'ETIMEDOUT')
    q.check('hot-stopped-peer', r.get('ok') is True, r)
    q.run('stop-peer-cont', f'kill -CONT {pid}', required=False)
    q.kill_peer('stop-peer-kill', 'KILL')
    q.start_peer('stop-peer-restart')
    r = q.probe('stopped-recover', 'ctx', 3)
    q.check('hot-stopped-recovers', r.get('ok') is True, r)
    q.kill_peer('final-peer-stop', 'TERM')
    time.sleep(3.0)
    end = q.status('end-state')
    endg = q.gpu_settled('end-gpu', gb)
    q.check('end-gpu-baseline', all(endg.get(f) == gb.get(f) for f in LEAK_FIELDS), dict(base=gb, end=endg))
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-baseline', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds, dict(base=base_fds))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---- gate: absent --------------------------------------------------------------------------------------------------------------------------------------

def absent_gate(q):
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    gb = q.gpu('baseline-gpu')
    r = q.probe('absent-ctx', 'ctxfail', 2000, 'ENODEV', 'EINVAL')           # EINVAL: the driver never saw a capset (the server was down at probe time)
    q.check('absent-ctx-fails', r.get('ok') is True, r)
    g = q.gpu('after-absent')
    q.check('absent-counted', g['connect_failures'] >= 1, g)
    r = q.probe('absent-caps', 'caps')                                       # informational: which parameters/capsets the driver reports without a server
    q.emit(dict(kind='diagnostic', step='absent-caps', row=r))
    q.check('absent-caps-recorded', bool(r), r)
    q.start_peer('late-peer')
    r = q.probe('late-peer-ctx', 'ctxtry', 12000)
    q.emit(dict(kind='diagnostic', step='late-peer-outcome', row=r))
    q.check('absent-late-peer-bounded', r.get('ok') is True, r)
    q.kill_peer('late-peer-stop', 'TERM')
    time.sleep(2.0)
    g = q.gpu_settled('absent-settle', gb)
    q.check('absent-no-leak', all(g.get(f) == gb.get(f) for f in LEAK_FIELDS if f != 'native_fds') and g.get('native_fds', 0) <= gb.get('native_fds', 0) + 1, dict(base=gb, now=g))
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-baseline', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))
    q.check('end-core-alive', q.core_alive('end-core-state'))


GATES = {'gpu': gpu_gate, 'hotplug': hotplug_gate, 'absent': absent_gate}


def planned_steps():
    """Names of the literal q.check('...') calls of the gate functions, per gate."""
    tree = ast.parse(Path(__file__).read_text())
    funcs = {n.name: n for n in tree.body if isinstance(n, ast.FunctionDef)}
    found = {}
    for gate, plan in PLAN.items():
        names = set()
        for fname in plan['funcs']:
            for node in ast.walk(funcs[fname]):
                if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == 'check' and node.args \
                        and isinstance(node.args[0], ast.Constant) and isinstance(node.args[0].value, str):
                    names.add(node.args[0].value)
                # `'hot-' + kind` style names: checked through PLAN only
                if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == 'check' and node.args \
                        and isinstance(node.args[0], ast.BinOp) and isinstance(node.args[0].left, ast.Constant):
                    if node.args[0].left.value == 'hot-control-':
                        names.update('hot-control-' + k for k in HOT_KINDS)
                    if node.args[0].left.value == 'hot-':
                        names.update('hot-' + k for k in HOT_KINDS)
        found[gate] = names
    return found


def selfcheck():
    found = planned_steps()
    report = {}
    ok = True
    for gate, plan in PLAN.items():
        planned, seen = set(plan['steps']), found[gate]
        report[gate] = dict(planned=len(planned), asserted=len(seen), planned_not_asserted=sorted(planned - seen), asserted_not_planned=sorted(seen - planned),
                            duplicates=len(plan['steps']) - len(planned))
        ok = ok and planned == seen and len(plan['steps']) == len(planned)
    print(json.dumps(dict(kind='selfcheck', ok=ok, gates=report), indent=1, sort_keys=True))
    return 0 if ok else 1


def guard(argv):
    """Destructive slot operations (up/reset/run) only on a slot this agent owns."""
    slot = 1
    for n, a in enumerate(argv):
        if a == '--slot' and n + 1 < len(argv):
            slot = int(argv[n + 1])
        elif a.startswith('--slot='):
            slot = int(a.split('=', 1)[1])
    record = Path(os.environ.get('SLOT_OWNER_RECORD', ROOT / 'artifacts/slot-owners.json'))
    result = subprocess.run([sys.executable, str(ROOT / 'scripts/slot_owner_guard.py'), str(slot), OWNER, '--record', str(record)], capture_output=True, text=True)
    if result.returncode != 0:
        sys.exit(f'slot guard refused: {result.stdout}{result.stderr}'.strip())


def main():
    gates = tuple(GATES)
    if len(sys.argv) < 2 or sys.argv[1] not in gates + ('selfcheck',):
        sys.exit('usage: core-gpu.py {gpu|hotplug|absent|selfcheck} [harness options: --slot N --tier 11|11.0|14 --blob ... --output ...]')
    gate = sys.argv.pop(1)
    if gate == 'selfcheck':
        return selfcheck()
    guard(sys.argv[1:])
    options = sys.argv[1:]
    if '--output' not in options:
        sys.argv.extend(['--output', str(ROOT / f'artifacts/core-gpu-{gate}.jsonl')])
    if '--ram-mib' not in options:
        sys.argv.extend(['--ram-mib', '512'])
    Gpu.boot_peer = gate != 'absent'
    q = Gpu('gpu')
    q.planned = list(PLAN[gate]['steps'])
    return q.execute(GATES[gate])


if __name__ == '__main__':
    sys.exit(main())
