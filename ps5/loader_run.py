#!/usr/bin/env python3
"""One owned console run of the standalone module loader (deploy, launch, collect, confirm clean).

Default is a DRY RUN: every offline gate runs, the exact plan is printed, the console is never contacted.
A real run needs `--launch --confirm-launch <first 16 hex of the ELF sha256>` Nothing here calls ps5ctl upload/run/launch: deploy and launch go through
`console.Client` (FTP 2121 + Payload Manager POST), which refuses unless `console.py ps` shows the idle baseline.

Sequence of a real run (every step's real result is kept in the evidence directory):
  1. offline: receipt vs ELF sha256, blob validator port, question/evidence present, collector rule
  2. idle baseline check, RUNS.tsv row written BEFORE anything is uploaded (verdict PENDING)
  3. FTP blob + ELF (verified), idle baseline re-check, collector started, Payload Manager launch
  4. monitor: collector markers (silence rule), `ps` for the loader process; bounded by --max-seconds
  5. on silence/deadline: ONE exact-PID kill (only when exactly one loader process is listed), 60 s wait
  6. `ps` must return to the idle baseline; otherwise `restart_required` is recorded loudly
A session loader (PHASE3_SESSION_MODE) additionally needs --session iface|core:0..6[:mib=N|:rung=N (stage 6)][:keep=0|1][:memsurvey=0|1][:dmemwalk=0|1][:memself=0|1][:memproj=0|1][:linger=0|1][:route=0|1][:attach=0|1][:bind=0|1][:prepare=0|1][:noreap=0|1][:ramtest=0|1][:blkprobe=0|1]|core:none|sys:<call>:<op>:<buf>[:<init hex>]; the config is written to the
run directory, digest-bound to the blob and uploaded between blob and ELF.
Exit status: 0 only for loader status 0 and a clean console; 2 gate refused, 3 upload failed, 4 launch failed,
5 loader/collector failure, 6 killed or timed out, 7 console not clean (PS5 needs restart).
"""
import argparse
import contextlib
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import threading
import time
from datetime import datetime, timezone

sys.path.insert(0, str(Path(__file__).resolve().parent))
import console  # noqa: E402
import loader_ack_collector  # noqa: E402
import loader_blob
import loader_session  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
RUNS = ROOT / 'ps5/RUNS.tsv'
EVIDENCE_ROOT = ROOT / 'artifacts/ps5'
# Same exact-PID kill tool and flags as ps5/live/payload_safety.py (the reviewed owned-stop path).
PS5CTL = '/home/netham45/ps5_wayland/tools/ps5ctl'
KERNEL_PROCESS_NAMES = frozenset({'kernel', 'lkl', 'idle', 'intr', 'geom', 'init', 'elfldr.elf', 'pldmgr.elf', 'ftpsrv.elf', 'ftpsrv-ps5.elf'})   # never the loader, whatever else is true
EXIT_GATE, EXIT_UPLOAD, EXIT_LAUNCH, EXIT_LOADER, EXIT_KILLED, EXIT_DIRTY = 2, 3, 4, 5, 6, 7


class Refused(Exception):
    pass


def utc_stamp():
    return datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')


def one_line(text):
    return ' '.join(str(text).split())


def append_runs_row(path, ts, elf_sha, parent_sha, change, verdict, first_fatal):
    fields = [ts, elf_sha, parent_sha, one_line(change), one_line(verdict), one_line(first_fatal)]
    row = '\t'.join(fields) + '\n'
    fd = os.open(path, os.O_RDWR | os.O_APPEND)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        size = os.fstat(fd).st_size
        if size and os.pread(fd, 1, size - 1) != b'\n':
            os.write(fd, b'\n')
        os.write(fd, row.encode())
        os.fsync(fd)
    finally:
        os.close(fd)


