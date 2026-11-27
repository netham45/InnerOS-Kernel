#!/usr/bin/env python3
"""Re-arm the PS5 core for the next app session: ONE command for the launcher / system host (Main's session boundary, 2026-11-21).

After an app's session ends (Quit: HALT, RAM returned, DETACH, exit) the core has no host layer any more (HALT finalises the kproc `lkl`; the PS5 BOOT refuses without a prepared
one: `core: BOOT refused (ENXIO): no prepared host layer ...`) and the previous controller's exit-handler registration is still in place.  The kproc may only be created by the resident
loader, so the supported boundary is the loader-driven one: this command asks the RESIDENT loader (PHASE3_SESSION_LOOP) for one more step, `core:2:prepare=1` with the given blob: the loader
FINIs the current module (unbinds the exit handler, removes the CFI routes, seals), re-inits it and PREPAREs the host layer.  Nothing here talks to the console except through
ps5/loader_run.py (same gates, RUNS.tsv row, evidence directory, exact-PID safety).

    ps5/rearm.py --blob lkl-core-ps5.blob [--launch] [--receipt R] [--label L] [--spec core:2:prepare=1] [--json]
    ps5/rearm.py --check [--receipt R]

Without --launch it is a DRY RUN (the loader_run offline gates + the plan are printed, the console is not contacted).  Exit status: 0 ok, 2 refused (offline gate or the idle-baseline
gate: an app or a payload is still running: NEVER re-arm under a live attached app, the FINI removes the CFI routes under its vector = kernel panic), 3/4/5/6/7 = loader_run's
upload / launch / loader-collector / killed-or-timeout / console-not-clean codes.  The last stdout line is machine readable:

    rearm: ok blob=<sha8> prepared=1 label=<label>
    rearm: FAIL <reason> (exit N)
    rearm: dry-run ok blob=<sha8> (nothing contacted)
    rearm: check ok idle=1 resident-loader=1          (--check: the console is at the idle baseline with exactly the resident loader: safe to re-arm)
    rearm: check FAIL <reason>
"""
import argparse
import contextlib
import hashlib
import io
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import console  # noqa: E402
import loader_run  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SPEC = 'core:2:prepare=1'
QUESTION = 'Re-arm the core after an app session: FINI of the current module, re-init and PREPARE of the host layer (session boundary)'
EVIDENCE = 'status word + ring read-out'
REQUIRED_KNOBS = ('PHASE3_SESSION_LOOP', 'PHASE3_SESSION_MODE', 'PHASE3_REINIT', 'PHASE3_ACK_CHANNEL', 'PHASE3_SYNC_PMAP')   # SYNC_PMAP: the pmap_invalidate_all argument fix (ps5/open-issue-bootstrap-repeat-freeze.md)
EXIT_LABELS = {loader_run.EXIT_GATE: 'refused', loader_run.EXIT_UPLOAD: 'upload failed', loader_run.EXIT_LAUNCH: 'launch failed',
               loader_run.EXIT_LOADER: 'loader/collector failure', loader_run.EXIT_KILLED: 'loader killed or timed out', loader_run.EXIT_DIRTY: 'console not clean'}


def default_receipt():
    """The newest session-loop loader build that has every knob re-arming needs (the resident loader of the boot must be this build or a compatible one)."""
    best = None
    for path in sorted((ROOT / 'build').glob('ps5loader-session-loop-*/receipt.json'), key=lambda p: p.stat().st_mtime):
        try:
            knobs = json.loads(path.read_text()).get('knobs', [])
        except (OSError, ValueError):
            continue
        if all(k in knobs for k in REQUIRED_KNOBS):
            best = path
    return best


def line(text):
    print(text, flush=True)


def check(args, client_factory=console.Client):
    try:
        client_factory().idle_check(loader_resident=1)
    except (console.ConsoleError, OSError) as error:
        line(f'rearm: check FAIL {error}')
        return loader_run.EXIT_GATE
    line('rearm: check ok idle=1 resident-loader=1')
    return 0


def elf_confirm(receipt):
    data = json.loads(Path(receipt).read_text())
    return data['elf_sha256'][:16]


def rearm(args, main=None):
    main = main or loader_run.main
    receipt = args.receipt or default_receipt()
    if receipt is None:
        line('rearm: FAIL no session-loop loader receipt with the knobs ' + ' '.join(REQUIRED_KNOBS) + ' (build/ps5loader-session-loop-*/receipt.json); pass --receipt')
        return loader_run.EXIT_GATE
    receipt = Path(receipt)
    try:
        knobs = json.loads(receipt.read_text())['knobs']
    except (OSError, ValueError, KeyError) as error:
        line(f'rearm: FAIL unreadable loader receipt {receipt}: {error}')
        return loader_run.EXIT_GATE
    missing = [k for k in REQUIRED_KNOBS if k not in knobs]
    if missing:
        line(f'rearm: FAIL loader {receipt} lacks knobs {" ".join(missing)} (a re-arm needs the fixed session-loop loader)')
        return loader_run.EXIT_GATE
    if not args.spec.startswith('core:') or 'prepare=1' not in args.spec.split(':'):
        line(f'rearm: FAIL --spec {args.spec!r} is not a core session with prepare=1 (the whole point of a re-arm)')
        return loader_run.EXIT_GATE
    blob = Path(args.blob)
    try:
        blob_sha = hashlib.sha256(blob.read_bytes()).hexdigest()
    except OSError as error:
        line(f'rearm: FAIL cannot read the blob: {error}')
        return loader_run.EXIT_GATE
    label = args.label or 'rearm-' + loader_run.utc_stamp()
    argv = ['--receipt', str(receipt), '--blob', str(blob), '--more', '--continue-session', '--label', label, '--question', QUESTION, '--evidence', EVIDENCE,
            '--collector', 'ack', '--session', args.spec]
    if args.launch:
        argv += ['--launch', '--confirm-launch', elf_confirm(receipt)]
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = main(argv)
    if args.json:
        sys.stdout.write(out.getvalue())
    if code != 0:
        line(f'rearm: FAIL {EXIT_LABELS.get(code, "loader_run failed")} (exit {code})')
        return code
    if not args.launch:
        line(f'rearm: dry-run ok blob={blob_sha[:8]} (nothing contacted)')
        return 0
    line(f'rearm: ok blob={blob_sha[:8]} prepared=1 label={label}')
    return 0


def parse(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--blob', help='the core blob to re-init and PREPARE (required unless --check)')
    p.add_argument('--receipt', type=Path, default=None, help='build receipt of the RESIDENT session-loop loader ELF (default: the newest build/ps5loader-session-loop-*/receipt.json with the required knobs)')
    p.add_argument('--label', default='', help='evidence label (default rearm-<utc>)')
    p.add_argument('--spec', default=DEFAULT_SPEC, help='the session step (default %(default)s); must contain prepare=1')
    p.add_argument('--launch', action='store_true', help='real run (default: dry run, console not contacted)')
    p.add_argument('--check', action='store_true', help='read-only: is the console at the idle baseline with exactly the resident loader (safe to re-arm)?')
    p.add_argument('--json', action='store_true', help='also print loader_run\'s JSON result')
    args = p.parse_args(argv)
    if not args.check and not args.blob:
        p.error('--blob is required (except for --check)')
    return args


def main(argv=None):
    args = parse(argv)
    if args.check:
        return check(args)
    return rearm(args)


if __name__ == '__main__':
    raise SystemExit(main())
