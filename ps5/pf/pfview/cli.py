"""python3 -m pfview <cmd>: sessions, ingest, export-provenance, trace, overview, report, frames,
compare, build, serve, reliability."""

import argparse
import importlib
import os
import subprocess
import sys
import time

from . import viewspec

DEFAULT_RUNS = os.environ.get('PFVIEW_RUNS') or '/root/.local/state/sottr/runs'
PANEL_COMMANDS = ('trace', 'overview', 'report', 'frames')   # build order


DEFAULT_OUT = '/root/pfview/store'


def default_cache(out):
    return os.environ.get('PFVIEW_CACHE') or os.path.join(os.path.dirname(os.path.abspath(out)), 'cache')


def cmd_sessions(args):
    from . import sessions
    info = sessions.analyze_run(args.run_dir, args.cache or default_cache(args.out))
    print(f'run {info.run_name} ({info.kind}): {len(info.sessions)} sessions, '
          f'{1 + max((s.boot_index for s in info.sessions), default=-1)} boot epochs')
    print(sessions.format_table(info))
    if args.verbose:
        for s in info.sessions:
            print(f'\n{s.session_id}: main [{s.main_lo},{s.main_hi}) mirror [{s.mirror_lo},{s.mirror_hi}) '
                  f'wall_offset_ms={s.wall_offset_ms} venus_profile={s.venus_profile!r}')
            for line in s.end_evidence + s.notes:
                print('   ', line)
    return 0


def cmd_ingest(args):
    from . import ingest
    return ingest.run(args)


def cmd_export(args):
    from . import provenance
    files = provenance.export_provenance(args.kernel, args.frontend, args.launcher)
    for name, text in files.items():
        if args.to:
            host, _, directory = args.to.partition(':')
            subprocess.run(['ssh', host, f'mkdir -p {directory} && cat > {directory}/{name}'],
                           input=text.encode(), check=True)
            print(f'installed {args.to}/{name} ({len(text)} bytes)')
        else:
            sys.stdout.write(text + '\n')
    return 0



# -- views: trace, overview, report, frames, compare ------------------------------------------

def stored_sessions(root, run):
    from . import web
    return web.list_runs(root).get(run, [])


def single_specs(args):
    """One single-session spec per session to render (whole-session defaults per session)."""
    if args.spec:
        spec = viewspec.load(args.spec)
        return [dict(spec, sessions=[s]) for s in spec['sessions']]
    if not args.run:
        raise SystemExit('give a run name or --spec FILE')
    known = stored_sessions(args.root, args.run)
    wanted = args.session or known
    if not wanted:
        raise SystemExit(f'no stored sessions for run {args.run!r} under {args.root}/store')
    specs = []
    for sid in wanted:
        if sid not in known:
            raise SystemExit(f'no stored session {args.run}/{sid}; have: {", ".join(known)}')
        spec = viewspec.default(args.run, sid, args.root)
        if args.from_ns is not None:
            spec['t_from_ns'] = args.from_ns
        if args.to_ns is not None:
            spec['t_to_ns'] = args.to_ns
        specs.append(viewspec.validate(spec))
    return specs


def refresh_index(root, run, sid, **kw):
    from . import web
    return web.write_index(root, run, sid, **kw)


def render_one(panel, spec, root):
    """Run one panel module for a single-session spec; returns (outdir, written basenames)."""
    s = spec['sessions'][0]
    outdir = viewspec.view_dir(root, s['run'], s['session_id'], spec)
    os.makedirs(outdir, exist_ok=True)
    if outdir != viewspec.out_dir(root, s['run'], s['session_id']):
        viewspec.dump(spec, os.path.join(outdir, 'spec.json'))
    mod = importlib.import_module('.' + panel, __package__)
    return outdir, list(mod.run(spec, root, outdir) or [])


def cmd_panel(args):
    status = 0
    for spec in single_specs(args):
        s = spec['sessions'][0]
        t0 = time.time()
        try:
            outdir, names = render_one(args.cmd, spec, args.root)
        except ImportError as e:
            print(f'{s["session_id"]}: {args.cmd} module not available: {e}', file=sys.stderr)
            status = 1
            continue
        print(f'{s["session_id"]}: {args.cmd} -> {", ".join(names)} in {outdir} ({time.time() - t0:.1f} s)')
        refresh_index(args.root, s['run'], s['session_id'], ok_panel=args.cmd)
    return status


