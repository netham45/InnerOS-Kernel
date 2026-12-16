"""The pfview web page: stores, artefacts and interval re-renders served over http.server.

Layout it reads (all under --root, default /root/pfview):
  store/<run>/<session_id>/       phase-1 stores (meta.json, windows.tsv)
  out/<run>/<session_id>/         trace-NNN.pftrace overview.svg frames.svg compare-<other>.svg
                                  report.txt index.json, views/<from>-<to>/ for sub-intervals
Routes:
  /                               every run and session
  /s/<run>/<session>              artefacts of one session, Perfetto buttons, interval form
  /a/<run>/<session>/<file...>    artefact bytes (?dl=1 forces a download)
  /compare?a=<run>/<sid>&b=<run>/<sid>
  /job/<id>  /jobs                background renders started from the forms
  /api/sessions  /api/session/<run>/<session>   JSON
  /reliability  /reliability.json  /reliability/timeline.svg  /reliability/rates.svg   deaths and resets per release
No Cross-Origin-Opener-Policy header is sent: Perfetto's window.open handshake needs window.opener.
"""

import gzip
import html
import json
import mimetypes
import os
import re
import subprocess
import sys
import threading
import time
import urllib.parse
from collections import OrderedDict
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from . import reliability_web
from . import viewspec

PERFETTO_ORIGIN = 'https://ui.perfetto.dev'
PKG_PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._+=-]*$')
VIEW_TAG_RE = re.compile(r'^-?\d+--?\d+$')     # views/<t_from>-<t_to>: guest ns, the start may be negative
TRACE_RE = re.compile(r'^trace-\d+\.pftrace$')
REPORT_INLINE_LIMIT = 400_000
GZIP_TYPES = ('text/', 'image/svg+xml', 'application/json')

# -- session data ------------------------------------------------------------


def valid_name(name):
    return bool(NAME_RE.match(name)) and '..' not in name


def valid_artefact_parts(rest):
    """[name] or ['views', <view tag>, name]; a view tag may start with '-' (negative guest start)."""
    if len(rest) == 3 and rest[0] == 'views':
        return valid_name(rest[0]) and VIEW_TAG_RE.fullmatch(rest[1]) is not None and valid_name(rest[2])
    return len(rest) == 1 and valid_name(rest[0])


def list_runs(root):
    """{run: [session_id...]} for every complete store under <root>/store."""
    base = os.path.join(root, 'store')
    runs = OrderedDict()
    if not os.path.isdir(base):
        return runs
    for run in sorted(os.listdir(base)):
        rdir = os.path.join(base, run)
        if not os.path.isdir(rdir) or not valid_name(run):
            continue
        sess = [s for s in sorted(os.listdir(rdir))
                if valid_name(s) and os.path.isfile(os.path.join(rdir, s, 'meta.json'))]
        if sess:
            runs[run] = sess
    return runs


def classify(name):
    if TRACE_RE.match(name):
        return 'trace'
    if name == 'overview.svg':
        return 'overview'
    if name == 'frames.svg':
        return 'frames'
    if name == 'report.txt':
        return 'report'
    if name.startswith('compare-') and name.endswith('.svg'):
        return 'compare'
    if name.startswith('compare-'):
        return 'compare-data'
    if name == 'index.json':
        return 'index'
    if name == 'spec.json':
        return 'spec'
    return 'other'


def list_artefacts(directory):
    """[{name, kind, bytes}] for the plain files of an out dir, in a stable order."""
    if not os.path.isdir(directory):
        return []
    out = []
    for name in sorted(os.listdir(directory)):
        path = os.path.join(directory, name)
        if os.path.isfile(path):
            out.append({'name': name, 'kind': classify(name), 'bytes': os.path.getsize(path)})
    return out


def list_views(outdir):
    """Interval views under outdir/views: [{tag, t_from_ns, t_to_ns, artefacts}]."""
    base = os.path.join(outdir, 'views')
    views = []
    if not os.path.isdir(base):
        return views
    for tag in sorted(os.listdir(base)):
        vdir = os.path.join(base, tag)
        if not os.path.isdir(vdir):
            continue
        m = re.match(r'^(-?\d+)-(-?\d+)$', tag)
        views.append({'tag': tag, 't_from_ns': int(m.group(1)) if m else None,
                      't_to_ns': int(m.group(2)) if m else None,
                      'artefacts': list_artefacts(vdir)})
    return views


def read_windows(store_path):
    with open(os.path.join(store_path, 'windows.tsv')) as f:
        header = f.readline().rstrip('\n').split('\t')
        ix = {h: i for i, h in enumerate(header)}
        for line in f:
            cells = line.rstrip('\n').split('\t')
            yield cells[ix['layer']], cells[ix['state']], cells[ix['win']], \
                int(cells[ix['t0_guest_ns']]), int(cells[ix['t1_guest_ns']])


