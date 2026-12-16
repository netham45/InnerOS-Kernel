"""Regression comparison of two stores: where did the frame time grow, and which code changed.

    python3 -m pfview.compare ...            (see main(); the `compare` CLI subcommand calls run())

Inputs are two stores, `before` (baseline) and `after`. Only kinds recorded on both sides take
part: every record of a kind that is missing on one side (not in its schema, or in the schema
but with no record in the session, i.e. gated) is removed from BOTH sides before the per-frame
layer breakdown is computed, so a layer is never charged for a kind the other side could not
record. A column fed by such a kind is marked partial and the excluded kinds are listed; a
column with no common feeding kind on a side is "not recorded", never zero.

Outputs next to the primary (after) session: compare-<other>.svg, compare-<other>.txt,
compare-<other>.json, and the two filtered frame tables it was computed from.

C2 code list: for the layers that grew, the commits between the two bundles that touch the
paths of layers.LAYER_PATHS (git log on ~/lkl-freebsd and ~/ps5_wayland). kvmhost has no repos
or tags, so the list is produced on the workstation and installed into the provenance cache:

    python3 -m pfview.compare codelist --kvm kvmhost --before RUN/SID --after RUN/SID
"""

import argparse
import hashlib
import json
import os
import subprocess
import sys
from collections import Counter

import pf_analyze as pa

from . import frames as F
from . import layers as L

NS_S = pa.NS_S
GROWN_MIN_MS = 0.5       # a layer "grew" when its mean per-frame union rose by this much ...
GROWN_MIN_RATIO = 1.2    # ... and by this factor
MIN_OBSERVED_RATIO = 0.2  # a layer seen in < 20% as many frames on one side is not comparable
ZERO_FILL = ('submit', 'transport', 'core_dev', 'gpud', 'radv_cpu', 'gpu', 'wait_paging')
RANKED = ('submit', 'transport', 'core_dev', 'gpud', 'radv_cpu', 'gpu', 'wait_paging', 'present')
BEFORE_GREY = '#9a9a9a'
CAVEATS = (
    'Layers are wall-clock unions inside each frame; they overlap and are not additive.',
    'Frame lengths differ between the two sessions, so ms/frame growth is shown beside the share '
    'of frame time (layer mean / frame mean).',
    'RADV_GPU intervals at pf7 use a fixed 10 ns GPU tick; the GPU rate is measured per drain '
    'from pf52 (kernel) on, so the `gpu` layer is not strictly comparable (code-diff review 2.6).',
    'present spans exist only for frames whose flush links to a local scanout (analyzer rule); '
    'the column is shown observed-only.',
)

# Venus ring opcodes (VkCommandTypeEXT, Mesa src/virtio/venus-protocol/vn_protocol_driver_defines.h).
VENUS_OPCODES = L.VENUS_OPCODES


# ------------------------------------------------------------------ data

def _key(path, max_windows, keys):
    digest = hashlib.sha1('\n'.join(sorted(keys)).encode()).hexdigest()[:12] if keys else 'all'
    stamp = []
    for name in ('meta.json', 'windows.tsv'):    # a re-ingested store at the same path must not reuse stale frames
        st = os.stat(os.path.join(path, name))
        stamp.append([name, st.st_mtime_ns, st.st_size])
    return dict(path=path, max_windows=max_windows, filter=digest, store=stamp, complete_only=True)


def frames_cached(path, cache_path, max_windows, keys, refresh=False, progress=None):
    want = _key(path, max_windows, keys)
    if not refresh and os.path.isfile(cache_path):
        with open(cache_path) as f:
            data = json.load(f)
        if data.get('cache_key') == want:
            return data
    data = F.compute(path, max_windows=max_windows, kinds=keys, progress=progress, complete_only=True)
    data['cache_key'] = want
    with open(cache_path, 'w') as f:
        json.dump(data, f, separators=(',', ':'))
    return data


