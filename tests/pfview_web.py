"""Tests for the pfview view spec, CLI wiring and web page.

Three groups:
  * ViewSpecTests, WebInProcess: synthetic store + a server on an ephemeral port. They write under
    $PFVIEW_TEST_TMP (default /root/pfview/test-tmp) and skip when that directory does not exist,
    so nothing is ever scratched on the workstation. Run them on kvmhost:
      cd /root/pfview/src/pf && python3 /root/pfview/src/tests/pfview_web.py -v
  * LiveService: fetches every page and artefact of the running service
    ($PFVIEW_URL, default http://192.168.3.159:8650) over HTTP, from anywhere; skipped when the
    service is unreachable. The Perfetto handshake script is executed under node when available.
      python3 tests/pfview_web.py LiveService -v    (from the repo root)
"""

import gzip
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf'), HERE):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import viewspec, web  # noqa: E402

TMP_ROOT = os.environ.get('PFVIEW_TEST_TMP', '/root/pfview/test-tmp')
LIVE_URL = os.environ.get('PFVIEW_URL', 'http://192.168.3.159:8650').rstrip('/')
RUN, SID = 'run-a-20260101T000000Z', 'b0-p1-100'
RUN2, SID2 = 'run-b-20260102T000000Z', 'b0-p2-200'


def fetch(url, data=None, headers=None, follow=True):
    """(status, headers, body) without raising on 4xx/5xx; never follows redirects unless asked."""
    class NoRedirect(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, *a, **k):
            return None
    opener = urllib.request.build_opener(*([] if follow else [NoRedirect]))
    req = urllib.request.Request(url, data=data, headers=headers or {})
    try:
        with opener.open(req, timeout=60) as r:
            return r.status, r.headers, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers, e.read()


def page_links(text):
    return re.findall(r'(?:href|data|data-url)="([^"]+)"', text)


def unescape(s):
    return s.replace('&amp;', '&').replace('&quot;', '"').replace('&lt;', '<').replace('&gt;', '>')


def script_of(text):
    m = re.search(r'<script>(.*?)</script>', text, re.S)
    return m.group(1) if m else None


NODE_HANDSHAKE = r"""
const src = require('fs').readFileSync(0, 'utf8');
const posted = []; let listeners = []; const opened = [];
global.window = {
  open: (u) => { opened.push(u); return {postMessage: (m, o) => posted.push([m, o])}; },
  addEventListener: (t, f) => { if (t === 'message') listeners.push(f); },
  removeEventListener: (t, f) => { listeners = listeners.filter(x => x !== f); },
};
global.document = {addEventListener() {}};
const body = new Uint8Array([1, 2, 3, 4, 5]).buffer;
global.fetch = async (u) => { global.fetched = u; return {ok: true, arrayBuffer: async () => body}; };
const open = new Function(src + '; return openTraceInPerfetto;')();
const tick = (ms) => new Promise(r => setTimeout(r, ms));
(async () => {
  const status = [];
  open('/a/r/s/trace-000.pftrace', 'r/s trace-000', 'trace-000.pftrace', m => status.push(m));
  await tick(200);
  const out = {opened, pings: posted.filter(p => p[0] === 'PING').length,
               pingOrigin: posted.length ? posted[0][1] : null, earlyTrace: posted.some(p => typeof p[0] === 'object')};
  for (const l of listeners.slice()) l({origin: 'https://evil.example', data: 'PONG'});
  await tick(20);
  out.sentAfterForeignPong = posted.some(p => typeof p[0] === 'object');
  for (const l of listeners.slice()) l({origin: 'https://ui.perfetto.dev', data: 'PONG'});
  await tick(50);
  const n = posted.length;
  await tick(150);
  out.pingsStopped = posted.length === n;
  const msgs = posted.filter(p => typeof p[0] === 'object');
  out.msgs = msgs.length;
  if (msgs.length) {
    const [m, o] = msgs[0];
    out.origin = o; out.keys = Object.keys(m); out.pkeys = Object.keys(m.perfetto).sort();
    out.title = m.perfetto.title; out.fileName = m.perfetto.fileName;
    out.bytes = m.perfetto.buffer.byteLength; out.isAB = m.perfetto.buffer instanceof ArrayBuffer;
  }
  out.fetched = global.fetched;
  console.log(JSON.stringify(out));
  process.exit(0);
})();
"""