def coverage_summary(store_path):
    """Window coverage: rows per state and layer, windows per layer, session span."""
    states, layers, wins = {}, {}, set()
    lo = hi = None
    for layer, state, win, t0, t1 in read_windows(store_path):
        states[state] = states.get(state, 0) + 1
        layers[layer] = layers.get(layer, 0) + 1
        wins.add(win)
        lo = t0 if lo is None or t0 < lo else lo
        hi = t1 if hi is None or t1 > hi else hi
    total = sum(states.values())
    return {'window_rows': total, 'windows': len(wins), 'states': states, 'layers': layers,
            'complete_fraction': (states.get('complete', 0) / total) if total else None,
            't_from_ns': lo, 't_to_ns': hi}


def session_summary(root, run, session_id):
    spath = viewspec.store_dir(root, run, session_id)
    with open(os.path.join(spath, 'meta.json')) as f:
        meta = json.load(f)
    outdir = viewspec.out_dir(root, run, session_id)
    cap = meta.get('capability') or {}
    return {
        'run': run, 'session_id': session_id,
        'bundle': meta.get('bundle') or {},
        'end_class': meta.get('end_class'),
        'entry_pid': meta.get('entry_pid'), 'boot_index': meta.get('boot_index'),
        'kind': (meta.get('sources') or {}).get('kind'),
        'counts': meta.get('counts') or {},
        'layers': cap.get('layers') or {},
        'coverage': coverage_summary(spath),
        'artefacts': list_artefacts(outdir),
        'views': list_views(outdir),
    }


def write_index(root, run, session_id, timings=None, errors=None, ok_panel=None):
    """Write out/<run>/<session>/index.json (the generated artefact list) and return it."""
    outdir = viewspec.out_dir(root, run, session_id)
    os.makedirs(outdir, exist_ok=True)
    summary = session_summary(root, run, session_id)
    summary['artefacts'] = [a for a in summary['artefacts'] if a['name'] != 'index.json']
    summary['generated_utc'] = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    prev = {}
    try:
        with open(os.path.join(outdir, 'index.json')) as f:
            prev = json.load(f)
    except (OSError, ValueError):
        pass
    summary['timings_s'] = timings if timings is not None else prev.get('timings_s', {})
    summary['errors'] = errors if errors is not None else prev.get('errors', {})
    try:
        with open(os.path.join(outdir, 'trace-meta.json')) as f:
            summary['trace'] = json.load(f)
    except (OSError, ValueError):
        pass
    if ok_panel:
        summary['errors'].pop(ok_panel, None)
    tmp = os.path.join(outdir, 'index.json.tmp')
    with open(tmp, 'w') as f:
        json.dump(summary, f, indent=1, sort_keys=True)
        f.write('\n')
    os.replace(tmp, os.path.join(outdir, 'index.json'))
    return summary


def read_index_errors(root, run, session_id):
    try:
        with open(os.path.join(viewspec.out_dir(root, run, session_id), 'index.json')) as f:
            return dict(json.load(f).get('errors') or {})
    except (OSError, ValueError):
        return {}


def coverage_text(cov):
    if not cov['window_rows']:
        return 'no windows'
    parts = ['%s %d' % (s, n) for s, n in sorted(cov['states'].items(), key=lambda kv: -kv[1])]
    frac = cov['complete_fraction']
    return '%d windows, %s (%.1f%% complete)' % (cov['windows'], ', '.join(parts), 100 * frac)


# -- background render jobs --------------------------------------------------


class Jobs:
    """One worker thread runs queued renders as `python3 -m pfview ...` subprocesses."""

    def __init__(self, root):
        self.root = root
        self.dir = os.path.join(root, 'jobs')
        os.makedirs(self.dir, exist_ok=True)
        self.jobs = OrderedDict()
        self.cv = threading.Condition()
        self.counter = 0
        self.thread = threading.Thread(target=self._worker, daemon=True, name='pfview-jobs')
        self.thread.start()

    def submit(self, title, commands, key, links):
        """commands: [argv tails after `python3 -m pfview`]; same live key returns the live job."""
        with self.cv:
            for job in self.jobs.values():
                if job['key'] == key and job['status'] in ('queued', 'running'):
                    return job['id']
            self.counter += 1
            jid = '%s-%d' % (time.strftime('%Y%m%dT%H%M%S'), self.counter)
            self.jobs[jid] = {'id': jid, 'title': title, 'commands': commands, 'key': key,
                              'links': links, 'status': 'queued', 'submitted': time.time(),
                              'started': None, 'ended': None, 'step': None}
            self.cv.notify()
            return jid

    def get(self, jid):
        with self.cv:
            job = self.jobs.get(jid)
            return dict(job) if job else None

    def listing(self):
        with self.cv:
            return [dict(j) for j in reversed(self.jobs.values())]

    def log_path(self, jid):
        return os.path.join(self.dir, jid + '.log')

    def _worker(self):
        while True:
            with self.cv:
                job = next((j for j in self.jobs.values() if j['status'] == 'queued'), None)
                while job is None:
                    self.cv.wait()
                    job = next((j for j in self.jobs.values() if j['status'] == 'queued'), None)
                job['status'] = 'running'
                job['started'] = time.time()
            ok = True
            with open(self.log_path(job['id']), 'w') as log:
                for argv in job['commands']:
                    with self.cv:
                        job['step'] = ' '.join(argv[:1])
                    cmd = [sys.executable, '-m', 'pfview'] + argv
                    log.write('$ %s\n' % ' '.join(cmd))
                    log.flush()
                    t0 = time.time()
                    rc = subprocess.call(cmd, cwd=PKG_PARENT, stdout=log, stderr=subprocess.STDOUT)
                    log.write('-> rc=%d in %.1fs\n' % (rc, time.time() - t0))
                    log.flush()
                    if rc:
                        ok = False
            with self.cv:
                job['status'] = 'done' if ok else 'failed'
                job['ended'] = time.time()
                job['step'] = None