def kind_comparability(src_a, counts_a, src_b, counts_b):
    """(common keys, [exclusions]) over 'layer:KIND' keys; counts are {key: records}."""
    schema_a = {f'{F.LAYERS[li]}:{n}' for li, names in enumerate(src_a.kind_names) for n in names.values()}
    schema_b = {f'{F.LAYERS[li]}:{n}' for li, names in enumerate(src_b.kind_names) for n in names.values()}
    rec_a = {k for k, n in counts_a.items() if n > 0}
    rec_b = {k for k, n in counts_b.items() if n > 0}
    common = rec_a & rec_b
    excluded = []
    for key in sorted(rec_a | rec_b | schema_a | schema_b):
        if key in common:
            continue
        side = {}
        for label, rec, schema, counts in (('before', rec_a, schema_a, counts_a),
                                           ('after', rec_b, schema_b, counts_b)):
            side[label] = (f'{counts[key]} records' if key in rec else
                           'in schema, no records (gated or idle)' if key in schema else
                           'not in schema')
        if key in (rec_a | rec_b):
            excluded.append(dict(key=key, before=side['before'], after=side['after']))
        # kinds absent from both sides' records never enter either run: nothing to report
    return common, excluded


def column_status(columns, common, excluded):
    """{column: dict(status, excluded=[keys])}: ok / partial / not recorded."""
    names_all = {k.split(':', 1)[1] for k in common} | {e['key'].split(':', 1)[1] for e in excluded}
    out = {}
    common_names = {k.split(':', 1)[1] for k in common}
    for col in columns:
        feeding = set(L.column_kinds(col, names_all)) if col in L.COLUMN_KINDS else None
        if feeding is None:
            out[col] = dict(status='ok', excluded=[])
            continue
        lost = sorted(e['key'] for e in excluded if e['key'].split(':', 1)[1] in feeding)
        if not feeding & common_names:
            out[col] = dict(status='not recorded', excluded=lost)
        elif lost:
            out[col] = dict(status='partial', excluded=lost)
        else:
            out[col] = dict(status='ok', excluded=[])
    return out


def _q(values, q):
    values = sorted(values)
    if not values:
        return None
    pos = (len(values) - 1) * q
    lo = int(pos)
    hi = min(lo + 1, len(values) - 1)
    return values[lo] + (values[hi] - values[lo]) * (pos - lo)


def column_stats(frames, col, zero_fill):
    get = dict(pa.LAYER_COLUMNS)[col]
    vals = [get(f) for f in frames]
    seen = sum(v is not None for v in vals)
    if zero_fill:
        vals = [0.0 if v is None else v for v in vals]
    vals = [v for v in vals if v is not None]
    if not vals:
        return None
    return dict(n=len(vals), seen=seen, frames=len(frames), mean=sum(vals) / len(vals),
                p50=_q(vals, .5), p95=_q(vals, .95), max=max(vals))


def layer_compare(before, after, status):
    rows = []
    fb = before['frames']
    fa = after['frames']
    mean_frame_b = column_stats(fb, 'frame', False)
    mean_frame_a = column_stats(fa, 'frame', False)
    for col in ('frame',) + RANKED + F.TARGET_COLUMNS + ('gpu_busy',):
        st = status.get(col, dict(status='ok', excluded=[]))
        zf = col in ZERO_FILL and st['status'] != 'not recorded'
        sb = column_stats(fb, col, zf) if st['status'] != 'not recorded' else None
        sa = column_stats(fa, col, zf) if st['status'] != 'not recorded' else None
        row = dict(column=col, layer=L.COLUMN_LAYER.get(col), status=st['status'],
                   excluded=st['excluded'], before=sb, after=sa, delta_ms=None, ratio=None,
                   share_before=None, share_after=None)
        if sb and sa:
            row['delta_ms'] = sa['mean'] - sb['mean']
            row['ratio'] = sa['mean'] / sb['mean'] if sb['mean'] else None
            row['share_before'] = sb['mean'] / mean_frame_b['mean'] if mean_frame_b else None
            row['share_after'] = sa['mean'] / mean_frame_a['mean'] if mean_frame_a else None
            fraction_b, fraction_a = sb['seen'] / sb['frames'], sa['seen'] / sa['frames']
            row['observed_fraction'] = [fraction_b, fraction_a]
            if col in ZERO_FILL + ('gpu_busy',) and max(fraction_b, fraction_a) and \
                    min(fraction_b, fraction_a) < MIN_OBSERVED_RATIO * max(fraction_b, fraction_a):
                # one build barely records the layer inside frames: a capability difference
                # (e.g. RADV GPU intervals that never overlap a frame), not growth
                row['status'] = 'not comparable'
                row['grown'] = False
            else:
                row['grown'] = (row['delta_ms'] >= GROWN_MIN_MS and
                                (row['ratio'] is None or row['ratio'] >= GROWN_MIN_RATIO))
        rows.append(row)
    return rows