def run_handshake(script):
    node = shutil.which('node') or shutil.which('bun')
    if not node:
        return None
    proc = subprocess.run([node, '-e', NODE_HANDSHAKE.replace("require('fs').readFileSync(0, 'utf8')",
                                                              json.dumps(script))],
                          capture_output=True, text=True, timeout=60)
    if proc.returncode:
        raise AssertionError('handshake script failed: ' + proc.stderr[-800:])
    return json.loads(proc.stdout.strip().splitlines()[-1])


class HandshakeMixin:
    def check_handshake_page(self, text):
        script = script_of(text)
        self.assertIsNotNone(script, 'page has no inline script')
        for needle in ("'https://ui.perfetto.dev'", "window.open(PERFETTO_ORIGIN)", "'PING'", "'PONG'",
                       'postMessage', 'perfetto: {buffer: buffer, title: title, fileName: fileName}',
                       'evt.origin !== PERFETTO_ORIGIN', 'fetch(url)'):
            self.assertIn(needle, script)
        self.assertIn('Open in Perfetto', text)
        res = run_handshake(script)
        if res is None:
            return
        self.assertEqual(res['opened'], ['https://ui.perfetto.dev'])
        self.assertGreater(res['pings'], 0)
        self.assertEqual(res['pingOrigin'], 'https://ui.perfetto.dev')
        self.assertFalse(res['earlyTrace'], 'trace posted before PONG')
        self.assertFalse(res['sentAfterForeignPong'], 'PONG from another origin accepted')
        self.assertTrue(res['pingsStopped'], 'PING continues after PONG')
        self.assertEqual(res['msgs'], 1)
        self.assertEqual(res['origin'], 'https://ui.perfetto.dev')
        self.assertEqual(res['keys'], ['perfetto'])
        self.assertEqual(res['pkeys'], ['buffer', 'fileName', 'title'])
        self.assertEqual(res['fileName'], 'trace-000.pftrace')
        self.assertEqual(res['title'], 'r/s trace-000')
        self.assertEqual((res['bytes'], res['isAB']), (5, True))
        self.assertEqual(res['fetched'], '/a/r/s/trace-000.pftrace')


def synthetic_store(root, run, sid, t0=1_000_000_000, nwin=6):
    spath = viewspec.store_dir(root, run, sid)
    os.makedirs(os.path.join(spath, 'rec'), exist_ok=True)
    with open(os.path.join(spath, 'meta.json'), 'w') as f:
        json.dump({'schema': 1, 'run': run, 'session_id': sid, 'end_class': 'signal-kill',
                   'entry_pid': 1, 'boot_index': 0,
                   'bundle': {'launcher': 'L1', 'kernel': 'K1', 'frontend': 'F1', 'verified': True},
                   'capability': {'layers': {'core': 'on', 'gpud': 'off'}},
                   'counts': {'records': 1234, 'windows': nwin, 'points': 7},
                   'sources': {'kind': 'collect'}}, f)
    with open(os.path.join(spath, 'windows.tsv'), 'w') as f:
        f.write('win\tlayer\tt0_guest_ns\tt1_guest_ns\tdeclared\treceived\tdropped\torphans\tsampled'
                '\tthinned\tstretched\tsampler_overruns\tstate\n')
        for w in range(nwin):
            a = t0 + w * 4_000_000_000
            state = 'partial-lap' if w == 2 else 'complete'
            f.write(f'{w}\tcore\t{a}\t{a + 125_000_000}\t1\t1\t0\t0\t1\t0\t0\t0\t{state}\n')
    return spath