# -- html --------------------------------------------------------------------

CSS = """
body{font:14px/1.45 system-ui,sans-serif;margin:1.2em auto;max-width:1500px;padding:0 1em;color:#1b1f23}
h1{font-size:1.5em}h2{font-size:1.2em;margin-top:1.6em;border-bottom:1px solid #ccc}
table{border-collapse:collapse}td,th{border:1px solid #d0d4d9;padding:3px 8px;text-align:left;vertical-align:top}
th{background:#f1f3f5}code,pre{font:12px ui-monospace,monospace}
pre{background:#f6f8fa;padding:8px;overflow:auto;max-height:520px}
.num{text-align:right}.muted{color:#6a737d}.bad{color:#b31d28}.ok{color:#22863a}
object.svg{width:100%;display:block;border:1px solid #d0d4d9;background:#fff}
button,input[type=submit]{font:inherit;padding:2px 10px;cursor:pointer}
.status{margin-left:.6em;color:#6a737d}nav a{margin-right:1em}
"""


def esc(s):
    return html.escape(str(s), quote=True)


def page(title, body, head_extra=''):
    return ('<!doctype html><html lang="en"><head><meta charset="utf-8">'
            '<meta name="viewport" content="width=device-width,initial-scale=1">'
            '<title>%s</title><style>%s</style>%s</head><body>'
            '<nav><a href="/">pfview</a><a href="/jobs">jobs</a><a href="/reliability">reliability</a>'
            '<a href="/api/sessions">api</a></nav>%s</body></html>'
            % (esc(title), CSS, head_extra, body))


def human(n):
    n = float(n)
    for unit in ('B', 'KiB', 'MiB', 'GiB'):
        if n < 1024 or unit == 'GiB':
            return '%d B' % n if unit == 'B' else '%.1f %s' % (n, unit)
        n /= 1024
    return str(n)


def artefact_url(run, sid, name, subdir=None):
    parts = [run, sid] + ([subdir] if subdir else []) + [name]
    return '/a/' + '/'.join(urllib.parse.quote(p) for p in parts)


def session_url(run, sid):
    return '/s/%s/%s' % (urllib.parse.quote(run), urllib.parse.quote(sid))


def bundle_text(b):
    if not b:
        return ''
    return 'launcher %s, kernel %s, frontend %s%s' % (
        b.get('launcher'), b.get('kernel'), b.get('frontend'),
        '' if b.get('verified') else ' (unverified)')


# One script, shared by every button. The handshake is the one Perfetto documents for
# window.open + postMessage: ping until PONG, then post {perfetto:{buffer,title,fileName}}.
PERFETTO_JS = """
const PERFETTO_ORIGIN = '%s';
function openTraceInPerfetto(url, title, fileName, setStatus) {
  const win = window.open(PERFETTO_ORIGIN);   // synchronous in the click, or popup blockers eat it
  if (!win) { setStatus('popup blocked: allow popups for this page'); return; }
  let buffer = null, ponged = false, sent = false, timer = null;
  const give_up = setTimeout(() => {
    if (!sent) { clearInterval(timer); window.removeEventListener('message', onMsg);
                 setStatus('Perfetto did not answer PING within 120 s'); }
  }, 120000);
  function trySend() {
    if (sent || !ponged || buffer === null) return;
    sent = true;
    clearTimeout(give_up);
    win.postMessage({perfetto: {buffer: buffer, title: title, fileName: fileName}}, PERFETTO_ORIGIN);
    setStatus('sent ' + buffer.byteLength + ' bytes to Perfetto');
  }
  function onMsg(evt) {
    if (evt.origin !== PERFETTO_ORIGIN || evt.data !== 'PONG') return;
    ponged = true;
    clearInterval(timer);
    window.removeEventListener('message', onMsg);
    trySend();
  }
  window.addEventListener('message', onMsg);
  timer = setInterval(() => win.postMessage('PING', PERFETTO_ORIGIN), 50);
  setStatus('fetching trace ...');
  fetch(url).then(r => {
    if (!r.ok) throw new Error('HTTP ' + r.status);
    return r.arrayBuffer();
  }).then(b => { buffer = b; setStatus('waiting for Perfetto ...'); trySend(); })
    .catch(e => { clearInterval(timer); clearTimeout(give_up);
                  window.removeEventListener('message', onMsg); setStatus('fetch failed: ' + e); });
}
document.addEventListener('click', ev => {
  const btn = ev.target.closest('button.perfetto');
  if (!btn) return;
  const status = btn.parentNode.querySelector('.status');
  openTraceInPerfetto(btn.dataset.url, btn.dataset.title, btn.dataset.file,
                      msg => { if (status) status.textContent = msg; });
});
""" % PERFETTO_ORIGIN