def span_compare(before, after, limit=40):
    """Per span-kind (stage label) mean ms per frame, absent = 0 (kinds are common to both)."""
    def means(frames):
        total = Counter()
        seen = Counter()
        for f in frames:
            for label, ms in f['stages_ms'].items():
                total[label] += ms
                seen[label] += 1
        n = max(len(frames), 1)
        return {k: (total[k] / n, seen[k]) for k in total}
    mb, ma = means(before['frames']), means(after['frames'])
    rows = []
    for label in set(mb) | set(ma):
        b, nb = mb.get(label, (0.0, 0))
        a, na = ma.get(label, (0.0, 0))
        layer = next((name for name, pre in pa.LAYER_SPAN_PREFIXES if label.startswith(pre)), None)
        rows.append(dict(label=label, layer=layer, before=b, after=a, delta=a - b,
                         ratio=(a / b) if b else None, frames_before=nb, frames_after=na))
    rows.sort(key=lambda r: -r['delta'])
    return rows


def ring_compare(path_b, path_a, wids_b, wids_a):
    """Venus ring command cost per opcode, before (a) vs after (b), over the complete gpud windows
    `wids_a` / `wids_b` only (the same population the per-window divisor counts). See frames.ring_costs."""
    ra, rb = F.ring_costs(path_a, wids_a), F.ring_costs(path_b, wids_b)
    win_a, win_b = len(wids_a), len(wids_b)
    rows = []

    def row_of(table, key):
        return table.get(key) or [0, 0, 0, 0, 0]

    def side(v, windows):
        return dict(count=v[0], total_ns=v[1], recorded=v[2], summarized=v[3],
                    mean_ns=v[1] / v[0] if v[0] else None,
                    rec_mean_ns=v[4] / v[2] if v[2] else None,
                    per_window_ms=v[1] / 1e6 / windows if windows else None)
    for table_name in ('cmd', 'nested'):
        for op in sorted(set(ra[table_name]) | set(rb[table_name]), key=int):
            rows.append(dict(
                table=table_name, opcode=int(op), name=VENUS_OPCODES.get(int(op), f'op{op}'),
                before=side(row_of(ra[table_name], op), win_a),
                after=side(row_of(rb[table_name], op), win_b)))
    return dict(rows=rows, kinds_before=ra['kinds'], kinds_after=rb['kinds'],
                windows_before=win_a, windows_after=win_b)


def gpud_window_ids(src):
    return sorted(w for w, rows in src.window_rows.items()
                  if rows.get('gpud') and rows['gpud']['declared'] >= 0
                  and rows['gpud']['state'] == 'complete')


# ------------------------------------------------------------------ C2 code list

def codelist_name(before, after):
    b, a = before.get('bundle') or {}, after.get('bundle') or {}
    parts = []
    for key in ('kernel_commit', 'frontend_commit'):
        parts.append(f'{(b.get(key) or "none")[:12]}-{(a.get(key) or "none")[:12]}')
    return 'codelist-' + '__'.join(parts) + '.json'


def commits_of(bundle):
    return {'kernel': (bundle or {}).get('kernel_commit'),
            'frontend': (bundle or {}).get('frontend_commit')}


def load_codelist(cache_dir, before_meta, after_meta):
    """Cached workstation code list, else a live git log if the repos are here, else None."""
    name = codelist_name(before_meta, after_meta)
    for d in filter(None, (cache_dir,)):
        path = os.path.join(d, name)
        if os.path.isfile(path):
            with open(path) as f:
                return json.load(f), path
    from . import provenance
    if all(os.path.isdir(provenance.REPOS[r]) for r in ('kernel', 'frontend')):
        data = dict(before=commits_of(before_meta.get('bundle')), after=commits_of(after_meta.get('bundle')),
                    layers=L.code_list(provenance.REPOS, commits_of(before_meta.get('bundle')),
                                       commits_of(after_meta.get('bundle'))))
        return data, 'git (workstation)'
    return None, name