def parse_ref(root, ref):
    run, _, sid = ref.partition('/')
    if sid not in stored_sessions(root, run):
        raise SystemExit(f'no stored session {ref!r} (expected <run>/<session_id>)')
    return run, sid


def compare_pair(root, after, before):
    """Regression compare: `after` is the primary (outputs land in its out dir), `before` the baseline."""
    mod = importlib.import_module('.compare', __package__)
    spec = viewspec.validate({'sessions': [{'run': after[0], 'session_id': after[1]},
                                           {'run': before[0], 'session_id': before[1]}]})
    outdir = viewspec.out_dir(root, after[0], after[1])
    os.makedirs(outdir, exist_ok=True)
    names = list(mod.run(spec, root, outdir) or [])
    refresh_index(root, after[0], after[1], ok_panel=f'compare-{before[1]}')
    return names


def cmd_compare(args):
    after, before = parse_ref(args.root, args.after), parse_ref(args.root, args.before)
    if after == before:
        raise SystemExit('compare needs two different sessions')
    try:
        names = compare_pair(args.root, after, before)
    except ImportError as e:
        print(f'compare module not available: {e}', file=sys.stderr)
        return 1
    print(f'{after[1]}: compare vs {before[1]} -> {", ".join(names)}')
    return 0


# -- build ------------------------------------------------------------------------------------

def resolve_run_dir(arg, runs_root):
    if os.path.isdir(arg):
        return os.path.abspath(arg)
    cand = os.path.join(runs_root, arg)
    return cand if os.path.isdir(cand) else None


def build_ingest(run_dir, wanted, root, cache, force):
    """Ingest (skipping current stores); returns [session_id] of the selected sessions."""
    from . import ingest, sessions
    out = os.path.join(root, 'store')
    cache = cache or os.environ.get('PFVIEW_CACHE') or os.path.join(root, 'cache')
    info = sessions.analyze_run(run_dir, cache)
    ids = []
    for sess in ingest.select_sessions(info, wanted):
        try:
            _, stats = ingest.ingest_session(info, sess, out, cache, force)
        except LookupError as e:
            print(f'{sess.session_id}: {e}', file=sys.stderr)
            continue
        if stats:
            print(f'{sess.session_id}: ingested {stats["records"]} records in {stats["seconds"]:.1f} s')
        ids.append(sess.session_id)
    return info.run_name, ids