def perfetto_button(url, title, filename):
    return ('<button type="button" class="perfetto" data-url="%s" data-title="%s" data-file="%s">'
            'Open in Perfetto</button> <a href="%s?dl=1" download>download</a>'
            '<span class="status"></span>' % (esc(url), esc(title), esc(filename), esc(url)))


def svg_object(url, label):
    return ('<p><a href="%s">%s</a> <span class="muted">(raw svg)</span></p>'
            '<object class="svg" type="image/svg+xml" data="%s" aria-label="%s"></object>'
            % (esc(url), esc(label), esc(url), esc(label)))


def render_index(root, jobs):
    rows = []
    for run, sids in list_runs(root).items():
        for sid in sids:
            try:
                s = session_summary(root, run, sid)
            except (OSError, ValueError) as e:
                rows.append('<tr><td>%s</td><td>%s</td><td colspan="7" class="bad">%s</td></tr>'
                            % (esc(run), esc(sid), esc(e)))
                continue
            arts = {a['name']: a for a in s['artefacts']}
            traces = [a for a in s['artefacts'] if a['kind'] == 'trace']
            links = ['<a href="%s">session</a>' % session_url(run, sid)]
            for name in ('overview.svg', 'frames.svg', 'report.txt', 'index.json'):
                if name in arts:
                    links.append('<a href="%s">%s</a>' % (artefact_url(run, sid, name), name))
            if traces:
                links.append('%d trace%s' % (len(traces), '' if len(traces) == 1 else 's'))
            for a in s['artefacts']:
                if a['kind'] == 'compare':
                    links.append('<a href="%s">%s</a>' % (artefact_url(run, sid, a['name']),
                                                          esc(a['name'])))
            built = 'built' if traces or 'overview.svg' in arts else 'not built'
            rows.append(
                '<tr><td>%s</td><td><a href="%s">%s</a><br><span class="muted">%s, %s</span></td>'
                '<td>%s</td><td>%s</td><td>%s</td><td class="num">%s</td><td>%s</td><td>%s</td></tr>'
                % (esc(run), session_url(run, sid), esc(sid), esc(s['kind']), built,
                   esc(bundle_text(s['bundle'])), esc(s['end_class']),
                   esc(coverage_text(s['coverage'])),
                   format(s['counts'].get('records', 0), ','),
                   esc(' '.join('%s=%s' % kv for kv in sorted(s['layers'].items()))),
                   ' | '.join(links)))
    table = ('<table><tr><th>run</th><th>session</th><th>bundle</th><th>end class</th>'
             '<th>coverage</th><th>records</th><th>layers</th><th>links</th></tr>%s</table>'
             % ''.join(rows)) if rows else '<p>No stores under %s/store.</p>' % esc(root)
    allsess = ['%s/%s' % (r, s) for r, ss in list_runs(root).items() for s in ss]
    opts = ''.join('<option>%s</option>' % esc(x) for x in allsess)
    form = ('<h2>Compare two sessions</h2><form method="get" action="/compare">'
            '<select name="a">%s</select> vs <select name="b">%s</select> '
            '<input type="submit" value="Compare"></form>' % (opts, opts))
    running = [j for j in jobs.listing() if j['status'] in ('queued', 'running')]
    jobs_note = ('<p>%d render job(s) active: <a href="/jobs">jobs</a></p>' % len(running)
                 if running else '')
    return page('pfview', '<h1>pfview: profiling sessions</h1>%s%s%s' % (table, form, jobs_note))


def read_text_limited(path, limit):
    with open(path, 'rb') as f:
        data = f.read(limit + 1)
    return data[:limit].decode('utf-8', 'replace'), len(data) > limit


def artefact_block(run, sid, art, subdir=None, title=None):
    return '<li><a href="%s">%s</a> %s</li>' % (artefact_url(run, sid, art['name'], subdir),
                                                esc(art['name']), human(art['bytes']))


def trace_table(run, sid, traces, subdir=None):
    if not traces:
        return '<p class="muted">no trace segments built</p>'
    rows = []
    for a in traces:
        url = artefact_url(run, sid, a['name'], subdir)
        title = '%s/%s %s' % (run, sid, a['name'])
        rows.append('<tr><td><a href="%s">%s</a></td><td class="num">%s</td><td>%s</td></tr>'
                    % (esc(url), esc(a['name']), human(a['bytes']),
                       perfetto_button(url, title, a['name'])))
    return '<table><tr><th>segment</th><th>size</th><th>open</th></tr>%s</table>' % ''.join(rows)


def seconds(ns, base):
    return (ns - base) / 1e9