def build_codelist(before_bundle, after_bundle):
    from . import provenance
    b, a = commits_of(before_bundle), commits_of(after_bundle)
    return dict(before=b, after=a, before_tags={k: (before_bundle or {}).get(k) for k in ('kernel', 'frontend')},
                after_tags={k: (after_bundle or {}).get(k) for k in ('kernel', 'frontend')},
                layers=L.code_list(provenance.REPOS, b, a),
                paths={layer: [list(e) for e in entries] for layer, entries in L.LAYER_PATHS.items()})


def cmd_codelist(args):
    """Workstation side: git log per layer, installed into the kvmhost provenance cache."""
    def meta(ref):
        run, sid = ref.split('/', 1)
        text = subprocess.run(['ssh', args.kvm, f'cat {args.store}/{run}/{sid}/meta.json'],
                              stdout=subprocess.PIPE, check=True).stdout.decode()
        return json.loads(text)
    mb, ma = meta(args.before), meta(args.after)
    data = build_codelist(mb['bundle'], ma['bundle'])
    name = codelist_name(mb, ma)
    text = json.dumps(data, indent=1)
    subprocess.run(['ssh', args.kvm, f'mkdir -p {args.cache} && cat > {args.cache}/{name}'],
                   input=text.encode(), check=True)
    n = {layer: {r: len(v.get('commits', [])) for r, v in d.items()} for layer, d in data['layers'].items()}
    print(f'installed {args.kvm}:{args.cache}/{name}')
    for layer, per in n.items():
        print(f'  {layer:13} {per}')
    return 0


# ------------------------------------------------------------------ compare

def compare(path_before, path_after, outdir, other_label, max_windows=F.DEFAULT_MAX_WINDOWS,
            cache_dir=None, refresh=False, progress=None):
    log = progress or (lambda m: None)
    os.makedirs(outdir, exist_ok=True)
    src_a, src_b = F.Source(path_before), F.Source(path_after)
    log('counting kinds')
    counts_a, counts_b = F.kind_counts(src_a), F.kind_counts(src_b)
    common, excluded = kind_comparability(src_a, counts_a, src_b, counts_b)
    keys = sorted(common)
    log(f'{len(common)} common kinds, {len(excluded)} excluded')
    base = os.path.join(outdir, f'compare-{other_label}')
    log('before frames')
    fa = frames_cached(path_before, base + '.frames-before.json', max_windows, keys, refresh, log)
    log('after frames')
    fb = frames_cached(path_after, base + '.frames-after.json', max_windows, keys, refresh, log)
    columns = [name for name, _ in pa.LAYER_COLUMNS]
    status = column_status(columns, common, excluded)
    layers_rows = layer_compare(fa, fb, status)
    spans = span_compare(fa, fb)
    if any(row['column'] == 'gpu' and row['status'] == 'not comparable' for row in layers_rows):
        spans = [s for s in spans if s['layer'] != 'gpu' and not s['label'].startswith('gpu.observed')]
    log('venus ring costs')
    ring = ring_compare(path_after, path_before, gpud_window_ids(src_b), gpud_window_ids(src_a))
    grown = [r['layer'] for r in sorted((r for r in layers_rows if r.get('grown') and r['layer']),
                                        key=lambda r: -r['delta_ms'])]
    code, code_source = load_codelist(cache_dir, src_a.meta, src_b.meta)
    result = dict(
        before=dict(run=src_a.meta['run'], session_id=src_a.meta['session_id'],
                    bundle=src_a.meta.get('bundle'), capability=src_a.meta.get('capability'),
                    boundary=fa['boundary'], frames=len(fa['frames']), windows=fa['windows_analysed'],
                    windows_total=fa['windows_total']),
        after=dict(run=src_b.meta['run'], session_id=src_b.meta['session_id'],
                   bundle=src_b.meta.get('bundle'), capability=src_b.meta.get('capability'),
                   boundary=fb['boundary'], frames=len(fb['frames']), windows=fb['windows_analysed'],
                   windows_total=fb['windows_total']),
        common_kinds=len(common), excluded_kinds=excluded, columns=status,
        layers=layers_rows, spans=spans, ring=ring, grown_layers=grown,
        code_list=code, code_list_source=code_source, caveats=list(CAVEATS))
    files = []
    with open(base + '.json', 'w') as f:
        json.dump(result, f, indent=1)
    files.append(os.path.basename(base + '.json'))
    with open(base + '.txt', 'w') as f:
        f.write(render_text(result))
    files.append(os.path.basename(base + '.txt'))
    with open(base + '.svg', 'w') as f:
        f.write(render_svg(result))
    files.append(os.path.basename(base + '.svg'))
    return result, files