def update_runs_row(path, ts, elf_sha, verdict, first_fatal):
    """Rewrite only this run's own row (matched by ts + ELF sha); everything else stays byte-identical."""
    fd = os.open(path, os.O_RDWR)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        lines = os.read(fd, os.fstat(fd).st_size).decode().split('\n')
        hits = [i for i, line in enumerate(lines) if line.startswith(ts + '\t' + elf_sha + '\t')]
        if len(hits) != 1:
            raise Refused(f'RUNS.tsv has {len(hits)} rows for {ts}')
        cols = lines[hits[0]].split('\t')
        cols[4], cols[5] = one_line(verdict), one_line(first_fatal)
        lines[hits[0]] = '\t'.join(cols)
        os.lseek(fd, 0, os.SEEK_SET)
        os.ftruncate(fd, 0)
        os.write(fd, '\n'.join(lines).encode())
        os.fsync(fd)
    finally:
        os.close(fd)


def load_inputs(args):
    receipt = json.loads(Path(args.receipt).read_text())
    elf_path = Path(receipt['elf'])
    if not elf_path.is_absolute():
        elf_path = Path(args.receipt).resolve().parent / elf_path
    elf = elf_path.read_bytes()
    ending = getattr(args, 'session', '') == 'end'
    blob = None if ending else Path(args.blob).read_bytes() if args.blob else None
    if blob is None and not ending:
        raise Refused('--blob is required (except for --session end)')
    elf_sha = hashlib.sha256(elf).hexdigest()
    blob_sha = hashlib.sha256(blob).hexdigest() if blob is not None else None
    if elf_sha != receipt['elf_sha256']:
        raise Refused(f'ELF {elf_path} sha256 {elf_sha} differs from its build receipt {receipt["elf_sha256"]}')
    view = {}
    if blob is not None:
        table_loader = any(p.get('name') == 'standalone-9b-fw-table.patch'
                           for p in receipt.get('patches', []))
        code, view = loader_blob.validate(blob, require_table=table_loader)
        if code:
            detail = ' (requires a blob built for the verified table ID set)' if table_loader and code == loader_blob.CAP_ERROR else ''
            raise Refused(f'blob fails the loader validator port: {loader_blob.NAMES.get(code, code)}{detail}')
    for key in ('source_state', 'knobs', 'patches', 'toolchain'):
        if key not in receipt:
            raise Refused(f'build receipt lacks {key}: the ELF is not built from a recorded source state')
    if not (args.question or '').strip() or not (args.evidence or '').strip():
        raise Refused('--question and --evidence are required: every run states the one question it answers '
                      'and the evidence that will answer it (KERNEL_LKL_PLAN run discipline)')
    ack = 'PHASE3_ACK_CHANNEL' in receipt['knobs']
    if ack and args.collector == 'none':
        raise Refused('this ELF has PHASE3_ACK_CHANNEL: its loader waits for a collector; use --collector ack/gateway')
    if not ack and args.collector != 'none':
        raise Refused('this ELF has no PHASE3_ACK_CHANNEL: there is nothing to collect (--collector none)')
    if 'PHASE3_IFACE_MODE' in receipt['knobs'] and args.collector != 'gateway':
        raise Refused('PHASE3_IFACE_MODE is driven by tools/lkl-ifacetest/ps5_iface_gateway.py: --collector gateway')
    session_elf = 'PHASE3_SESSION_MODE' in receipt['knobs']
    loop_elf = 'PHASE3_SESSION_LOOP' in receipt['knobs']
    if (getattr(args, 'more', False) or getattr(args, 'continue_session', False) or ending) and not loop_elf:
        raise Refused('--more / --continue-session / --session end need an ELF built with PHASE3_SESSION_LOOP')
    if ending and not getattr(args, 'continue_session', False):
        raise Refused('--session end only makes sense with --continue-session (the loop loader must be resident)')
    args.session = getattr(args, 'session', '')
    args.session_text = None
    if session_elf != bool(args.session):
        raise Refused('--session is required for (and only for) an ELF built with PHASE3_SESSION_MODE: it tells the '
                      'loader what to do with the blob (iface, core:0..6[:mib=N][:keep=0|1][:memsurvey=0|1][:dmemwalk=0|1][:memself=0|1][:memproj=0|1][:linger=0|1][:route=0|1][:attach=0|1][:bind=0|1][:prepare=0|1][:noreap=0|1][:ramtest=0|1][:blkprobe=0|1], core:none)')
    if session_elf:
        try:
            args.session_text = loader_session.spec_to_text(args.session, view.get('digest'))
        except ValueError as error:
            raise Refused(str(error))
        if args.session == 'end' and args.collector != 'ack':
            raise Refused('a session `end` step is collected by the plain ack collector: --collector ack')
        if args.session == 'iface' and args.collector != 'gateway':
            raise Refused('a session `iface` run is driven by tools/lkl-ifacetest/ps5_iface_gateway.py: --collector gateway')
        if args.session.startswith(('core:', 'sys:')) and args.collector != 'ack':
            raise Refused('a session core or sys run is collected by the plain ack collector: --collector ack')
    console.Client.loader_gate(elf, blob, args.safe)
    return receipt, elf_path, elf_sha, blob_sha, view