def synthetic_artefacts(root, run, sid, other):
    out = viewspec.out_dir(root, run, sid)
    os.makedirs(out, exist_ok=True)
    svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10"><rect width="10" height="10"/></svg>'
    for name, data in (('overview.svg', svg), ('frames.svg', svg), (f'compare-{other}.svg', svg),
                       ('report.txt', 'report <b>text</b>\n' * 200)):
        with open(os.path.join(out, name), 'w') as f:
            f.write(data)
    for i in range(2):
        with open(os.path.join(out, 'trace-%03d.pftrace' % i), 'wb') as f:
            f.write(bytes(range(256)) * (50 + i))


@unittest.skipUnless(os.path.isdir(TMP_ROOT), f'{TMP_ROOT} missing (run on kvmhost)')
class ViewSpecTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = os.path.join(TMP_ROOT, 'web-spec')
        shutil.rmtree(cls.root, ignore_errors=True)
        cls.spath = synthetic_store(cls.root, RUN, SID)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.root, ignore_errors=True)

    def test_default_covers_session(self):
        spec = viewspec.default(RUN, SID, self.root)
        self.assertEqual(spec['sessions'], [{'run': RUN, 'session_id': SID}])
        self.assertEqual(spec['t_from_ns'], 1_000_000_000)
        self.assertEqual(spec['t_to_ns'], 1_000_000_000 + 5 * 4_000_000_000 + 125_000_000)
        self.assertEqual(spec['panels'], list(viewspec.PANELS))
        self.assertEqual(spec['budget'], {'max_slices': 2000000})
        self.assertEqual(spec['tracks']['expand_top_processes'], 8)
        self.assertEqual(viewspec.load(spec), spec)

    def test_load_path_string_and_roundtrip(self):
        spec = viewspec.default(RUN, SID, self.root)
        path = os.path.join(self.root, 'spec.json')
        viewspec.dump(spec, path)
        self.assertEqual(viewspec.load(path), spec)
        self.assertEqual(viewspec.load(json.dumps(spec)), spec)

    def test_minimal_spec_gets_defaults(self):
        spec = viewspec.load({'sessions': [{'run': RUN, 'session_id': SID}]})
        self.assertIsNone(spec['t_from_ns'])
        self.assertEqual(spec['tracks']['include_kinds'], [])
        self.assertEqual(spec['budget']['max_slices'], 2000000)

    def test_rejections(self):
        ok = {'sessions': [{'run': RUN, 'session_id': SID}]}
        bad = [
            {}, {'sessions': []}, {'sessions': [{'run': RUN}]},
            {'sessions': [{'run': '../x', 'session_id': SID}]},
            dict(ok, t_from_ns=5, t_to_ns=5), dict(ok, t_from_ns='a'), dict(ok, panels=['nope']),
            dict(ok, tracks={'expand_top_processes': -1}), dict(ok, tracks={'include_kinds': 'x'}),
            dict(ok, budget={'max_slices': 0}), dict(ok, surprise=1), [],
        ]
        for spec in bad:
            with self.assertRaises(viewspec.SpecError, msg=repr(spec)):
                viewspec.validate(spec)

    def test_interval_helpers(self):
        spec = viewspec.default(RUN, SID, self.root)
        spec['t_from_ns'] = 1_000_000_000 + 4_000_000_000 + 10
        spec['t_to_ns'] = 1_000_000_000 + 9_000_000_000
        t0, t1 = viewspec.resolve_interval(spec, self.spath)
        self.assertEqual((t0, t1), (spec['t_from_ns'], spec['t_to_ns']))
        self.assertEqual(viewspec.window_range(self.spath, t0, t1), (1, 2))
        self.assertTrue(viewspec.view_dir(self.root, RUN, SID, spec).endswith(f'/views/{t0}-{t1}'))
        whole = viewspec.default(RUN, SID, self.root)
        self.assertEqual(viewspec.view_dir(self.root, RUN, SID, whole),
                         viewspec.out_dir(self.root, RUN, SID))
        spec['t_from_ns'], spec['t_to_ns'] = 1, 2
        with self.assertRaises(viewspec.SpecError):
            viewspec.resolve_interval(spec, self.spath)
        self.assertIsNone(viewspec.window_range(self.spath, 1, 2))

    def test_kind_filter(self):
        spec = viewspec.load({'sessions': [{'run': RUN, 'session_id': SID}],
                              'tracks': {'include_kinds': ['a', 'b'], 'exclude_kinds': ['b']}})
        self.assertTrue(viewspec.kind_allowed(spec, 'a'))
        self.assertFalse(viewspec.kind_allowed(spec, 'b'))
        self.assertFalse(viewspec.kind_allowed(spec, 'c'))

    def test_cli_parses_every_subcommand(self):
        from pfview import cli
        for cmd in ('trace', 'overview', 'report', 'frames', 'compare', 'build', 'serve'):
            proc = subprocess.run([sys.executable, '-m', 'pfview', cmd, '--help'],
                                  cwd=os.path.dirname(os.path.dirname(viewspec.__file__)),
                                  capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, cmd + proc.stderr)
        self.assertTrue(callable(cli.main))