def render_session(root, run, sid, jobs, notice=''):
    s = session_summary(root, run, sid)
    outdir = viewspec.out_dir(root, run, sid)
    arts = {a['name']: a for a in s['artefacts']}
    cov = s['coverage']
    b = []
    b.append('<h1>%s / %s</h1>%s' % (esc(run), esc(sid), notice))
    b.append('<table><tr><th>bundle</th><td>%s</td></tr><tr><th>end class</th><td>%s</td></tr>'
             '<tr><th>kind / pid / boot</th><td>%s / %s / %s</td></tr>'
             '<tr><th>records</th><td>%s (%s windows, %s points)</td></tr>'
             '<tr><th>coverage</th><td>%s</td></tr><tr><th>layers</th><td>%s</td></tr>'
             '<tr><th>span</th><td>%.3f s of guest time</td></tr></table>' % (
                 esc(bundle_text(s['bundle'])), esc(s['end_class']), esc(s['kind']),
                 esc(s['entry_pid']), esc(s['boot_index']),
                 format(s['counts'].get('records', 0), ','), s['counts'].get('windows', 0),
                 format(s['counts'].get('points', 0), ','), esc(coverage_text(cov)),
                 esc(', '.join('%s=%s' % kv for kv in sorted(s['layers'].items()))),
                 seconds(cov['t_to_ns'] or 0, cov['t_from_ns'] or 0)))
    if 'index.json' in arts:
        b.append('<p><a href="%s">index.json</a> (generated artefact list)</p>'
                 % artefact_url(run, sid, 'index.json'))
        try:
            with open(os.path.join(outdir, 'index.json')) as f:
                errs = json.load(f).get('errors') or {}
        except (OSError, ValueError):
            errs = {}
        for panel, msg in sorted(errs.items()):
            b.append('<p class="bad">build of %s failed:</p><pre>%s</pre>' % (esc(panel), esc(msg)))
    for name, label in (('overview.svg', 'Overview'), ('frames.svg', 'Frames')):
        b.append('<h2>%s</h2>' % label)
        b.append(svg_object(artefact_url(run, sid, name), name) if name in arts
                 else '<p class="muted">%s not built</p>' % name)
    b.append('<h2>Report</h2>')
    if 'report.txt' in arts:
        text, cut = read_text_limited(os.path.join(outdir, 'report.txt'), REPORT_INLINE_LIMIT)
        b.append('<p><a href="%s">report.txt</a> %s</p><pre>%s</pre>%s' % (
            artefact_url(run, sid, 'report.txt'), human(arts['report.txt']['bytes']), esc(text),
            '<p class="muted">truncated, see the full file</p>' if cut else ''))
    else:
        b.append('<p class="muted">report.txt not built</p>')
    extras = [a for a in s['artefacts'] if a['kind'] in ('other', 'spec', 'compare-data')]
    if extras:
        b.append('<h2>Other files</h2><ul>%s</ul>' % ''.join(
            artefact_block(run, sid, a) for a in extras))
    b.append('<h2>Compare (this session vs a baseline)</h2>')
    compares = [a for a in s['artefacts'] if a['kind'] == 'compare']
    cdata = {a['name']: a for a in s['artefacts'] if a['kind'] == 'compare-data'}
    for a in compares:
        other = a['name'][len('compare-'):-len('.svg')]
        b.append(svg_object(artefact_url(run, sid, a['name']), a['name']))
        links = []
        found = [r for r, ss in list_runs(root).items() if other in ss]
        if found:
            links.append('<a href="/compare?a=%s&amp;b=%s">compare page (baseline %s)</a>' % (
                urllib.parse.quote('%s/%s' % (run, sid)),
                urllib.parse.quote('%s/%s' % (found[0], other)), esc(other)))
        for ext in ('txt', 'json'):
            n = 'compare-%s.%s' % (other, ext)
            if n in cdata:
                links.append('<a href="%s">%s</a>' % (artefact_url(run, sid, n), esc(n)))
        b.append('<p>%s</p>' % ' | '.join(links))
    if not compares:
        b.append('<p class="muted">no compare outputs yet</p>')
    others = ['%s/%s' % (r, o) for r, ss in list_runs(root).items() for o in ss if (r, o) != (run, sid)]
    if others:
        b.append('<form method="get" action="/compare"><input type="hidden" name="a" value="%s/%s">'
                 'compare against baseline <select name="b">%s</select> '
                 '<input type="submit" value="Compare"></form>'
                 % (esc(run), esc(sid), ''.join('<option>%s</option>' % esc(o) for o in others)))
    b.append('<h2>Trace segments</h2>')
    b.append(trace_table(run, sid, [a for a in s['artefacts'] if a['kind'] == 'trace']))
    b.append('<p class="muted">Open in Perfetto opens %s in a new window and sends the trace '
             'with postMessage; the page fetches it from this server.</p>' % PERFETTO_ORIGIN)
    base = cov['t_from_ns'] or 0
    dur = seconds(cov['t_to_ns'] or 0, base)
    b.append('<h2>Interval view</h2><form method="post" action="%s/view">'
             'from <input name="from_s" size="9" value="0"> s to '
             '<input name="to_s" size="9" value="%.3f"> s '
             '<span class="muted">(guest seconds since the first window; session spans 0 to %.3f)'
             '</span> <input type="submit" value="Render overview, report, trace"></form>'
             % (session_url(run, sid), dur, dur))
    for v in s['views']:
        tag = v['tag']
        vt = ('%.3f s to %.3f s' % (seconds(v['t_from_ns'], base), seconds(v['t_to_ns'], base))
              if v['t_from_ns'] is not None else tag)
        b.append('<h3>%s</h3><ul>' % esc(vt))
        vart = {a['name']: a for a in v['artefacts']}
        for a in v['artefacts']:
            if a['kind'] != 'trace':
                b.append(artefact_block(run, sid, a, 'views/' + tag))
        b.append('</ul>')
        if 'overview.svg' in vart:
            b.append(svg_object(artefact_url(run, sid, 'overview.svg', 'views/' + tag),
                                'overview.svg (%s)' % vt))
        if 'report.txt' in vart:
            text, cut = read_text_limited(os.path.join(outdir, 'views', tag, 'report.txt'),
                                          REPORT_INLINE_LIMIT)
            b.append('<pre>%s</pre>' % esc(text))
        b.append(trace_table(run, sid, [a for a in v['artefacts'] if a['kind'] == 'trace'],
                             'views/' + tag))
    mine = [j for j in jobs.listing() if j['links'].get('session') == [run, sid]][:5]
    if mine:
        b.append('<h2>Recent render jobs</h2><ul>%s</ul>' % ''.join(
            '<li><a href="/job/%s">%s</a>: %s</li>' % (esc(j['id']), esc(j['title']), esc(j['status']))
            for j in mine))
    return page('%s / %s' % (run, sid), ''.join(b), '<script>%s</script>' % PERFETTO_JS)