class Run:
    def __init__(self, args, receipt, elf_path, elf_sha, blob_sha, client=None):
        self.args, self.receipt, self.elf_path = args, receipt, elf_path
        self.elf_sha, self.blob_sha = elf_sha, blob_sha
        self.client = client or console.Client()
        self.ts = utc_stamp()
        self.dir = Path(args.evidence_root) / f'{self.ts}-loader-{args.label}'
        self.result = {'ts': self.ts, 'label': args.label, 'elf_sha256': elf_sha, 'blob_sha256': blob_sha,
                       'source_state': receipt['source_state'], 'launched': False, 'killed': False,
                       'clean': None, 'restart_required': False, 'errors': []}
        self.row_written = False
        self.baseline_pids = set()
        self.launch_pid = None                       # the loader's exact pid and listed name, recorded right after the launch
        self.launch_name = None
        self.collector = None
        self.gateway = None

    def save(self, name, text):
        (self.dir / name).write_text(text if text.endswith('\n') else text + '\n')

    def flush_result(self):
        self.save('run-result.json', json.dumps(self.result, indent=2, sort_keys=True))

    def list_processes(self):
        return json.loads(self.client.request('/processes_list'))['processes']

    def loader_processes(self):
        """The loader's process, by its EXACT pid: the one recorded right after the launch (record_launch_pid) or the one the loader's own
        PHASE3_RESULT reported; listed with the exact name it had when recorded. Never a name match, never 'any new process' (the core's kproc
        `lkl`, PID3336 after core18h2, was once taken for the loader and force-killed). The elfldr launch names the process `eboot.bin` and the console lists it as `payload.elf` a moment
        later: both are the same loader (run 20261122T124310169747Z: the recorded name never matched again, a resident core20 loop loader was taken for gone). No recorded pid: no candidates."""
        pid, name = self.loader_identity()
        if pid is None:
            return []
        return [p for p in self.list_processes() if p.get('pid') == pid and (name is None or p.get('name') == name or
                                                                               (name in self.LOOP_NAMES and p.get('name') in self.LOOP_NAMES))]

    def loader_identity(self):
        """(pid, listed name or None): the launch-time record, else the pid the loader's ACK reported (for a continued session that is the resident loader, which the baseline lists)."""
        if self.launch_pid is not None:
            return self.launch_pid, self.launch_name
        reported = getattr(self.collector, 'loader_pid', None) if self.collector is not None else None
        if reported is not None:                       # the loader's own getpid(): authoritative, and for a continued session it IS in the baseline
            return reported, None
        return None, None

    LOOP_STATE = 'loop-loader.json'
    LOOP_NAMES = ('payload.elf', 'eboot.bin')

    def loop_state_path(self):
        return Path(self.args.evidence_root) / self.LOOP_STATE

    def resident_loop_loader(self, listing):
        """The record of the session-loop loader an earlier run left resident (--more), if its pid is still listed under a loader-like name; else None."""
        try:
            rec = json.loads(self.loop_state_path().read_text())
        except (OSError, ValueError):
            return None
        names = set(self.LOOP_NAMES) | ({rec['name']} if isinstance(rec.get('name'), str) else set())
        for p in listing:
            if p.get('pid') == rec.get('pid') and p.get('name') in names:
                return rec
        return None

    def update_loop_state(self, continuing, exit_code):
        """--more (exit 0): remember the resident loader's pid; a step without --more (end, the last step, a one-shot launch): forget it."""
        path, args = self.loop_state_path(), self.args
        if (getattr(args, 'more', False) or self.result.get('resident_loop_loader')) and exit_code == 0:
            pid, name = self.loader_identity()
            if pid is None:
                return
            prev = {}
            try:
                prev = json.loads(path.read_text())
            except (OSError, ValueError):
                pass
            if continuing and prev.get('pid') == pid:
                name, rec_sha = prev.get('name', name), prev.get('elf_sha256')
            else:
                rec_sha = self.elf_sha
            path.write_text(json.dumps({'pid': pid, 'name': name, 'elf_sha256': rec_sha, 'run': self.dir.name}))
        elif not getattr(args, 'more', False):                       # --session end, the last continued step, or a fresh one-shot launch: no loop loader stays
            try:
                path.unlink()
            except OSError:
                pass

    def foreign_loader(self, continuing):
        """A fresh launch whose ACK came from a DIFFERENT loader process: an earlier session-loop loader was still resident and ran this step with ITS OWN code (not the ELF just uploaded:
        e.g. a core20 loop loader answered a core18h2 soft re-init with its HOLD path and nothing was re-initialised; run 20261122T114755575369Z).  The run is not valid evidence for the new ELF."""
        reported = getattr(self.collector, 'loader_pid', None) if self.collector is not None else None
        if continuing or self.launch_pid is None or reported is None or reported == self.launch_pid:
            return None
        return (f'ACK came from loader pid {reported}, not the launched pid {self.launch_pid}: a resident session-loop loader ran this step with its own code; '
                'end it first (--continue-session --session end with ITS build) and rerun')

    def record_launch_pid(self, window=10.0):
        """Right after /loadpayload (before the loader can create anything, such as the core's kproc): the processes that were not in the idle
        baseline and are not Sce* system processes. Exactly one is the loader and is recorded with its listed name; zero or several are not
        guessed (the stop is then refused)."""
        end = time.monotonic() + window
        while True:
            try:
                fresh = [p for p in self.list_processes() if p.get('pid') not in self.baseline_pids
                         and not str(p.get('name', '')).startswith(('Sce', 'sce'))]
            except (OSError, ValueError, KeyError, TypeError):
                fresh = []
            if fresh or time.monotonic() >= end:
                break
            self.args.sleep(min(0.5, self.args.poll_seconds))
        if len(fresh) == 1 and isinstance(fresh[0].get('pid'), int):
            self.launch_pid, self.launch_name = fresh[0]['pid'], fresh[0].get('name')
            self.result['loader_process'] = {'pid': self.launch_pid, 'name': self.launch_name}
        else:
            self.result['loader_process'] = f'not recorded: {len(fresh)} new processes after the launch'

    def kill_once(self):
        """One owned stop of the EXACT loader process: the recorded pid with its recorded name, never a guess, never pkill, never a name match,
        never a kernel process or a pid this run did not start."""
        if self.collector is not None and getattr(self.collector, 'temp_window_open', False):
            # Between the temporary-route markers (vector installed ... vector and landing restored) the kernel holds loader-installed state: a kill is never the recovery there.
            self.result['errors'].append('kill SUPPRESSED: the temporary-route window is open (last marker: %s); the loader is left running, nothing was killed' % (self.collector.markers[-1] if self.collector.markers else None))
            self.result['critical_window_open'] = True
            return False
        candidates = self.loader_processes()
        if len(candidates) != 1:
            self.result['errors'].append(f'kill refused: the loader process (recorded pid {self.loader_identity()[0]}) is not listed '
                                         f'({len(candidates)} matches); report to Main')
            return False
        pid, name = int(candidates[0]['pid']), str(candidates[0].get('name', ''))
        if (pid in self.baseline_pids and pid != getattr(self.collector, 'loader_pid', None)) or name.startswith(('Sce', 'sce')) or name in KERNEL_PROCESS_NAMES:
            self.result['errors'].append(f'kill refused: pid {pid} ({name}) is a baseline/system/kernel process, not the loader')
            return False
        self.result['kill'] = {'pid': pid, 'name': name, 'cmd': [self.args.ps5ctl, 'kill', str(pid), '--force']}
        done = subprocess.run([self.args.ps5ctl, 'kill', str(pid), '--force'], capture_output=True, text=True,
                              timeout=40)
        self.result['kill']['returncode'] = done.returncode
        self.save('kill-result.txt', done.stdout + done.stderr)
        self.result['killed'] = True
        return done.returncode == 0

    def confirm_clean(self, wait):
        """After the loader is gone: ps must show the idle baseline again."""
        self.args.sleep(wait)
        baseline = console.loader_baseline()
        companions = console.loader_companions()
        deadline = time.monotonic() + self.args.settle_seconds
        problem = None
        while True:
            try:
                processes = self.list_processes()
                self.save('processes-after.json', json.dumps({'processes': processes}, indent=1))
                problem = console.loader_baseline_problem(processes, baseline, companions,
                                                         int(bool(getattr(self.args, 'more', False))))
                if problem is None:
                    self.result['process_count_after'] = len(processes)
                    return True
            except (OSError, ValueError, KeyError, TypeError) as error:
                problem = f'ps failed: {error}'
            if time.monotonic() >= deadline:
                break
            self.args.sleep(2)
        self.result['errors'].append('console not at idle baseline after the run: ' + str(problem))
        return False

    def monitor(self):
        """Wait for the loader to finish; returns 'done' | 'silence' | 'deadline' | 'unreachable'."""
        deadline = time.monotonic() + self.args.max_seconds
        seen = False
        launched_at = time.monotonic()
        unreachable_since = None
        while True:
            self.args.sleep(self.args.poll_seconds)
            collector_done = self.collector is not None and not self.collector.is_alive()
            gateway_done = self.gateway is not None and self.gateway.poll() is not None
            if self.collector is not None and collector_done:
                return 'silence' if self.collector.outcome == 'silence' else 'done'
            if self.gateway is not None and gateway_done:
                return 'done'
            if self.collector is None and self.gateway is None:
                try:
                    present = bool(self.loader_processes())
                    unreachable_since = None
                except (OSError, ValueError, KeyError, TypeError):
                    unreachable_since = unreachable_since or time.monotonic()
                    if time.monotonic() - unreachable_since > 15:
                        return 'unreachable'
                    continue
                seen = seen or present
                if (seen and not present) or (not seen and time.monotonic() - launched_at > 30):
                    return 'done'
            if time.monotonic() >= deadline:
                return 'deadline'

    def execute(self):
        args = self.args
        self.dir.mkdir(parents=True, exist_ok=False)
        self.save('plan.json', json.dumps(plan(args, self.receipt, self.elf_sha, self.blob_sha), indent=2))
        events = io.StringIO()
        exit_code = 0
        try:
            continuing = bool(getattr(args, 'continue_session', False))
            listing = self.client.idle_check(loader_resident=int(continuing))['processes']
            self.baseline_pids = {p.get('pid') for p in listing}
            resident = self.resident_loop_loader(listing)
            if resident and not continuing:
                raise console.ConsoleError(
                    f'a session-loop loader is still resident (pid {resident["pid"]}, {resident.get("elf_sha256", "?")[:16]}, run {resident.get("run", "?")}): a fresh launch would be '
                    'answered by IT with ITS OWN code (e.g. a core20 HOLD for a core18h2 soft re-init). End it first: --continue-session --session end with ITS build receipt')
            append_runs_row(args.runs_tsv, self.ts, self.elf_sha, args.parent,
                            f'loader-run label={args.label} question={args.question} | evidence={args.evidence} | '
                            f'source_state={self.receipt["source_state"]} knobs={" ".join(self.receipt["knobs"]) or "none"}'
                            f' blob={(self.blob_sha or "none")[:16]} | collector={args.collector}'
                            + (f' session={args.session}' if getattr(args, 'session', '') else ''),
                            'PENDING (launched; result not yet recorded)', 'none-yet')
            self.row_written = True
            try:
                session_path = None
                if getattr(args, 'session_text', None) is not None:
                    session_path = self.dir / 'session.cfg'
                    session_path.write_text(args.session_text)
                with contextlib.redirect_stdout(events):
                    if continuing:
                        self.client.upload_continue(args.blob if args.session != 'end' else None, session_path, args.safe)
                    else:
                        self.client.upload_loader(self.elf_path, args.blob, args.safe, session_path)
            except (console.ConsoleError, OSError, EOFError) as error:
                self.result['errors'].append(f'upload: {error}')
                exit_code = EXIT_UPLOAD    # the finally block derives the RUNS.tsv verdict from exit_code
                return exit_code
            self.client.idle_check(loader_resident=int(continuing))
            if args.collector == 'ack':
                self.collector = loader_ack_collector.AckCollector(
                    self.client.host, self.dir / 'ack-markers.log', silence=args.silence_seconds,
                    connect_window=args.connect_window, port=args.ack_port)
                self.collector.start()
            elif args.collector == 'gateway':
                self.gateway = subprocess.Popen(shlex.split(args.gateway_cmd), cwd=ROOT,
                                                stdout=(self.dir / 'gateway.stdout').open('wb'),
                                                stderr=(self.dir / 'gateway.stderr').open('wb'))
            if not continuing:
                try:
                    with contextlib.redirect_stdout(events):
                        self.client.launch_loader(args.safe)
                except (console.ConsoleError, OSError) as error:
                    self.result['errors'].append(f'launch: {error}')
                    exit_code = EXIT_LAUNCH
                    return exit_code
            self.result['launched'] = True
            if not continuing:
                try:
                    self.record_launch_pid()
                except (OSError, ValueError, KeyError, TypeError) as error:
                    self.result['loader_process'] = f'not recorded: {error}'
            outcome = self.monitor()
            self.result['monitor'] = outcome
            if outcome == 'done' and getattr(args, 'more', False):
                # Session LOOP: the loader must still be there (exactly one process), waiting for the next step.
                try:
                    resident = len(self.loader_processes())
                except (OSError, ValueError, KeyError, TypeError):
                    resident = -1
                if resident != 1:
                    outcome = 'deadline'
                    self.result['monitor'] = f'session loop loader not resident after the step ({resident} processes)'
            elif outcome == 'done':
                # The collector/gateway is finished; the loader must exit by itself shortly. If it is still
                # there after the grace period it gets the one owned stop (never a silent "restart required").
                grace_end = time.monotonic() + args.exit_grace
                while time.monotonic() < grace_end:
                    try:
                        if not self.loader_processes():
                            break
                    except (OSError, ValueError, KeyError, TypeError):
                        break
                    args.sleep(args.poll_seconds)
                else:
                    if 'PHASE3_SESSION_LOOP' in self.receipt['knobs'] and self.collector is not None and self.collector.outcome == 'result' and self.collector.loader_status == 0:
                        # A session-loop build (core19/core20) loops after ANY successful re-init (g_loop_more = status 0 && the process kept its bootstrap page) and waits
                        # LOADER_ACK_ACCEPT_MS (150 s) for the next collector: it is RESIDENT, not hung.  Record it; the end step is mandatory before another fresh launch.
                        self.result['resident_loop_loader'] = self.loader_identity()[0]
                        self.result['monitor'] = 'session-loop loader resident after the step (idle <= 150 s): end it (--continue-session --session end) before another fresh launch'
                    else:
                        outcome = 'deadline'
                        self.result['monitor'] = 'loader still running after the collector finished'
            if outcome != 'done':
                exit_code = EXIT_KILLED
                if outcome in ('silence', 'deadline'):
                    try:
                        self.kill_once()
                    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
                        self.result['errors'].append(f'kill failed: {error}')
            if self.collector is not None:
                self.collector.cancel()
                self.collector.join(10)
                self.result['collector'] = self.collector.summary()
                status = self.collector.loader_status
                self.result['loader_status'] = status
                if exit_code == 0 and (self.collector.outcome != 'result' or status != 0):
                    exit_code = EXIT_LOADER
                foreign = self.foreign_loader(continuing)
                if foreign:
                    self.result['errors'].append(foreign)
                    if exit_code == 0:
                        exit_code = EXIT_LOADER
            if self.gateway is not None:
                try:
                    self.result['gateway_returncode'] = self.gateway.wait(10 if outcome == 'done' else 1)
                except subprocess.TimeoutExpired:
                    self.gateway.terminate()
                    self.result['gateway_returncode'] = None
                if exit_code == 0 and self.result['gateway_returncode'] != 0:
                    exit_code = EXIT_LOADER
            clean = self.confirm_clean(args.kill_wait if self.result['killed'] else args.settle_wait)
            self.result['clean'] = clean
            if not clean:
                self.result['restart_required'] = True
                exit_code = EXIT_DIRTY
            try:
                self.update_loop_state(continuing, exit_code)
            except (OSError, ValueError, KeyError, TypeError) as error:
                self.result['errors'].append(f'loop-loader state: {error}')
            return exit_code
        finally:
            self.save('console-events.log', events.getvalue() or 'none')
            self.result['exit'] = exit_code
            if self.row_written:
                verdict = 'PASS' if (exit_code == 0) else f'FAIL exit={exit_code}'
                if self.result.get('restart_required'):
                    verdict = 'PS5 NEEDS RESTART; ' + verdict
                fatal = self.result.get('collector', {}).get('last_marker') or \
                    (self.result['errors'][0] if self.result['errors'] else 'none')
                try:
                    update_runs_row(args.runs_tsv, self.ts, self.elf_sha,
                                    f'{verdict} loader_status={self.result.get("loader_status")} '
                                    f'clean={self.result["clean"]} evidence={self.dir}', fatal)
                except (OSError, Refused) as error:
                    self.result['errors'].append(f'RUNS.tsv update: {error}')
            self.flush_result()