def run(spec, root, outdir):
    """viewspec entry point: sessions[0] = after (primary), sessions[1] = before (other)."""
    from . import viewspec
    if len(spec['sessions']) < 2:
        raise viewspec.SpecError('compare needs two sessions: [after, before]')
    after, before = spec['sessions'][0], spec['sessions'][1]
    opts = spec.get('options', {}).get('compare', {})
    cache = opts.get('cache') or os.environ.get('PFVIEW_CACHE') or os.path.join(root, 'cache')
    result, files = compare(viewspec.store_dir(root, before['run'], before['session_id']),
                            viewspec.store_dir(root, after['run'], after['session_id']), outdir,
                            before['session_id'], opts.get('max_windows', F.DEFAULT_MAX_WINDOWS),
                            cache_dir=cache, refresh=bool(opts.get('refresh')))
    return files


# ------------------------------------------------------------------ rendering

def _ms(v):
    return '-' if v is None else f'{v:.3f}'


def _pct(v):
    return '-' if v is None else f'{v * 100:.1f}%'


def _short(commit_line, width=110):
    return commit_line if len(commit_line) <= width else commit_line[:width - 1] + '…'


def render_text(r):
    b, a = r['before'], r['after']
    out = []
    w = out.append
    w(f'compare: AFTER {a["run"]}/{a["session_id"]}  vs  BEFORE {b["run"]}/{b["session_id"]}')
    for label, s in (('before', b), ('after', a)):
        bd = s['bundle'] or {}
        w(f'  {label:6} kernel {bd.get("kernel")} ({(bd.get("kernel_commit") or "")[:12]})  frontend '
          f'{bd.get("frontend")} ({(bd.get("frontend_commit") or "")[:12]})  launcher {bd.get("launcher")}  '
          f'frame boundary {s["boundary"]["source"]}; {s["frames"]} frames from {s["windows"]} windows '
          f'(session has {s["windows_total"]})')
    w('')
    w('== kind comparability ==')
    w(f'{r["common_kinds"]} (layer, kind) pairs were recorded on both sides and are compared; '
      f'{len(r["excluded_kinds"])} recorded on one side only are removed from BOTH sides.')
    for e in r['excluded_kinds']:
        w(f'  excluded {e["key"]:40} before: {e["before"]:40} after: {e["after"]}')
    w('')
    w('Column status (partial = a feeding kind family lost kinds; not recorded = no common kind):')
    for col, st in r['columns'].items():
        if st['status'] != 'ok':
            w(f'  {col:12} {st["status"]:13} excluded: {", ".join(st["excluded"]) or "-"}')
    w('')
    w('== per-layer before/after per frame (mean ms over analysed frames; absent = 0 where recorded) ==')
    w(f'{"column":12} {"status":12} {"before":>9} {"after":>9} {"delta":>9} {"x":>6} {"share b":>8} '
      f'{"share a":>8} {"p50 b":>8} {"p50 a":>8} {"p95 b":>8} {"p95 a":>8}  n b/a')
    rows = sorted((x for x in r['layers'] if x['column'] in RANKED), key=lambda x: -(x['delta_ms'] if x['delta_ms'] is not None else -1e9))
    for x in [next(y for y in r['layers'] if y['column'] == 'frame')] + rows + \
            [y for y in r['layers'] if y['column'] in F.TARGET_COLUMNS + ('gpu_busy',)]:
        sb, sa = x['before'], x['after']
        w(f'{x["column"]:12} {x["status"]:12} {_ms(sb and sb["mean"]):>9} {_ms(sa and sa["mean"]):>9} '
          f'{_ms(x["delta_ms"]):>9} {("-" if x["ratio"] is None else f"{x["ratio"]:.2f}"):>6} '
          f'{_pct(x["share_before"]):>8} {_pct(x["share_after"]):>8} {_ms(sb and sb["p50"]):>8} '
          f'{_ms(sa and sa["p50"]):>8} {_ms(sb and sb["p95"]):>8} {_ms(sa and sa["p95"]):>8}  '
          f'{(sb or {}).get("n", "-")}/{(sa or {}).get("n", "-")}' + ('  GROWN' if x.get('grown') else ''))
    w('  (layer rows ranked by growth in ms/frame; `-` = not recorded or never observed)')
    w('')
    w('grown layers (>= %.1f ms and >= %.0f%% per frame): %s' % (
        GROWN_MIN_MS, (GROWN_MIN_RATIO - 1) * 100, ', '.join(r['grown_layers']) or 'none'))
    w('')
    w('== per span-kind (stage label) before/after, mean ms per frame, ranked by growth ==')
    w(f'{"span":38} {"layer":13} {"before":>9} {"after":>9} {"delta":>9} {"x":>7}  frames with span b/a')
    for x in r['spans'][:30]:
        w(f'{x["label"]:38} {x["layer"] or "-":13} {x["before"]:9.3f} {x["after"]:9.3f} {x["delta"]:9.3f} '
          f'{("-" if x["ratio"] is None else f"{x["ratio"]:.2f}"):>7}  {x["frames_before"]}/{x["frames_after"]}')
    w('  ... largest shrink:')
    for x in r['spans'][-8:][::-1][:8]:
        if x['delta'] < 0:
            w(f'{x["label"]:38} {x["layer"] or "-":13} {x["before"]:9.3f} {x["after"]:9.3f} {x["delta"]:9.3f}')
    w('')
    ring = r['ring']
    w('== Venus ring command cost per opcode (gpud VIRGL_RING_CMD [+ _SUMMARY]) ==')
    w(f'kinds before: {ring["kinds_before"]}; after: {ring["kinds_after"]}; complete gpud windows '
      f'{ring["windows_before"]} / {ring["windows_after"]}')
    if not ring['kinds_before'] or not ring['kinds_after']:
        w('  not comparable: VIRGL_RING_CMD is absent on one side')
    else:
        if 'VIRGL_RING_CMD_SUMMARY' in ring['kinds_after'] and 'VIRGL_RING_CMD_SUMMARY' not in ring['kinds_before']:
            w('  The after build records only the first and last command of each ring batch as VIRGL_RING_CMD '
              '(patch 0122 vkr_pf_emit) and sums the others into VIRGL_RING_CMD_SUMMARY (a=opcode b=count '
              'c=sum ns); the before build (pf7 patch 0122) emits one VIRGL_RING_CMD per command. '
              'Mean = total ns / commands over '
              'the union of both record types, so both sides cover every command. The individually recorded '
              'subset of the after build (batch edges) is not comparable and is not shown.')
        w(f'{"opcode":30} {"cmds b":>8} {"cmds a":>8} {"ns/cmd b":>10} {"ns/cmd a":>10} {"x":>6} '
          f'{"ms/win b":>9} {"ms/win a":>9} {"d ms/win":>9}')
        top = sorted((x for x in ring['rows'] if x['table'] == 'cmd' and x['before']['count'] and x['after']['count']),
                     key=lambda x: -((x['after']['per_window_ms'] or 0) - (x['before']['per_window_ms'] or 0)))
        for x in top[:16]:
            bb, aa = x['before'], x['after']
            w(f'{x["name"] + " (" + str(x["opcode"]) + ")":30} {bb["count"]:8} {aa["count"]:8} '
              f'{bb["mean_ns"]:10.0f} {aa["mean_ns"]:10.0f} {aa["mean_ns"] / bb["mean_ns"]:6.2f} '
              f'{bb["per_window_ms"]:9.3f} {aa["per_window_ms"]:9.3f} {aa["per_window_ms"] - bb["per_window_ms"]:9.3f}')
        tot_b = sum(x['before']['total_ns'] for x in ring['rows'] if x['table'] == 'cmd')
        tot_a = sum(x['after']['total_ns'] for x in ring['rows'] if x['table'] == 'cmd')
        n_b = sum(x['before']['count'] for x in ring['rows'] if x['table'] == 'cmd')
        n_a = sum(x['after']['count'] for x in ring['rows'] if x['table'] == 'cmd')
        w(f'all opcodes: {n_b} -> {n_a} commands; {tot_b / max(n_b, 1):.0f} -> {tot_a / max(n_a, 1):.0f} ns/cmd; '
          f'ring time per window {tot_b / 1e6 / max(ring["windows_before"], 1):.2f} -> '
          f'{tot_a / 1e6 / max(ring["windows_after"], 1):.2f} ms')
    w('')
    w('== C2 code list: commits between the bundles that touch the paths of each layer ==')
    code = r['code_list']
    if code is None:
        w(f'  unavailable: no cached code list ({r["code_list_source"]}) and no repos on this host.')
        w('  produce it on the workstation:  python3 -m pfview.compare codelist --kvm kvmhost '
          f'--before {b["run"]}/{b["session_id"]} --after {a["run"]}/{a["session_id"]}')
    else:
        w(f'  source: {r["code_list_source"]}')
        shown = r['grown_layers'] or []
        for layer in shown:
            lname = layer
            per = (code.get('layers') or {}).get(lname)
            if per is None:
                continue
            w(f'  -- {lname} (grown) --')
            for repo, row in per.items():
                w(f'     {repo}: git log --oneline {row["range"]} -- {" ".join(row["paths"])}')
                if row.get('error'):
                    w(f'       error: {row["error"]}')
                for line in row.get('commits', []):
                    w(f'       {_short(line)}')
                if not row.get('commits') and not row.get('error'):
                    w('       (no commits)')
        if not shown:
            w('  no layer grew by the threshold; code list not expanded')
    w('')
    w('== caveats ==')
    for c in r['caveats']:
        w('  - ' + c)
    return '\n'.join(out) + '\n'