def render_compare(root, a, b, jobs, notice=''):
    """a = after (the judged session, owns the outputs), b = before (the baseline)."""
    (ra, sa), (rb, sb) = a, b
    body = ['<h1>Compare</h1>%s<p>after: <a href="%s">%s / %s</a><br>before (baseline): '
            '<a href="%s">%s / %s</a></p>'
            % (notice, session_url(ra, sa), esc(ra), esc(sa), session_url(rb, sb), esc(rb), esc(sb))]
    shown = 0
    adir = viewspec.out_dir(root, ra, sa)
    for ext in ('svg', 'txt', 'json'):
        name = 'compare-%s.%s' % (sb, ext)
        if ext == 'svg' and os.path.isfile(os.path.join(adir, name)):
            body.append(svg_object(artefact_url(ra, sa, name), name))
            shown += 1
    body.append('<p>%s</p>' % ' | '.join(
        '<a href="%s">%s</a>' % (artefact_url(ra, sa, n), esc(n))
        for n in ('compare-%s.txt' % sb, 'compare-%s.json' % sb) if os.path.isfile(os.path.join(adir, n))))
    rev = 'compare-%s.svg' % sa
    if os.path.isfile(os.path.join(viewspec.out_dir(root, rb, sb), rev)):
        body.append('<h2>Reverse direction (%s judged against %s)</h2>' % (esc(sb), esc(sa)))
        body.append(svg_object(artefact_url(rb, sb, rev), rev))
    if not shown:
        body.append('<p class="muted">no compare output for this pair yet.</p>')
    body.append('<form method="post" action="/compare/run"><input type="hidden" name="a" value="%s/%s">'
                '<input type="hidden" name="b" value="%s/%s">'
                '<input type="submit" value="%s"></form>'
                % (esc(ra), esc(sa), esc(rb), esc(sb), 'Re-render compare' if shown else 'Render compare'))
    return page('compare', ''.join(body))


def fmt_time(t):
    return time.strftime('%H:%M:%S', time.gmtime(t)) if t else '-'


def render_jobs(jobs):
    rows = ''.join('<tr><td><a href="/job/%s">%s</a></td><td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>'
                   % (esc(j['id']), esc(j['id']), esc(j['title']), esc(j['status']),
                      fmt_time(j['started']), fmt_time(j['ended'])) for j in jobs.listing())
    return page('jobs', '<h1>Render jobs</h1><table><tr><th>id</th><th>title</th><th>status</th>'
                '<th>started (UTC)</th><th>ended</th></tr>%s</table>' % rows)


def render_job(jobs, jid):
    j = jobs.get(jid)
    if j is None:
        return None
    try:
        with open(jobs.log_path(jid), errors='replace') as f:
            log = f.read()[-60000:]
    except OSError:
        log = ''
    live = j['status'] in ('queued', 'running')
    run, sid = j['links'].get('session', ['', ''])
    where = ''
    if j['links'].get('back'):
        where = '<p><a href="%s">%s</a></p>' % (esc(j['links']['back']), 'back to the result')
    head = '<meta http-equiv="refresh" content="3">' if live else ''
    return page('job ' + jid, '<h1>%s</h1><p>status: <b class="%s">%s</b>%s</p>%s<pre>%s</pre>' % (
        esc(j['title']), 'ok' if j['status'] == 'done' else ('bad' if j['status'] == 'failed' else ''),
        esc(j['status']), ' (step %s)' % esc(j['step']) if j['step'] else '', where, esc(log)), head)


# -- http --------------------------------------------------------------------