@unittest.skipUnless(os.path.isdir(TMP_ROOT), f'{TMP_ROOT} missing (run on kvmhost)')
class WebInProcess(HandshakeMixin, unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = os.path.join(TMP_ROOT, 'web-live')
        shutil.rmtree(cls.root, ignore_errors=True)
        synthetic_store(cls.root, RUN, SID)
        synthetic_store(cls.root, RUN2, SID2)
        synthetic_artefacts(cls.root, RUN, SID, SID2)
        synthetic_artefacts(cls.root, RUN2, SID2, SID)
        cls.srv = web.Server(('127.0.0.1', 0), cls.root)
        cls.base = 'http://127.0.0.1:%d' % cls.srv.server_address[1]
        threading.Thread(target=cls.srv.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.srv.shutdown()
        cls.srv.server_close()
        shutil.rmtree(cls.root, ignore_errors=True)

    def get(self, path, **kw):
        return fetch(self.base + path, **kw)

    def test_index_lists_sessions(self):
        st, hdr, body = self.get('/')
        text = body.decode()
        self.assertEqual(st, 200)
        for needle in (RUN, SID, RUN2, SID2, 'L1', 'signal-kill', '1,234', 'partial-lap 1',
                       'complete 5', '/s/%s/%s' % (RUN, SID)):
            self.assertIn(needle, text)
        self.assertNotIn('Cross-Origin-Opener-Policy', hdr)

    def test_session_page_and_every_link(self):
        st, hdr, body = self.get('/s/%s/%s' % (RUN, SID))
        text = body.decode()
        self.assertEqual(st, 200)
        self.assertNotIn('Cross-Origin-Opener-Policy', hdr)
        for name in ('overview.svg', 'frames.svg', 'report.txt', 'trace-000.pftrace',
                     'trace-001.pftrace', f'compare-{SID2}.svg'):
            self.assertIn('/a/%s/%s/%s' % (RUN, SID, name), text)
        self.assertIn('<object class="svg"', text)
        self.assertIn('report &lt;b&gt;text&lt;/b&gt;', text)       # escaped, not injected
        self.assertEqual(text.count('Open in Perfetto</button>'), 2)
        seen = 0
        for link in page_links(text):
            link = unescape(link)
            if link.startswith('/') and not link.startswith('/s/'):
                st, _, _ = self.get(link)
                self.assertEqual(st, 200, link)
                seen += 1
        self.assertGreaterEqual(seen, 8)
        self.check_handshake_page(text)

    def test_artefact_types_and_download(self):
        base = '/a/%s/%s/' % (RUN, SID)
        for name, ctype in (('overview.svg', 'image/svg+xml'), ('report.txt', 'text/plain; charset=utf-8'),
                            ('trace-000.pftrace', 'application/octet-stream')):
            st, hdr, body = self.get(base + name)
            self.assertEqual((st, hdr['Content-Type']), (200, ctype), name)
            self.assertNotIn('Cross-Origin-Opener-Policy', hdr)
        st, hdr, body = self.get(base + 'trace-000.pftrace')
        self.assertEqual(body, bytes(range(256)) * 50)
        self.assertEqual(int(hdr['Content-Length']), len(body))
        st, hdr, body = self.get(base + 'trace-000.pftrace?dl=1')
        self.assertIn('attachment; filename="trace-000.pftrace"', hdr['Content-Disposition'])
        st, hdr, body = self.get(base + 'report.txt', headers={'Accept-Encoding': 'gzip'})
        self.assertEqual(hdr['Content-Encoding'], 'gzip')
        self.assertTrue(gzip.decompress(body).startswith(b'report'))
        st, hdr, body = self.get(base + 'trace-000.pftrace', headers={'Accept-Encoding': 'gzip'})
        self.assertIsNone(hdr['Content-Encoding'])
        st, hdr, body = fetch(self.base + base + 'overview.svg', headers={})
        self.assertEqual(st, 200)

    def test_head_and_404s(self):
        req = urllib.request.Request(self.base + '/a/%s/%s/overview.svg' % (RUN, SID), method='HEAD')
        with urllib.request.urlopen(req) as r:
            self.assertEqual((r.status, r.read()), (200, b''))
        for path in ('/nope', '/s/x/y', '/a/%s/%s/missing.svg' % (RUN, SID),
                     '/a/%s/%s/..%%2Fmeta.json' % (RUN, SID), '/a/%s/%s/views/x/y/z' % (RUN, SID),
                     '/a/%s/..%%2F%s/overview.svg' % (RUN, RUN2), '/compare?a=x&b=y',
                     '/api/session/x/y', '/job/none'):
            self.assertEqual(self.get(path)[0], 404, path)

    def test_compare_page(self):
        st, _, body = self.get('/compare?a=%s/%s&b=%s/%s' % (RUN, SID, RUN2, SID2))
        text = body.decode()
        self.assertEqual(st, 200)
        self.assertIn('/a/%s/%s/compare-%s.svg' % (RUN, SID, SID2), text)
        self.assertIn('/a/%s/%s/compare-%s.svg' % (RUN2, SID2, SID), text)

    def test_api(self):
        st, hdr, body = self.get('/api/sessions')
        data = json.loads(body)
        self.assertEqual(sorted(d['session_id'] for d in data), sorted([SID, SID2]))
        mine = next(d for d in data if d['session_id'] == SID)
        self.assertEqual(sorted(a['name'] for a in mine['artefacts'] if a['kind'] == 'trace'),
                         ['trace-000.pftrace', 'trace-001.pftrace'])
        self.assertEqual(mine['coverage']['states'], {'complete': 5, 'partial-lap': 1})
        self.assertEqual(self.get('/healthz')[2], b'ok\n')

    def test_write_index(self):
        idx = web.write_index(self.root, RUN, SID, timings={'overview': 1.5})
        with open(os.path.join(viewspec.out_dir(self.root, RUN, SID), 'index.json')) as f:
            on_disk = json.load(f)
        self.assertEqual(on_disk['timings_s'], {'overview': 1.5})
        self.assertEqual(sorted(a['name'] for a in on_disk['artefacts']),
                         sorted(a['name'] for a in idx['artefacts']))
        self.assertNotIn('index.json', [a['name'] for a in on_disk['artefacts']])
        again = web.write_index(self.root, RUN, SID)
        self.assertEqual(again['timings_s'], {'overview': 1.5})        # kept across refreshes
        self.assertEqual(self.get('/a/%s/%s/index.json' % (RUN, SID))[0], 200)

    def test_interval_form_writes_spec_and_queues_job(self):
        body = urllib.parse.urlencode({'from_s': '4', 'to_s': '9'}).encode()
        st, hdr, _ = fetch(self.base + '/s/%s/%s/view' % (RUN, SID), data=body, follow=False)
        self.assertEqual(st, 303)
        loc = hdr['Location']
        self.assertIn('?job=', loc)
        t0 = 1_000_000_000 + 4_000_000_000
        t1 = 1_000_000_000 + 9_000_000_000
        spec_path = os.path.join(viewspec.out_dir(self.root, RUN, SID), 'views', f'{t0}-{t1}', 'spec.json')
        spec = viewspec.load(spec_path)
        self.assertEqual((spec['t_from_ns'], spec['t_to_ns']), (t0, t1))
        self.assertEqual(spec['panels'], ['overview', 'report', 'trace'])
        jid = loc.split('job=')[1]
        deadline = time.time() + 60
        while time.time() < deadline:
            st, _, jb = self.get('/job/' + jid)
            self.assertEqual(st, 200)
            if b'status: <b class="ok">' in jb or b'status: <b class="bad">' in jb:
                break
            time.sleep(0.5)
        self.assertIn(b'pfview', jb)                      # the log shows the commands that ran
        self.assertIn(b'--spec', jb)
        st, _, sess = self.get(loc)
        self.assertEqual(st, 200)
        self.assertIn(b'4.000 s to 9.000 s', sess)
        for bad in ({'from_s': '9', 'to_s': '4'}, {'from_s': 'x', 'to_s': '4'}, {'from_s': '1000', 'to_s': '2000'}):
            st, _, _ = fetch(self.base + '/s/%s/%s/view' % (RUN, SID),
                             data=urllib.parse.urlencode(bad).encode(), follow=False)
            self.assertEqual(st, 400, bad)
        self.assertEqual(fetch(self.base + '/s/nope/x/view', data=b'', follow=False)[0], 404)


class LiveService(HandshakeMixin, unittest.TestCase):
    sessions = None

    @classmethod
    def setUpClass(cls):
        try:
            st, _, body = fetch(LIVE_URL + '/api/sessions')
        except OSError as e:
            raise unittest.SkipTest(f'{LIVE_URL} unreachable: {e}')
        if st != 200:
            raise unittest.SkipTest(f'{LIVE_URL}/api/sessions -> {st}')
        cls.sessions = json.loads(body)

    def get(self, path, **kw):
        return fetch(LIVE_URL + path, **kw)

    def test_all_runs_served(self):
        runs = {s['run'] for s in self.sessions}
        self.assertTrue(any(r.startswith('collect-pf95b') for r in runs), runs)
        self.assertTrue(any(r.startswith('pf7-') for r in runs), runs)
        text = self.get('/')[2].decode()
        for s in self.sessions:
            self.assertIn('/s/%s/%s' % (s['run'], s['session_id']), text)
            self.assertGreater(s['counts']['records'], 0)

    def test_every_page_and_artefact(self):
        status, hdr, _ = self.get('/')
        self.assertNotIn('Cross-Origin-Opener-Policy', hdr)
        checked = 0
        for s in self.sessions:
            run, sid = s['run'], s['session_id']
            sp = '/s/%s/%s' % (run, sid)
            st, hdr, body = self.get(sp)
            self.assertEqual(st, 200, sp)
            self.assertNotIn('Cross-Origin-Opener-Policy', hdr)
            text = body.decode()
            self.check_handshake_page(text)
            for a in s['artefacts']:
                url = '/a/%s/%s/%s' % (run, sid, a['name'])
                self.assertIn(url, text, f'{url} not linked from {sp}')
                st, hdr, data = self.get(url)
                self.assertEqual(st, 200, url)
                self.assertEqual(len(data), a['bytes'], url)
                checked += 1
            traces = [a for a in s['artefacts'] if a['kind'] == 'trace']
            self.assertEqual(text.count('Open in Perfetto</button>'),
                             len(traces) + sum(1 for v in s['views'] for a in v['artefacts'] if a['kind'] == 'trace'))
            for v in s['views']:
                for a in v['artefacts']:
                    url = '/a/%s/%s/views/%s/%s' % (run, sid, v['tag'], a['name'])
                    self.assertEqual(self.get(url)[0], 200, url)
        for path in ('/jobs', '/api/sessions', '/healthz'):
            self.assertEqual(self.get(path)[0], 200, path)
        self.assertGreater(checked, 0, 'no artefacts built yet on the live service')

    @staticmethod
    def is_built(s):
        """The page's own definition (render_index): built means a trace or an overview exists. A session
        that was ingested into the store but never rendered carries only index.json (and maybe views)."""
        return any(a['kind'] == 'trace' for a in s['artefacts']) or any(a['name'] == 'overview.svg' for a in s['artefacts'])

    def test_built_sessions_have_complete_artefact_set(self):
        built = [s for s in self.sessions if self.is_built(s)]
        self.assertTrue(built, 'no session has been built on the live service')
        for s in self.sessions:
            if s in built:
                continue
            # ingested but never rendered: that is a state, not a defect, provided the ingest recorded no error
            # and the index page says so
            self.assertEqual({a['name'] for a in s['artefacts']} - {'index.json'}, set(),
                             f'{s["session_id"]}: partial build (artefacts without overview/trace)')
            st, _, body = self.get('/s/%s/%s' % (s['run'], s['session_id']))
            self.assertEqual(st, 200)
            st, _, idx = self.get('/a/%s/%s/index.json' % (s['run'], s['session_id']))
            self.assertEqual(st, 200)
            self.assertEqual(json.loads(idx).get('errors'), {}, f'{s["session_id"]}: ingest recorded errors')
            self.assertIn('not built', self.get('/')[2].decode())
        for s in built:
            names = {a['name'] for a in s['artefacts']}
            for need in ('overview.svg', 'frames.svg', 'report.txt', 'index.json'):
                self.assertIn(need, names, f'{s["session_id"]} lacks {need}')
            self.assertTrue(any(a['kind'] == 'trace' for a in s['artefacts']), s['session_id'])
            self.assertTrue(any(a['kind'] == 'compare' for a in s['artefacts']), s['session_id'])

    def test_compare_pages(self):
        pairs = [(a, b) for a in self.sessions for b in self.sessions if a is not b]
        self.assertTrue(pairs)
        for a, b in pairs:
            url = '/compare?a=%s/%s&b=%s/%s' % (a['run'], a['session_id'], b['run'], b['session_id'])
            st, _, body = self.get(url)
            self.assertEqual(st, 200, url)
            name = 'compare-%s.svg' % b['session_id']
            if name in {x['name'] for x in a['artefacts']}:
                self.assertIn('/a/%s/%s/%s' % (a['run'], a['session_id'], name), body.decode())


class NegativeViewTag(WebInProcess):
    """A view that starts before guest t=0 has a tag like -1340695992-5000; its artefacts must be served."""

    def test_valid_artefact_parts(self):
        self.assertTrue(web.valid_artefact_parts(['overview.svg']))
        self.assertTrue(web.valid_artefact_parts(['views', '-1340695992-5000', 'report.txt']))
        self.assertTrue(web.valid_artefact_parts(['views', '-9--3', 'report.txt']))
        self.assertFalse(web.valid_artefact_parts(['-1340695992-5000']))
        self.assertFalse(web.valid_artefact_parts(['views', '-x-5', 'report.txt']))
        self.assertFalse(web.valid_artefact_parts(['views', '-5-9\n', 'report.txt']))
        self.assertFalse(web.valid_artefact_parts(['views', '..', 'report.txt']))
        self.assertFalse(web.valid_artefact_parts(['views', '-5-9', '-hidden']))

    def test_negative_start_view_is_served(self):
        d = os.path.join(viewspec.out_dir(self.root, RUN, SID), 'views', '-500000000-6000000000')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, 'report.txt'), 'w') as f:
            f.write('negative view report')
        st, _, body = self.get('/a/%s/%s/views/-500000000-6000000000/report.txt' % (RUN, SID))
        self.assertEqual(st, 200)
        self.assertIn(b'negative view report', body)


if __name__ == '__main__':
    unittest.main()