def plan(args, receipt, elf_sha, blob_sha):
    ack = 'PHASE3_ACK_CHANNEL' in receipt['knobs']
    return {
        'dry_run': not args.launch, 'label': args.label, 'question': args.question, 'evidence': args.evidence,
        'elf_sha256': elf_sha, 'blob_sha256': blob_sha, 'source_state': receipt['source_state'],
        'knobs': receipt['knobs'], 'patches': [p['name'] for p in receipt['patches']],
        'session': args.session_text.strip() if getattr(args, 'session_text', None) else None,
        'steps': [
            'console idle baseline check (ps5/live/baseline-loader.json: confirmed counts + resident payload set; nothing else payload/loader-like)',
            f'append PENDING row to {args.runs_tsv}',
            ('FTP ' + (f'{console.LOADER_BLOB_PATH}, ' if args.blob else '') + f'{console.LOADER_SESSION_PATH} only (loader of an earlier step is resident; no ELF, no launch)'
             if getattr(args, 'continue_session', False) else
             f'FTP {console.LOADER_BLOB_PATH}' + (f', {console.LOADER_SESSION_PATH}' if getattr(args, 'session_text', None) else '') +
             f' and {console.LOADER_ELF_PATH} (port {console.LOADER_FTP_PORT}), verify'),
            'idle baseline re-check',
            *(['collector connects to loader TCP 9634 (markers fsynced before each K)'] if ack else []),
            *([] if getattr(args, 'continue_session', False) else [f'POST /loadpayload:{console.LOADER_ELF_PATH}']),
            f'monitor <= {args.max_seconds}s (silence {args.silence_seconds}s); one exact-PID kill only if needed',
            'confirm idle baseline; finalize RUNS.tsv row and run-result.json'],
    }