def render_svg(r):
    S = F.Svg
    left, width = 80, 1500
    comparable = [x for x in r['layers'] if x['column'] in RANKED and x['before'] and x['after']
                  and x['status'] != 'not comparable']
    layer_rows = sorted(comparable, key=lambda x: -x['delta_ms'])
    missing_rows = [x for x in r['layers'] if x['column'] in RANKED and x not in comparable]
    span_rows = r['spans'][:16]
    ring_rows = [x for x in r['ring']['rows'] if x['table'] == 'cmd' and x['before']['count'] and x['after']['count']]
    ring_rows.sort(key=lambda x: -((x['after']['per_window_ms'] or 0) - (x['before']['per_window_ms'] or 0)))
    ring_rows = ring_rows[:12]
    h1 = 40 + 34 * len(layer_rows) + 22 * len(missing_rows) + 50
    h2 = 40 + 22 * len(span_rows) + 30
    h3 = 60 + 30 * len(ring_rows) + 30
    svg = S(width, 120 + h1 + h2 + h3)
    b, a = r['before'], r['after']
    svg.text(left, 24, f'compare: {a["session_id"]} (after)  vs  {b["session_id"]} (before)', 16, weight='bold')
    for i, (label, s) in enumerate((('before', b), ('after', a))):
        bd = s['bundle'] or {}
        svg.text(left, 42 + 15 * i, f'{label}: {s["run"]}  kernel {bd.get("kernel")}  frontend {bd.get("frontend")}  '
                 f'{s["frames"]} frames / {s["windows"]} windows', 11)
    svg.text(left, 76, f'{r["common_kinds"]} kinds recorded on both sides compared; {len(r["excluded_kinds"])} '
             'one-sided kinds removed from both sides (columns marked partial/n.r.). Layers overlap: not additive.',
             10, color='#555')
    y = 100
    svg.text(left, y, 'per-layer mean ms per frame, ranked by growth (grey = before, colour = after; tick = p95)', 12, weight='bold')
    y += 14
    vmax = max([x['before']['mean'] for x in layer_rows] + [x['after']['mean'] for x in layer_rows] + [1.0])
    vmax = max([x['before']['p95'] for x in layer_rows] + [x['after']['p95'] for x in layer_rows] + [vmax])
    x0, x1 = left + 130, left + 800

    def sx(v):
        return x0 + min(v, vmax) / vmax * (x1 - x0)
    for x in layer_rows:
        color = L.COLORS.get(x['layer'], '#888')
        svg.text(left, y + 17, x['column'], 11)
        svg.rect(x0, y + 3, sx(x['before']['mean']) - x0, 11, BEFORE_GREY)
        svg.rect(x0, y + 16, sx(x['after']['mean']) - x0, 11, color)
        for yy, s in ((y + 3, x['before']), (y + 16, x['after'])):
            svg.line(sx(s['p95']), yy, sx(s['p95']), yy + 11, '#000', 1)
        mark = ' GROWN' if x.get('grown') else ''
        part = '' if x['status'] == 'ok' else f' [{x["status"]}: {len(x["excluded"])} kinds excl.]'
        ratio = '' if x['ratio'] is None else f' ({x["ratio"]:.2f}x)'
        svg.text(x1 + 12, y + 14, f'{x["before"]["mean"]:.2f} -> {x["after"]["mean"]:.2f} ms  '
                 f'{x["delta_ms"]:+.2f}{ratio}{mark}{part}', 11, color='#c00' if x.get('grown') else '#222')
        svg.text(x1 + 12, y + 27, f'share of frame {_pct(x["share_before"])} -> {_pct(x["share_after"])}', 9, color='#666')
        y += 34
    for x in missing_rows:
        svg.text(left, y + 14, x['column'], 11, color='#999')
        svg.text(x0, y + 14, f'-  ({x["status"] if x["status"] != "ok" else "not observed on one side"}; never zero)', 10, color='#999')
        y += 22
    y += 14
    svg.text(left, y, 'per span-kind growth in mean ms per frame (largest growth first)', 12, weight='bold')
    y += 12
    dmax = max([abs(x['delta']) for x in span_rows] + [0.1])
    xm = left + 520
    for x in span_rows:
        color = L.COLORS.get(x['layer'] or '', '#888')
        svg.text(left + 250, y + 15, f'{x["label"]}', 10, 'end')
        wbar = abs(x['delta']) / dmax * 230
        svg.rect(xm - wbar if x['delta'] < 0 else xm, y + 4, wbar, 12, color)
        svg.text(xm + 250, y + 14, f'{x["before"]:.3f} -> {x["after"]:.3f} ms  {x["delta"]:+.3f}  [{x["layer"] or "other"}]', 10)
        y += 22
    y += 30
    svg.text(left, y, 'Venus ring cost per command (ns), before vs after, largest ms-per-window growth first', 12, weight='bold')
    y += 8
    note = ('after-build counts include VIRGL_RING_CMD_SUMMARY (short commands); before records every command'
            if 'VIRGL_RING_CMD_SUMMARY' in r['ring']['kinds_after'] and 'VIRGL_RING_CMD_SUMMARY' not in r['ring']['kinds_before']
            else 'both sides use VIRGL_RING_CMD')
    svg.text(left, y + 12, note, 10, color='#555')
    y += 18
    lmax = max([max(x['before']['mean_ns'], x['after']['mean_ns']) for x in ring_rows] + [1.0])
    import math
    lo = 100.0
    def lx(v):
        return left + 230 + (math.log10(max(v, lo)) - math.log10(lo)) / (math.log10(lmax) - math.log10(lo) + 1e-9) * 520
    for x in ring_rows:
        svg.text(left + 220, y + 17, f'{x["name"]} ({x["opcode"]})', 10, 'end')
        svg.rect(left + 230, y + 3, lx(x['before']['mean_ns']) - left - 230, 10, BEFORE_GREY)
        svg.rect(left + 230, y + 15, lx(x['after']['mean_ns']) - left - 230, 10, L.COLORS['gpud'])
        svg.text(left + 770, y + 14, f'{x["before"]["mean_ns"]:.0f} -> {x["after"]["mean_ns"]:.0f} ns/cmd '
                 f'({x["after"]["mean_ns"] / x["before"]["mean_ns"]:.2f}x); cmds {x["before"]["count"]} -> {x["after"]["count"]}', 10)
        svg.text(left + 770, y + 26, f'ring time per window {x["before"]["per_window_ms"]:.2f} -> {x["after"]["per_window_ms"]:.2f} ms', 9, color='#666')
        y += 30
    svg.text(left, y + 14, 'log scale; opcode names from the Mesa venus protocol.', 9, color='#777')
    return svg.tostring()


def main(argv=None):
    p = argparse.ArgumentParser(prog='pfview.compare')
    sub = p.add_subparsers(dest='cmd', required=True)
    c = sub.add_parser('codelist', help='workstation: git log per layer, installed into the kvmhost cache')
    c.add_argument('--kvm', default='kvmhost')
    c.add_argument('--store', default='/root/pfview/store')
    c.add_argument('--cache', default='/root/pfview/cache')
    c.add_argument('--before', required=True, help='RUN/SESSION_ID of the baseline')
    c.add_argument('--after', required=True, help='RUN/SESSION_ID of the new build')
    c.set_defaults(func=cmd_codelist)
    args = p.parse_args(argv)
    return args.func(args)


if __name__ == '__main__':
    sys.exit(main())