def cmd_build(args):
    from . import web
    run_dir = resolve_run_dir(args.run, args.runs_root)
    if run_dir and not args.no_ingest:
        run, ids = build_ingest(run_dir, args.session, args.root, args.cache, args.force)
    else:
        run = os.path.basename(args.run.rstrip('/'))
        known = stored_sessions(args.root, run)
        if not known:
            raise SystemExit(f'no run directory for {args.run!r} and no stored sessions under '
                             f'{args.root}/store/{run}')
        ids = [s for s in known if not args.session or s in args.session]
        if run_dir is None:
            print(f'run directory for {args.run!r} not found; building from existing stores')
    status = 0
    skip = set(args.skip or ())
    for sid in ids:
        timings, errors = {}, {}
        for panel in PANEL_COMMANDS:
            if panel in skip:
                continue
            cmd = [sys.executable, '-m', 'pfview', panel, run, '--session', sid, '--root', args.root]
            t0 = time.time()
            proc = subprocess.run(cmd, cwd=os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            timings[panel] = round(time.time() - t0, 2)
            tail = '\n'.join(proc.stdout.strip().splitlines()[-12:])
            if proc.returncode:
                errors[panel] = tail
                status = 1
                print(f'{sid}: {panel} FAILED rc={proc.returncode} ({timings[panel]} s)\n{tail}',
                      file=sys.stderr)
            else:
                print(f'{sid}: {panel} ok ({timings[panel]} s) {tail.splitlines()[-1] if tail else ""}')
        ran = bool(timings)       # a skip-everything build only refreshes the artefact list
        web.write_index(args.root, run, sid, timings=timings if ran else None,
                        errors=errors if ran else None)
    for ref in args.compare or ():
        before = parse_ref(args.root, ref)
        for sid in ids:
            if (run, sid) == before:
                continue
            try:
                names = compare_pair(args.root, (run, sid), before)
                print(f'{sid}: compare vs {before[1]} -> {", ".join(names)}')
            except Exception as e:      # one pair failing must not stop the build
                print(f'{sid}: compare vs {before[1]} FAILED: {e!r}', file=sys.stderr)
                web.write_index(args.root, run, sid, errors={
                    **web.read_index_errors(args.root, run, sid), f'compare-{before[1]}': repr(e)})
                status = 1
    for sid in ids:
        web.write_index(args.root, run, sid)
    return status


def cmd_serve(args):
    from . import web
    return web.serve(args.host, args.port, args.root)


def cmd_reliability(args):
    from . import reliability
    return reliability.cli(args)


def add_view_args(sp):
    sp.add_argument('run', nargs='?', help='run name under <root>/store')
    sp.add_argument('--session', action='append', help='session id (repeatable); default all stored')
    sp.add_argument('--root', default=viewspec.DEFAULT_ROOT)
    sp.add_argument('--spec', help='view spec JSON file (sessions, interval, tracks, budget)')
    sp.add_argument('--from-ns', type=int, help='interval start, guest ns')
    sp.add_argument('--to-ns', type=int, help='interval end, guest ns')


def main(argv=None):
    p = argparse.ArgumentParser(prog='pfview')
    sub = p.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('sessions', help='print the session table of a collector run')
    s.add_argument('run_dir')
    s.add_argument('--out', default=DEFAULT_OUT)
    s.add_argument('--cache', help='provenance snapshot cache (default <out>/../cache)')
    s.add_argument('-v', '--verbose', action='store_true')
    s.set_defaults(func=cmd_sessions)
    i = sub.add_parser('ingest', help='decode sessions into the store')
    i.add_argument('run_dir')
    i.add_argument('--session', action='append',
                   help='session id, entry pid, or table index (repeatable); default all')
    i.add_argument('--out', default=DEFAULT_OUT)
    i.add_argument('--cache', help='provenance snapshot cache (default <out>/../cache)')
    i.add_argument('--force', action='store_true', help='re-ingest even if the store is current')
    i.set_defaults(func=cmd_ingest)
    e = sub.add_parser('export-provenance',
                       help='dump kind headers and pins from git for hosts without the repos')
    e.add_argument('--kernel', required=True)
    e.add_argument('--frontend', required=True)
    e.add_argument('--launcher')
    e.add_argument('--to', help='host:dir to install into over ssh (default: print to stdout)')
    e.set_defaults(func=cmd_export)
    for name in PANEL_COMMANDS:
        v = sub.add_parser(name, help=f'render {name} for stored sessions into <root>/out')
        add_view_args(v)
        v.set_defaults(func=cmd_panel)
    c = sub.add_parser('compare', help='regression compare: compare-<before>.svg/.txt/.json in the '
                                       'after session out dir')
    c.add_argument('after', help='<run>/<session_id> of the session being judged (outputs go to its out dir)')
    c.add_argument('before', help='<run>/<session_id> of the baseline')
    c.add_argument('--root', default=viewspec.DEFAULT_ROOT)
    c.set_defaults(func=cmd_compare)
    b = sub.add_parser('build', help='ingest if needed, then trace/overview/report/frames + index.json')
    b.add_argument('run', help='run name or run directory')
    b.add_argument('--session', action='append', help='session id, pid or index (repeatable)')
    b.add_argument('--root', default=viewspec.DEFAULT_ROOT)
    b.add_argument('--runs-root', default=DEFAULT_RUNS)
    b.add_argument('--cache')
    b.add_argument('--force', action='store_true', help='re-ingest even if current')
    b.add_argument('--no-ingest', action='store_true')
    b.add_argument('--skip', action='append', choices=PANEL_COMMANDS)
    b.add_argument('--compare', action='append', metavar='RUN/SESSION',
                   help='also compare every built session (after) against this stored baseline '
                        '(before); repeatable')
    b.set_defaults(func=cmd_build)
    w = sub.add_parser('serve', help='serve stores and artefacts over http')
    w.add_argument('--port', type=int, default=8650)
    w.add_argument('--host', default='0.0.0.0')
    w.add_argument('--root', default=viewspec.DEFAULT_ROOT)
    w.set_defaults(func=cmd_serve)
    r = sub.add_parser('reliability', help='console deaths and factory resets per release, from the collector runs')
    from . import reliability
    reliability.add_cli_args(r, viewspec.DEFAULT_ROOT)
    r.set_defaults(func=cmd_reliability)
    args = p.parse_args(argv)
    return args.func(args)


if __name__ == '__main__':
    sys.exit(main())