def parse(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--receipt', required=True, type=Path, help='build receipt from ps5/build_module_loader.py')
    p.add_argument('--blob', type=Path, default=None, help='the module blob (not for --session end)')
    p.add_argument('--more', action='store_true', help='session LOOP loader: more steps follow, the loader must stay resident')
    p.add_argument('--continue-session', action='store_true', dest='continue_session',
                   help='session LOOP loader: the loader of an earlier step is still running; upload blob+config only, no launch')
    p.add_argument('--label', required=True)
    p.add_argument('--question', default='')
    p.add_argument('--evidence', default='')
    p.add_argument('--parent', default='none')
    p.add_argument('--collector', choices=('none', 'ack', 'gateway'), default='none')
    p.add_argument('--gateway-cmd', default='')
    p.add_argument('--session', default='', help='session loader only: iface | core:0..6[:mib=N][:keep=0|1][:memsurvey=0|1][:dmemwalk=0|1][:memself=0|1][:memproj=0|1][:linger=0|1][:route=0|1][:attach=0|1][:bind=0|1][:prepare=0|1][:noreap=0|1][:ramtest=0|1][:blkprobe=0|1] | core:none')
    p.add_argument('--max-seconds', type=float, default=900)
    p.add_argument('--silence-seconds', type=float, default=120)
    p.add_argument('--ack-port', type=int, default=loader_ack_collector.PORT, help=argparse.SUPPRESS)
    p.add_argument('--connect-window', type=float, default=165,
                   help='collector connect window; must exceed the loader accept bound (150 s)')
    p.add_argument('--poll-seconds', type=float, default=2)
    p.add_argument('--settle-wait', type=float, default=5)
    p.add_argument('--kill-wait', type=float, default=60, help='mandatory wait after an owned kill before ps')
    p.add_argument('--exit-grace', type=float, default=20, help='seconds the loader may take to exit after its collector finished')
    p.add_argument('--settle-seconds', type=float, default=60)
    p.add_argument('--launch', action='store_true', help='real run (default is a dry run)')
    p.add_argument('--confirm-launch', default='')
    p.add_argument('--runs-tsv', type=Path, default=RUNS)
    p.add_argument('--evidence-root', type=Path, default=EVIDENCE_ROOT)
    p.add_argument('--safe', type=Path, default=console.LOADER_SAFE)
    p.add_argument('--ps5ctl', default=PS5CTL)
    args = p.parse_args(argv)
    args.sleep = time.sleep
    if not args.label.replace('-', '').isalnum():
        p.error('--label must be alphanumeric/dashes')
    if args.collector == 'gateway' and not args.gateway_cmd:
        p.error('--collector gateway needs --gateway-cmd')
    return args


def main(argv=None):
    args = parse(argv)
    try:
        receipt, elf_path, elf_sha, blob_sha, _view = load_inputs(args)
        if args.launch and args.confirm_launch != elf_sha[:16]:
            raise Refused(f'--confirm-launch must be {elf_sha[:16]} (the first 16 hex of the ELF sha256)')
    except (Refused, console.ConsoleError, OSError, ValueError, KeyError) as error:
        print(f'loader_run: refused: {error}', file=sys.stderr)
        return EXIT_GATE
    if not args.launch:
        print(json.dumps(plan(args, receipt, elf_sha, blob_sha), indent=2))
        print('DRY RUN: offline gates passed; the console was not contacted.')
        return 0
    run = Run(args, receipt, elf_path, elf_sha, blob_sha)
    try:
        code = run.execute()
    except (console.ConsoleError, OSError) as error:
        run.result['errors'].append(f'refused before upload: {error}')
        run.flush_result() if run.dir.exists() else None
        print(f'loader_run: refused: {error}', file=sys.stderr)
        return EXIT_GATE
    print(json.dumps(run.result, sort_keys=True))
    return code


if __name__ == '__main__':
    raise SystemExit(main())