class Handler(BaseHTTPRequestHandler):
    server_version = 'pfview-web'
    protocol_version = 'HTTP/1.1'

    @property
    def root(self):
        return self.server.root

    @property
    def jobs(self):
        return self.server.jobs

    def log_message(self, fmt, *args):
        sys.stderr.write('%s %s %s\n' % (time.strftime('%Y-%m-%dT%H:%M:%S'), self.address_string(),
                                         fmt % args))

    # -- replies
    def send_body(self, code, body, ctype, extra=None, head_only=False):
        if isinstance(body, str):
            body = body.encode('utf-8')
        headers = dict(extra or {})
        accept = self.headers.get('Accept-Encoding', '')
        if len(body) > 1024 and 'gzip' in accept and ctype.startswith(GZIP_TYPES):
            body = gzip.compress(body, 5)
            headers['Content-Encoding'] = 'gzip'
        headers['Vary'] = 'Accept-Encoding'
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        for k, v in headers.items():
            self.send_header(k, v)
        self.end_headers()
        if not head_only:
            self.wfile.write(body)

    def send_html(self, code, text):
        self.send_body(code, text, 'text/html; charset=utf-8', {'Cache-Control': 'no-store'},
                       self.command == 'HEAD')

    def send_json(self, obj, code=200):
        self.send_body(code, json.dumps(obj, indent=1, sort_keys=True) + '\n',
                       'application/json', {'Cache-Control': 'no-store'}, self.command == 'HEAD')

    def not_found(self, what='not found'):
        self.send_html(404, page('404', '<h1>404</h1><p>%s</p>' % esc(what)))

    def redirect(self, location):
        self.send_response(303)
        self.send_header('Location', location)
        self.send_header('Content-Length', '0')
        self.end_headers()

    def send_file(self, path, download):
        try:
            size = os.path.getsize(path)
        except OSError:
            return self.not_found()
        ctype = mimetypes.guess_type(path)[0] or 'application/octet-stream'
        if path.endswith('.pftrace'):
            ctype = 'application/octet-stream'
        elif path.endswith(('.txt', '.tsv', '.log')):
            ctype = 'text/plain; charset=utf-8'
        elif path.endswith('.json'):
            ctype = 'application/json'
        elif path.endswith('.svg'):
            ctype = 'image/svg+xml'
        name = os.path.basename(path)
        if ctype.startswith(GZIP_TYPES) and size <= 64 << 20 and not download:
            with open(path, 'rb') as f:
                return self.send_body(200, f.read(), ctype, {'Cache-Control': 'no-cache'},
                                      self.command == 'HEAD')
        self.send_response(200)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(size))
        self.send_header('Cache-Control', 'no-cache')
        if download:
            self.send_header('Content-Disposition', 'attachment; filename="%s"' % name)
        self.end_headers()
        if self.command == 'HEAD':
            return
        with open(path, 'rb') as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                self.wfile.write(chunk)

    # -- routing
    def parse(self):
        u = urllib.parse.urlsplit(self.path)
        parts = [urllib.parse.unquote(p) for p in u.path.split('/') if p]
        return parts, urllib.parse.parse_qs(u.query)

    def known_session(self, run, sid):
        return valid_name(run) and valid_name(sid) and \
            os.path.isfile(os.path.join(viewspec.store_dir(self.root, run, sid), 'meta.json'))

    def parse_ref(self, ref):
        run, _, sid = (ref or '').partition('/')
        return (run, sid) if self.known_session(run, sid) else None

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        try:
            self.route_get()
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:      # a page bug must not kill the server thread silently
            self.log_message('error: %r', e)
            try:
                self.send_html(500, page('500', '<h1>500</h1><pre>%s</pre>' % esc(repr(e))))
            except OSError:
                pass

    def route_get(self):
        parts, q = self.parse()
        if not parts:
            return self.send_html(200, render_index(self.root, self.jobs))
        head = parts[0]
        if head == 'healthz':
            return self.send_body(200, 'ok\n', 'text/plain; charset=utf-8')
        if head == 's' and len(parts) == 3:
            if not self.known_session(parts[1], parts[2]):
                return self.not_found('no such session')
            notice = ''
            if q.get('job'):
                notice = '<p>render job <a href="/job/%s">%s</a> queued</p>' % (esc(q['job'][0]), esc(q['job'][0]))
            return self.send_html(200, render_session(self.root, parts[1], parts[2], self.jobs, notice))
        if head == 'a' and len(parts) >= 4:
            return self.get_artefact(parts[1], parts[2], parts[3:], q)
        if head == 'compare' and len(parts) == 1:
            a, b = self.parse_ref(q.get('a', [''])[0]), self.parse_ref(q.get('b', [''])[0])
            if not a or not b:
                return self.not_found('compare needs a=<run>/<session>&b=<run>/<session>')
            notice = ''
            if q.get('job'):
                notice = '<p>render job <a href="/job/%s">%s</a> queued</p>' % (esc(q['job'][0]), esc(q['job'][0]))
            return self.send_html(200, render_compare(self.root, a, b, self.jobs, notice))
        if head in ('reliability', 'reliability.json'):
            code, ctype, body = reliability_web.route(self.server.reliability, head, parts[1:], q)
            return self.send_body(code, body, ctype, {'Cache-Control': 'no-store'}, self.command == 'HEAD')
        if head == 'jobs' and len(parts) == 1:
            return self.send_html(200, render_jobs(self.jobs))
        if head == 'job' and len(parts) == 2:
            text = render_job(self.jobs, parts[1])
            return self.send_html(200, text) if text else self.not_found('no such job')
        if head == 'api' and parts[1:2] == ['sessions'] and len(parts) == 2:
            out = []
            for run, sids in list_runs(self.root).items():
                for sid in sids:
                    out.append(session_summary(self.root, run, sid))
            return self.send_json(out)
        if head == 'api' and parts[1:2] == ['session'] and len(parts) == 4:
            if not self.known_session(parts[2], parts[3]):
                return self.not_found('no such session')
            return self.send_json(session_summary(self.root, parts[2], parts[3]))
        return self.not_found()

    def get_artefact(self, run, sid, rest, q):
        if not self.known_session(run, sid):
            return self.not_found('no such session')
        if not valid_artefact_parts(rest):
            return self.not_found()
        path = os.path.join(viewspec.out_dir(self.root, run, sid), *rest)
        if not os.path.isfile(path):
            return self.not_found('no such artefact')
        return self.send_file(path, q.get('dl') == ['1'])

    # -- forms
    def read_form(self):
        n = int(self.headers.get('Content-Length') or 0)
        if n > 1 << 16:
            raise ValueError('form too large')
        return urllib.parse.parse_qs(self.rfile.read(n).decode('utf-8', 'replace'))

    def do_POST(self):
        try:
            parts, _ = self.parse()
            form = self.read_form()
            if parts[:1] == ['s'] and len(parts) == 4 and parts[3] == 'view':
                return self.post_view(parts[1], parts[2], form)
            if parts == ['compare', 'run']:
                return self.post_compare(form)
            return self.not_found()
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            self.log_message('error: %r', e)
            self.send_html(500, page('500', '<h1>500</h1><pre>%s</pre>' % esc(repr(e))))

    def bad_request(self, msg):
        self.send_html(400, page('400', '<h1>400</h1><p>%s</p>' % esc(msg)))

    def post_view(self, run, sid, form):
        if not self.known_session(run, sid):
            return self.not_found('no such session')
        spath = viewspec.store_dir(self.root, run, sid)
        lo, hi = viewspec.session_bounds(spath)
        try:
            from_s = float(form.get('from_s', ['0'])[0])
            to_s = float(form.get('to_s', [''])[0])
        except ValueError:
            return self.bad_request('from and to must be numbers of seconds')
        t0 = max(lo, lo + int(round(from_s * 1e9)))
        t1 = min(hi, lo + int(round(to_s * 1e9)))
        if not t1 > t0:
            return self.bad_request('empty interval: need 0 <= from < to <= %.3f s' % ((hi - lo) / 1e9))
        spec = viewspec.default(run, sid, self.root)
        spec['t_from_ns'], spec['t_to_ns'] = t0, t1
        spec['panels'] = ['overview', 'report', 'trace']
        spec = viewspec.validate(spec)
        vdir = viewspec.view_dir(self.root, run, sid, spec)
        os.makedirs(vdir, exist_ok=True)
        spec_path = os.path.join(vdir, 'spec.json')
        viewspec.dump(spec, spec_path)
        cmds = [[panel, '--spec', spec_path, '--root', self.root] for panel in ('overview', 'report', 'trace')]
        jid = self.jobs.submit('interval %.3f-%.3f s of %s' % ((t0 - lo) / 1e9, (t1 - lo) / 1e9, sid),
                               cmds, ('view', run, sid, t0, t1),
                               {'session': [run, sid], 'back': session_url(run, sid)})
        self.redirect('%s?job=%s' % (session_url(run, sid), urllib.parse.quote(jid)))

    def post_compare(self, form):
        a, b = self.parse_ref(form.get('a', [''])[0]), self.parse_ref(form.get('b', [''])[0])
        if not a or not b:
            return self.bad_request('compare needs two known sessions')
        ref = lambda x: '%s/%s' % x      # noqa: E731
        jid = self.jobs.submit('compare %s vs %s' % (a[1], b[1]),
                               [['compare', ref(a), ref(b), '--root', self.root]],
                               ('compare', a, b),
                               {'session': list(a), 'back': '/compare?a=%s&b=%s' % (
                                   urllib.parse.quote(ref(a)), urllib.parse.quote(ref(b)))})
        self.redirect('/compare?a=%s&b=%s&job=%s' % (urllib.parse.quote(ref(a)), urllib.parse.quote(ref(b)),
                                                    urllib.parse.quote(jid)))


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64

    def __init__(self, addr, root):
        super().__init__(addr, Handler)
        self.root = root
        self.jobs = Jobs(root)
        self.reliability = reliability_web.Service(root)


def serve(host, port, root):
    srv = Server((host, port), os.path.abspath(root))
    print('pfview serving %s on http://%s:%d/' % (srv.root, host, port), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
    return 0
